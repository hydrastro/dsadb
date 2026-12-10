#!/usr/bin/env python3
"""Sequences and identity columns never hand out a value twice across a
crash. A child process opens a live database, takes NEXTVAL values and
inserts identity rows, then exits without closing; the parent reopens the
directory and checks that every new value is larger than every value the
child saw. A clean close must not leave a gap."""
import ctypes as C
import os
import subprocess
import sys
import tempfile


class Live:
    def __init__(self, library, path):
        lib = C.CDLL(library)
        lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
        lib.db_prepare.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
        lib.db_execute.argtypes = [C.c_void_p]
        lib.db_next.argtypes = [C.c_void_p, C.POINTER(C.c_void_p)]
        lib.db_finalize.argtypes = [C.c_void_p]
        lib.db_close.argtypes = [C.c_void_p]
        self.lib = lib
        self.db = C.c_void_p()
        assert lib.db_open_live(None, path.encode(), C.byref(self.db)) == 0

    def run(self, sql):
        """Execute and fetch; return the first text cell of each row."""
        from windows import Batch  # noqa: E402  (shared batch layout)
        lib = self.lib
        stmt = C.c_void_p()
        assert lib.db_prepare(self.db, sql.encode(), C.byref(stmt)) == 0, sql
        assert lib.db_execute(stmt) == 0, sql
        values = []
        batch = C.POINTER(Batch)()
        lib.db_next.argtypes = [C.c_void_p, C.POINTER(C.POINTER(Batch))]
        while lib.db_next(stmt, C.byref(batch)) == 1:
            b = batch.contents
            for r in range(b.row_count):
                v = b.columns[0]
                if v.type in (4, 5):
                    t = v.texts[r]
                    values.append(int(C.string_at(t.data, t.size).decode()))
                else:
                    values.append(v.integers[r])
        lib.db_finalize(stmt)
        return values

    def close(self):
        assert self.lib.db_close(self.db) == 0


def child(library, path, mode):
    db = Live(library, path)
    seen = db.run("SELECT nextval('s') FROM generate_series(1, 7)")
    for i in range(5):
        db.run("INSERT INTO t (v) VALUES (%d)" % i)
    db.run("BEGIN")
    seen += db.run("SELECT nextval('s')")
    db.run("INSERT INTO t (v) VALUES (100)")
    db.run("ROLLBACK")
    ids = db.run("SELECT id FROM t")
    print(max(seen), max(ids))
    sys.stdout.flush()
    if mode == "crash":
        os._exit(0)
    db.close()


def main(library):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "db")
        db = Live(library, path)
        db.run("CREATE SEQUENCE s")
        db.run("CREATE TABLE t(id BIGINT GENERATED ALWAYS AS IDENTITY, v INT)")
        db.close()
        last_value = last_id = 0
        for round_, mode in enumerate(["crash", "close", "crash", "crash", "close", "close"]):
            out = subprocess.run([sys.executable, __file__, library, path, mode],
                                 capture_output=True, text=True, check=True).stdout.split()
            value, identity = int(out[0]), int(out[1])
            assert value > last_value and identity > last_id, (round_, value, identity)
            db = Live(library, path)
            nxt = db.run("SELECT nextval('s')")[0]
            db.run("INSERT INTO t (v) VALUES (-1)")
            new_id = max(db.run("SELECT id FROM t"))
            assert nxt > value and new_id > identity, (mode, value, nxt, identity, new_id)
            if mode == "close":
                assert nxt == value + 1, ("a clean close leaves no gap", value, nxt)
            db.close()
            last_value, last_id = nxt, new_id
            checks += 1
    print("sequence crash rounds passed: %d" % checks)


if __name__ == "__main__":
    if len(sys.argv) == 4:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        child(*sys.argv[1:])
    else:
        main(sys.argv[1])
