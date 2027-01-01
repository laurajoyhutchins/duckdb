"""Exercise the actual DuckDB C ABI, without a Python extension or mock."""
import ctypes as C
import os
from pathlib import Path
import tempfile
import unittest

P = C.c_void_p
U = C.c_uint64


class Result(C.Structure):
    _fields_ = [("columns", U), ("rows", U), ("changed", U),
                ("data", P), ("error", P), ("internal", P)]


def sql(value):
    return "'" + str(value).replace("'", "''") + "'"


class SQLError(RuntimeError):
    pass


class Engine:
    def __init__(self):
        path = Path(os.environ["VCS_DUCKDB_LIBRARY"]).resolve(strict=True)
        self.lib = C.CDLL(str(path))
        for name, ret, args in [
            ("open", C.c_int, [C.c_char_p, C.POINTER(P)]),
            ("connect", C.c_int, [P, C.POINTER(P)]),
            ("close", None, [C.POINTER(P)]),
            ("disconnect", None, [C.POINTER(P)]),
            ("query", C.c_int, [P, C.c_char_p, C.POINTER(Result)]),
            ("destroy_result", None, [C.POINTER(Result)]),
            ("result_error", C.c_char_p, [C.POINTER(Result)]),
            ("row_count", U, [C.POINTER(Result)]),
            ("column_count", U, [C.POINTER(Result)]),
            ("value_is_null", C.c_bool, [C.POINTER(Result), U, U]),
            ("value_varchar", P, [C.POINTER(Result), U, U]),
            ("free", None, [P]),
        ]:
            f = getattr(self.lib, "duckdb_" + name)
            f.restype, f.argtypes = ret, args
        self.db, self.conn = P(), P()
        if self.lib.duckdb_open(None, C.byref(self.db)):
            raise RuntimeError("DuckDB open failed")
        if self.lib.duckdb_connect(self.db, C.byref(self.conn)):
            self.close()
            raise RuntimeError("DuckDB connect failed")

    def close(self):
        if self.conn:
            self.lib.duckdb_disconnect(C.byref(self.conn))
        if self.db:
            self.lib.duckdb_close(C.byref(self.db))

    def execute(self, query):
        result = Result()
        r = C.byref(result)
        try:
            if self.lib.duckdb_query(self.conn, query.encode(), r):
                error = self.lib.duckdb_result_error(r)
                raise SQLError(f"{query}: {error.decode() if error else 'unknown error'}")
            rows = []
            for i in range(self.lib.duckdb_row_count(r)):
                row = []
                for j in range(self.lib.duckdb_column_count(r)):
                    if self.lib.duckdb_value_is_null(r, j, i):
                        row.append(None)
                        continue
                    p = self.lib.duckdb_value_varchar(r, j, i)
                    if not p:
                        raise RuntimeError("C API value conversion failed")
                    try:
                        row.append(C.string_at(p).decode())
                    finally:
                        self.lib.duckdb_free(p)
                rows.append(tuple(row))
            return rows
        finally:
            self.lib.duckdb_destroy_result(r)


class RepositoryCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / "repository"
        self.engine = self.new_engine()
        self.q(f"CALL vcs_init({sql(self.path)})")

    def new_engine(self):
        engine = Engine()
        self.addCleanup(engine.close)
        return engine

    def q(self, query):
        return self.engine.execute(query)

    def call(self, function, *args):
        return self.q("CALL " + function + "(" + ", ".join(map(sql, args)) + ")")

    def head(self):
        rows = self.q("SELECT commit_id FROM vcs_head()")
        self.assertEqual(len(rows), 1)
        self.assertRegex(rows[0][0], r"^[0-9a-f]{64}$")
        return rows[0][0]

    def commit(self, message, stage="."):
        previous = self.head()
        self.call("vcs_add", stage)
        self.call("vcs_commit", message)
        current = self.head()
        self.assertNotEqual(previous, current)
        return current

    def items(self):
        self.q("CREATE TABLE repo.main.items(id INTEGER PRIMARY KEY, val VARCHAR)")
        self.q("INSERT INTO repo.main.items VALUES (1, 'a'), (2, 'b')")
        return self.commit("base")

    def rows(self, alias="repo", table="items"):
        return self.q(f"SELECT * FROM {alias}.main.{table} ORDER BY ALL")

    def parents(self, commit_id):
        return self.q(f"SELECT parent_id FROM vcs_parents({sql(commit_id)}) ORDER BY parent_index")

    def reopen(self):
        self.engine.close()
        self.engine = self.new_engine()
        self.call("vcs_open", self.path)
