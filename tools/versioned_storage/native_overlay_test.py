"""Independent DuckDB-native fixture oracle for the standalone COW layer."""
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import duckdb

TOOL = Path(sys.argv[1]).resolve()


def rows(path):
    with duckdb.connect(str(path), read_only=True) as con:
        return con.execute("SELECT * FROM items ORDER BY id").fetchall()


def exercise(directory, block_size):
    before = directory / "before.duckdb"
    after = directory / "after.duckdb"
    restored = directory / "restored.duckdb"
    archive = directory / "archive.dvcs"
    with duckdb.connect(str(before), config={"default_block_size": str(block_size)}) as con:
        con.execute("CREATE TABLE items(id BIGINT PRIMARY KEY, label VARCHAR)")
        con.execute("INSERT INTO items SELECT i, md5(i::VARCHAR) FROM range(24000) r(i)")
        con.execute("CREATE INDEX label_index ON items(label)")
        con.execute("CHECKPOINT")
    shutil.copyfile(before, after)
    with duckdb.connect(str(after)) as con:
        con.execute("DELETE FROM items WHERE id BETWEEN 0 AND 299")
        con.execute("UPDATE items SET label='revised' WHERE id=400")
        con.execute("ALTER TABLE items ADD COLUMN verified BOOLEAN DEFAULT true")
        con.execute("INSERT INTO items SELECT i, md5(i::VARCHAR), false FROM range(24000, 28000) r(i)")
        con.execute("CHECKPOINT")
    original_hash = hashlib.sha256(before.read_bytes()).hexdigest()
    result = subprocess.run([str(TOOL), str(before), str(after), str(archive), str(restored)], capture_output=True, text=True)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert restored.read_bytes() == after.read_bytes()
    assert archive.stat().st_size < 3 * (before.stat().st_size + after.stat().st_size), "intermediate-write amplification"
    assert hashlib.sha256(before.read_bytes()).hexdigest() == original_hash
    target_rows, restored_rows = rows(after), rows(restored)
    original_rows = rows(before)
    assert len(original_rows) == 24000 and len(target_rows) == 27700 and target_rows == restored_rows
    with duckdb.connect(str(restored), read_only=True) as con:
        assert con.execute("SELECT label, verified FROM items WHERE id=400").fetchone() == ("revised", True)
        assert con.execute("SELECT count(*) FROM duckdb_indexes() WHERE index_name='label_index'").fetchone() == (1,)
    return {"block_size": block_size, "original_rows": len(original_rows), "restored_rows": len(restored_rows),
            "original_bytes": before.stat().st_size, "restored_bytes": restored.stat().st_size, "archive_bytes": archive.stat().st_size}


with tempfile.TemporaryDirectory(prefix="duckdb-cow-native-") as temp:
    results = []
    for block_size in (16384, 262144):
        directory = Path(temp) / str(block_size)
        directory.mkdir()
        results.append(exercise(directory, block_size))
    print(json.dumps({"duckdb": duckdb.__version__, "cases": results}, indent=2))
    print("PASS: block-range COW replay, independently captured descriptor identity, native SQL/catalog/index parity")
