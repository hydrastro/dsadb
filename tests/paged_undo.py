"""Ordered undo for many short statements, with and without encryption."""
import importlib.util
import os
from pathlib import Path
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def seed(path, n, options):
    with dsadb.connect(live=str(path), **options) as db:
        for t in "ab":
            db.execute(f"CREATE TABLE {t}(k INT PRIMARY KEY, v INT CHECK(v>=0))")
            db.execute(f"INSERT INTO {t} SELECT value,0 FROM generate_series(1,{n})")
        db.vacuum_indexed()


def verify(path, expected, options):
    for mode in ({"reader": True}, {}):
        with dsadb.connect(live=str(path), **mode, **options) as db:
            for t in "ab":
                assert db.execute(f"SELECT k,v FROM {t} ORDER BY k") == expected[t], (t, mode)


def alternating(path):
    n = 10000
    seed(path, n, {})
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=2 << 20, write_memory=0) as db:
        db.execute("SET compact_ratio=0")
        db.execute("BEGIN")
        for k in range(1, n + 1):
            for t in "ab":
                db.execute(f"UPDATE {t} SET v=? WHERE k=?", (k, k))
        assert db.paged_spill_stats["undo_pages"] > 0
        assert db.paged_write_stats["pending_records"] == 2 * n
        db.execute("COMMIT")
        assert db.paged_write_stats["updates"] == 2 * n
        assert db.paged_spill_stats["undo_pages"] == db.paged_spill_stats["undo_memory"] == 0
        assert db.memory_stats["peak"] <= 2 << 20
        print("alternating 20000 updates, peak bytes", db.memory_stats["peak"], flush=True)
    verify(path, {t: [(k, k) for k in range(1, n + 1)] for t in "ab"}, {})


def mixed(path, options):
    n = 800
    seed(path, n, options)
    initial = [(k, 0) for k in range(1, n + 1)]
    for end in ("ROLLBACK", "COMMIT"):
        with dsadb.connect(live=str(path), paged_write=True, write_memory=0, memory_limit=4 << 20,
                           **options) as db:
            q = db.execute
            q("SET compact_ratio=0")
            q("SET paged_statement_batches=always")
            q("SET paged_statement_rows=23")
            q("BEGIN")
            for k in range(1, n + 1):
                q("UPDATE a SET v=? WHERE k=?", (k, k))
                q("DELETE FROM b WHERE k=?", (k,))
                q("INSERT INTO b VALUES(?,?)", (k, 2 * k))
            q("SAVEPOINT outer_point")
            before = db.paged_write_stats["pending_records"]
            for i in range(450):
                q("UPDATE a SET v=v+1 WHERE k=1")
                q("UPDATE b SET v=v+1 WHERE k=1")
            q("SAVEPOINT inner_point")
            for k in range(1, n + 1):
                q("DELETE FROM a WHERE k=?", (k,))
                q("INSERT INTO a VALUES(?,99)", (k,))
            q("ROLLBACK TO inner_point")
            assert q("SELECT v FROM a WHERE k=1") == [(451,)]
            assert q("SELECT v FROM b WHERE k=1") == [(452,)]
            q("RELEASE inner_point")
            for i in range(2):
                q("ROLLBACK TO outer_point")
                assert db.paged_write_stats["pending_records"] == before
                assert q("SELECT k,v FROM a ORDER BY k") == [(k, k) for k in range(1, n + 1)]
                assert q("SELECT k,v FROM b ORDER BY k") == [(k, 2*k) for k in range(1, n + 1)]
                if i == 0:
                    # Append over the abandoned suffix and rewind to the same partial page.
                    for k in range(1, 551):
                        q("UPDATE a SET v=99 WHERE k=?", (k,))
                        q("DELETE FROM b WHERE k=?", (k,))
            q("RELEASE outer_point")
            try:
                q("UPDATE a SET v=790-k")
            except dsadb.Error as e:
                assert "check" in str(e).lower(), e
            else:
                raise AssertionError("late CHECK accepted")
            assert db.paged_write_stats["pending_records"] == before
            assert q("SELECT k,v FROM a ORDER BY k") == [(k, k) for k in range(1, n + 1)]
            q("UPDATE a SET v=10001 WHERE k=1")
            q(end)
            assert db.paged_spill_stats["undo_pages"] == db.paged_spill_stats["undo_memory"] == 0
            stats = db.paged_write_stats
            assert tuple(stats[k] for k in ("updates", "deletes", "inserts")) == (
                (n+1, n, n) if end == "COMMIT" else (0, 0, 0)), stats
            db.integrity_check()
        expected = {"a": initial, "b": initial}
        if end == "COMMIT":
            expected = {"a": [(1, 10001)] + [(k, k) for k in range(2, n + 1)],
                        "b": [(k, 2*k) for k in range(1, n + 1)]}
        verify(path, expected, options)
    print("mixed changes, duplicate keys over time, nested savepoints, late CHECK and reopen passed",
          "sealed" if options else "plain", flush=True)


def interrupted(path):
    n = 500
    seed(path, n, {})
    for commit in (False, True):
        pid = os.fork()
        if pid == 0:
            try:
                db = dsadb.connect(live=str(path), paged_write=True, memory_limit=4 << 20, write_memory=0)
                db.execute("BEGIN")
                for k in range(1, n + 1):
                    for t in "ab":
                        db.execute(f"UPDATE {t} SET v=? WHERE k=?", (k, k))
                assert db.paged_spill_stats["undo_pages"]
                if commit:
                    db.execute("COMMIT")
            except BaseException:
                os._exit(1)
            os._exit(0)
        assert os.waitpid(pid, 0)[1] == 0
        verify(path, {t: [(k, k if commit else 0) for k in range(1, n+1)] for t in "ab"}, {})
    print("reopened before and after commit without closing the writer")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    alternating(root / "small")
    mixed(root / "plain", {})
    mixed(root / "sealed", {"key": "undo test", "key_iterations": 2000})
    interrupted(root / "process")
