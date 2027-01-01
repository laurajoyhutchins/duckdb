"""Native SQL oracle for the standalone checkpoint archive (DuckDB 2.x)."""

import hashlib
import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

import duckdb

TOOL = Path(sys.argv[1]).resolve()


def tool(*args, reject=None, binary=False):
    result = subprocess.run(
        [str(TOOL), *map(str, args)], capture_output=True, check=False
    )
    if reject is not None:
        assert result.returncode != 0, (args, result.stdout)
        assert reject in result.stderr.decode(), result.stderr
        return None
    assert result.returncode == 0, (args, result.stderr.decode())
    return result.stdout if binary else result.stdout.decode().strip()


def checksum(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def queries(path):
    with duckdb.connect(str(path), read_only=True) as con:
        return {
            "provisions": con.execute(
                "select * from provisions order by id"
            ).fetchall(),
            "stable": con.execute("select * from stable order by id").fetchall(),
            "summary": con.execute("select * from provision_summary").fetchall(),
            "indexes": con.execute(
                "select index_name, table_name, expressions from duckdb_indexes() "
                "where table_name='provisions' order by index_name"
            ).fetchall(),
            "schema": con.execute(
                "select column_name, data_type, is_nullable "
                "from information_schema.columns where table_name='provisions' "
                "order by ordinal_position"
            ).fetchall(),
            "indexed_read": con.execute(
                "select label from provisions where id=42"
            ).fetchall(),
        }


def create_db(path, block_size):
    with duckdb.connect(str(path), config={"default_block_size": str(block_size)}) as con:
        con.execute(
            "create table stable as select i id, md5(i::varchar) payload "
            "from range(30000) r(i)"
        )
        con.execute(
            "create table provisions(id bigint primary key, label varchar not null, "
            "verified boolean not null)"
        )
        con.execute(
            "insert into provisions select i, md5((i+100000)::varchar), false "
            "from range(12000) r(i)"
        )
        con.execute("create index labels on provisions(label)")
        con.execute(
            "create view provision_summary as select count(*) n, "
            "sum(id) total, count(*) filter (where verified) qualified from provisions"
        )
        con.execute("checkpoint")


def run_case(directory, block_size):
    source = directory / "source.duckdb"
    archive = directory / "archive.dvcs"
    create_db(source, block_size)
    a_bytes = source.read_bytes()
    a_hash = checksum(source)
    old_sql = queries(source)
    a = tool("capture", archive, source, "main", 1)
    resolved_before = checksum(archive)
    pinned_a = tool("resolve", archive, "main")
    assert pinned_a == f"vcs://archive/{a}.duckdb"
    tool("resolve", archive, "not-found", reject="unknown branch")
    assert checksum(archive) == resolved_before
    a_info = json.loads(tool("inspect", archive, a))
    assert a_info["block_size"] == block_size
    assert a_info["file_size"] == len(a_bytes)
    first_store_size = archive.stat().st_size
    # Repeated capture of the exact same native image has the same descriptor.
    same = tool("capture", archive, source, "main", 2)
    same_info = json.loads(tool("inspect", archive, same))
    assert same_info["descriptor"] == a_info["descriptor"]
    assert same_info["data_chunks"] == a_info["data_chunks"]
    assert same_info["manifest_nodes"] == a_info["manifest_nodes"]

    with duckdb.connect(str(source)) as con:
        con.execute("update provisions set verified=true, label='revised' where id=42")
        con.execute("delete from provisions where id between 50 and 99")
        con.execute("alter table provisions add column qualification varchar default 'pending'")
        con.execute("update provisions set qualification='accepted' where id=42")
        con.execute("checkpoint")
    b_bytes = source.read_bytes()
    b_hash = checksum(source)
    new_sql = queries(source)
    assert old_sql != new_sql
    b = tool("capture", archive, source, "main", 3)
    assert tool("resolve", archive, "main") == f"vcs://archive/{b}.duckdb"
    assert pinned_a == f"vcs://archive/{a}.duckdb"
    b_info = json.loads(tool("inspect", archive, b))
    diff = json.loads(tool("diff", archive, a, b))
    assert a_info["descriptor"] != b_info["descriptor"]
    assert diff["header_changed"] and diff["changed"] + diff["added"] + diff["removed"] > 0
    before_blocks = [
        a_bytes[i : i + block_size] for i in range(12288, len(a_bytes), block_size)
    ]
    after_blocks = [
        b_bytes[i : i + block_size] for i in range(12288, len(b_bytes), block_size)
    ]
    common = min(len(before_blocks), len(after_blocks))
    assert diff["changed"] == sum(
        before_blocks[i] != after_blocks[i] for i in range(common)
    )
    assert diff["added"] == len(after_blocks) - common
    assert diff["removed"] == len(before_blocks) - common
    assert sum(before_blocks[i] == after_blocks[i] for i in range(common)) > 0

    # Every invocation reopens the archive. Exact reads cross native header
    # and block boundaries, and include zero-length EOF.
    rng = random.Random(42 + block_size)
    for commit, expected in [(a, a_bytes), (b, b_bytes)]:
        ranges = [(0, 12288), (12280, 24), (12288 + block_size - 8, 24), (len(expected), 0)]
        ranges += [(offset, min(3000, len(expected) - offset))
                   for offset in (rng.randrange(len(expected)) for _ in range(12))]
        for offset, length in ranges:
            assert tool("read", archive, commit, offset, length, binary=True) == expected[
                offset : offset + length
            ]
        tool("read", archive, commit, len(expected), 1, reject="outside file bounds")

    old_file = directory / "old.duckdb"
    new_file = directory / "new.duckdb"
    tool("restore", archive, a, old_file)
    tool("restore", archive, b, new_file)
    assert checksum(old_file) == a_hash
    assert checksum(new_file) == b_hash
    assert old_file.read_bytes() == a_bytes
    assert new_file.read_bytes() == b_bytes
    assert queries(old_file) == old_sql
    assert queries(new_file) == new_sql

    # Native DuckDB loads both checkpoint roots into independent catalogs
    # in one connection, with normal query execution and index metadata.
    with duckdb.connect() as con:
        for path, alias in [(old_file, "v_old"), (new_file, "v_new")]:
            escaped = str(path).replace("'", "''")
            con.execute(f"attach '{escaped}' as {alias} (read_only)")
        result = con.execute(
            "select o.verified, n.verified, n.qualification "
            "from v_old.provisions o join v_new.provisions n using(id) where id=42"
        ).fetchone()
        assert result == (False, True, "accepted")
        assert con.execute(
            "select count(*) from v_old.provisions o anti join v_new.provisions n using(id)"
        ).fetchone() == (50,)
        assert con.execute(
            "select count(*) from v_old.stable o join v_new.stable n using(id, payload)"
        ).fetchone() == (30000,)
        try:
            con.execute("delete from v_old.provisions where id=42")
        except duckdb.Error as exc:
            assert "read-only" in str(exc).lower(), exc
        else:
            raise AssertionError("historical restore accepted a write")

    # Restore is non-clobbering.
    tool("restore", archive, a, new_file, reject="destination must not exist")
    assert checksum(new_file) == b_hash
    probe = directory / "bad.duckdb"
    probe.write_bytes(a_bytes)
    wal = Path(str(probe) + ".wal")
    wal.touch()
    tool("capture", archive, probe, "unsafe", 4, reject="WAL sidecar")
    wal.unlink()
    wal = Path(str(probe) + ".checkpoint.wal")
    wal.touch()
    tool("capture", archive, probe, "unsafe", 4, reject="WAL sidecar")
    wal.unlink()
    damaged = bytearray(a_bytes)
    damaged[4096 + 80] ^= 1
    probe.write_bytes(damaged)
    tool("capture", archive, probe, "unsafe", 4, reject="native header checksum")
    probe.write_bytes(a_bytes[:-1])
    tool("capture", archive, probe, "unsafe", 4, reject="geometry")
    assert checksum(source) == b_hash
    # A live read-write native connection owns a conflicting POSIX lock,
    # even with no WAL present. Capture must refuse.
    with duckdb.connect(str(source)) as writer:
        writer.execute("checkpoint")
        assert not Path(str(source) + ".wal").exists()
        tool("capture", archive, source, "unsafe", 4, reject="lock checkpoint source")
    return {
        "block_size": block_size,
        "first_checkpoint_bytes": len(a_bytes),
        "second_checkpoint_bytes": len(b_bytes),
        "first_archive_bytes": first_store_size,
        "final_archive_bytes": archive.stat().st_size,
        "unchanged_physical_blocks": sum(
            before_blocks[i] == after_blocks[i] for i in range(common)
        ),
        "physical_diff": diff,
        "old_sha256": a_hash,
        "new_sha256": b_hash,
        "rows_verified_against_native": len(old_sql["provisions"]) + len(new_sql["provisions"])
        + len(old_sql["stable"]) + len(new_sql["stable"]),
    }


def main():
    with tempfile.TemporaryDirectory(prefix="duckdb-vcs-native-") as root:
        root = Path(root)
        results = []
        for block_size in (262144, 16384):
            directory = root / str(block_size)
            directory.mkdir()
            results.append(run_case(directory, block_size))
        print(json.dumps({"duckdb": duckdb.__version__, "results": results}, indent=2))
        print("PASS: native checkpoint byte identity, SQL/catalog/index parity and cross-revision joins")


if __name__ == "__main__":
    main()
