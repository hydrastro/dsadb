"""Private payload spill, rollback across migration and resident recovery."""
import importlib.util
import random
import re
import subprocess
import sys
import tempfile
from pathlib import Path

exe = sys.argv[1]
spec = importlib.util.spec_from_file_location("dsadb", sys.argv[2])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def base(path):
    db = dsadb.connect(live=str(path))
    assert db.paged_spill_stats is None
    db.execute("CREATE TABLE t(k INT PRIMARY KEY, label TEXT)")
    db.execute("INSERT INTO t VALUES (1,'before'),(2,'two')")
    db.vacuum_indexed()
    db.close()


def fail(db, sql, args=()):
    try:
        db.execute(sql, args)
    except dsadb.Error as e:
        return e.status
    raise AssertionError(sql)


def larger_than_memory(root):
    path = root / "large"
    base(path)
    budget = 512 * 1024
    options = dict(live=str(path), paged_write=True, memory_limit=budget,
                   write_memory=4096, temp_directory=str(root))
    count, width = 192, 32768
    db = dsadb.connect(**options)
    def value(k):
        return f"{k}-\0" + chr(65+k%26) * width
    for commit in (False, True):
        db.execute("BEGIN")
        db.execute("UPDATE t SET label='kept' WHERE k=1")
        db.execute("SAVEPOINT small")
        assert db.paged_spill_stats["active_bytes"] == 0
        db.execute("INSERT INTO t VALUES(3,?)", (value(10),))
        assert db.paged_spill_stats["active_bytes"] > width
        db.execute("ROLLBACK TO small")
        assert db.execute("SELECT * FROM t ORDER BY k") == [(1, "kept"), (2, "two")]
        for k in range(3, count + 3):
            db.execute("INSERT INTO t VALUES(?,?)", (k, value(k)))
        assert db.paged_write_stats["pending_bytes"] > budget * 12
        assert db.paged_spill_stats["active_bytes"] == db.paged_write_stats["pending_bytes"]
        assert not list(root.glob("dsadb-txn-*"))
        db.execute("SAVEPOINT large")
        db.execute("UPDATE t SET k=500 WHERE k=77")
        db.execute("DELETE FROM t WHERE k=3")
        assert db.execute("SELECT label FROM t WHERE k=500") == [(value(77),)]
        db.execute("ROLLBACK TO large")
        db.execute("RELEASE large")
        assert db.execute("SELECT label FROM t WHERE k=3") == [(value(3),)]
        assert db.execute("SELECT label FROM t WHERE k=77") == [(value(77),)]
        assert db.execute("SELECT label FROM t WHERE k=500") == []
        db.execute("COMMIT" if commit else "ROLLBACK")
        assert not db.paged_spill_stats["active_bytes"] and not db.paged_write_stats["pending_bytes"]
        if not commit:
            assert db.execute("SELECT * FROM t ORDER BY k") == [(1, "before"), (2, "two")]
    assert db.memory_stats["peak"] <= budget and db.paged_spill_stats["files"] == 2
    print("large rollback and commit", db.memory_stats, db.paged_spill_stats, flush=True)
    db.close()
    for mode in [dict(reader=True, memory_limit=budget), options, {}]:
        db = dsadb.connect(**dict({"live": str(path)}, **mode))
        assert db.execute("SELECT COUNT(*) FROM t") == [(count + 2,)]
        for k in range(3, count + 3):
            assert db.execute("SELECT label FROM t WHERE k=?", (k,)) == [(value(k),)]
        assert db.execute("SELECT label FROM t WHERE k=1") == [("kept",)]
        db.close()


    stats = dsadb.compact_paged(str(path), memory_limit=768*1024)
    print("large streaming compaction", stats, flush=True)
    assert stats["pages_after"] * 4096 > 7 * stats["memory_limit"]
    assert stats["segments"] == 1 and stats["serial_after"] == stats["serial_before"] + 1
    db = dsadb.connect(**options)
    assert db.live_index_stats["changed_slots"] == 0
    for k in range(3, count + 3):
        assert db.execute("SELECT label FROM t WHERE k=?", (k,)) == [(value(k),)]
    db.close()


def repeated(root):
    path = root / "hot"
    base(path)
    db = dsadb.connect(live=str(path), paged_write=True, write_memory=256, memory_limit=384*1024)
    db.execute("BEGIN")
    for j in range(1200):
        if j == 500:
            db.execute("SAVEPOINT a")
        if j == 900:
            db.execute("SAVEPOINT a")
        db.execute("UPDATE t SET label=? WHERE k=1", (str(j),))
    assert db.paged_write_stats["pending_records"] == 1200
    for limit in [900, 500]:
        db.execute("ROLLBACK TO a")
        db.execute("RELEASE a")
        assert db.paged_write_stats["pending_records"] == limit
        assert db.execute("SELECT label FROM t WHERE k=1") == [(str(limit-1),)]
    db.execute("COMMIT")
    assert db.paged_write_stats["updates"] == db.paged_write_stats["records"] == 500
    assert db.live_index_stats["changed_slots"] == 1
    db.close()
    db = dsadb.connect(live=str(path))
    assert db.execute("SELECT label FROM t WHERE k=1") == [("499",)]
    db.close()


def boundaries(root):
    path = root / "edges"
    base(path)
    rng = random.Random(802)
    payloads = [0, 3, 3990, 4076, 4095, 4096, 4097, 8192, 16389]
    current = {1: "before", 2: "two"}
    for threshold in (0, 1, 4, 63, 4096, 16384, 262144):
        db = dsadb.connect(live=str(path), paged_write=True, write_memory=threshold)
        assert db.paged_spill_stats["memory_threshold"] == threshold
        for _ in range(3):
            db.execute("BEGIN")
            for j in range(25):
                if j == 5:
                    db.execute("SAVEPOINT a")
                    saved = current.copy()
                if j == 17:
                    db.execute("ROLLBACK TO a")
                    current = saved
                k = rng.randrange(1, 10)
                text = str(j) + "λ" * rng.choice(payloads)
                if k in current:
                    db.execute("UPDATE t SET label=? WHERE k=?", (text, k))
                else:
                    db.execute("INSERT INTO t VALUES(?,?)", (k, text))
                current[k] = text
                assert db.execute("SELECT label FROM t WHERE k=?", (k,)) == [(text,)]
            db.execute("COMMIT")
            assert db.execute("SELECT * FROM t ORDER BY k") == sorted(current.items())
        db.close()
    db = dsadb.connect(live=str(path))
    assert db.execute("SELECT * FROM t ORDER BY k") == sorted(current.items())
    db.integrity_check()
    db.close()


def quota(root):
    path = root / "quota"
    base(path)
    options = dict(live=str(path), paged_write=True, write_memory=128)
    db = dsadb.connect(**options, write_spill_limit=4096)
    assert db.paged_spill_stats["file_limit"] == 4096
    db.execute("BEGIN")
    db.execute("UPDATE t SET label=? WHERE k=1", ("x"*3000,))
    db.execute("SAVEPOINT a")
    before = db.paged_write_stats
    fail(db, "UPDATE t SET label=? WHERE k=2", ("z"*2048,))
    assert db.paged_write_stats == before
    assert db.execute("SELECT label FROM t WHERE k=2") == [("two",)]
    for _ in range(3):
        db.execute("UPDATE t SET label=? WHERE k=2", ("q"*800,))
        db.execute("ROLLBACK TO a")
    db.execute("UPDATE t SET label='kept' WHERE k=2")
    db.execute("COMMIT")
    assert db.paged_spill_stats["peak_bytes"] <= 4096
    assert db.paged_spill_stats["bytes_written"] > 4096
    db.close()
    db = dsadb.connect(**options, write_spill_limit=0)
    fail(db, "INSERT INTO t VALUES (3,?)", ("k"*130,))
    assert not db.paged_spill_stats["files"]
    db.execute("INSERT INTO t VALUES (3,'small')")
    assert db.execute("SELECT k,label FROM t WHERE k IN (2,3) ORDER BY k") == [(2, "kept"), (3, "small")]
    db.close()


def first_index(root):
    path = root / "plain"
    db = dsadb.connect(live=str(path), memory_limit=96*1024*1024)
    db.execute("CREATE TABLE t(k INT PRIMARY KEY, label TEXT)")
    db.execute("INSERT INTO t SELECT value,'base' FROM generate_series(1,80000)")
    db.execute("DELETE FROM t WHERE k=31")
    db.execute("UPDATE t SET label='last' WHERE k=79999")
    db.close()
    assert not (path / "dsadb.idx").exists()
    # Too small to rewrite even the index. The old database remains readable.
    try:
        dsadb.compact_paged(str(path), memory_limit=65536)
    except dsadb.Error:
        pass
    else:
        raise AssertionError("unexpected compaction with insufficient budget")
    db = dsadb.connect(live=str(path), reader=True)
    assert db.execute("SELECT COUNT(*) FROM t") == [(79999,)]
    db.close()
    stats = dsadb.compact_paged(str(path), memory_limit=512*1024)
    assert stats["memory_peak"] < 512*1024 and not stats["indexed_before"]
    print("first index by paged replay", stats, flush=True)
    db = dsadb.connect(live=str(path), paged_write=True, memory_limit=192*1024)
    assert db.execute("SELECT ROW_ID(),label FROM t WHERE k=79999") == [(79999, "last")]
    assert db.execute("SELECT k FROM t ORDER BY k DESC LIMIT 2") == [(80000,), (79999,)]
    db.execute("INSERT INTO t VALUES(31,'back')")
    assert db.execute("SELECT ROW_ID() FROM t WHERE k=31") == [(80001,)]
    db.close()
    again = dsadb.compact_paged(str(path), memory_limit=512*1024)
    assert again["indexed_before"] and again["segments"] == 1
    db = dsadb.connect(live=str(path))
    assert db.execute("SELECT ROW_ID(),label FROM t WHERE k IN (31,79999) ORDER BY k") == [
        (80001, "back"), (79999, "last")]
    db.close()


def compact(root):
    path = root / "compact"
    base(path)
    db = dsadb.connect(live=str(path))
    db.execute("CREATE TABLE notes(v TEXT)")
    db.execute("INSERT INTO notes VALUES('a'),('b'),('c')")
    db.execute("CREATE TABLE empty(k INT PRIMARY KEY)")
    db.execute("INSERT INTO empty VALUES(3),(2),(1)")
    db.vacuum_indexed()
    db.close()
    db = dsadb.connect(live=str(path), paged_write=True, write_memory=0)
    db.execute("BEGIN")
    db.execute("UPDATE t SET k=3-k")
    db.execute("DELETE FROM notes WHERE ROW_ID()=2")
    db.execute("DELETE FROM empty")
    db.execute("INSERT INTO t VALUES (-10,?)", ("a\0b" * 4097,))
    db.execute("COMMIT")
    db.execute("DELETE FROM t WHERE k=2")
    db.execute("INSERT INTO t VALUES(2,'recycled')")
    query = "SELECT ROW_ID(),k,label FROM t ORDER BY k"
    want = db.execute(query)
    db.close()
    original = (path/"dsadb.instance").read_bytes()
    stats = dsadb.compact_paged(str(path), memory_limit=512*1024)
    assert stats["serial_before"]+1 == stats["serial_after"] and stats["segments"] == 3, stats
    assert original != (path/"dsadb.instance").read_bytes()
    for mode in [{}, dict(reader=True), dict(paged_write=True)]:
        db = dsadb.connect(live=str(path), **mode)
        assert db.execute(query) == want
        assert db.execute("SELECT ROW_ID(),v FROM notes ORDER BY ROW_ID()") == [(1,"a"),(3,"c")]
        assert db.execute("SELECT COUNT(*) FROM empty") == [(0,)]
        if mode:
            assert db.live_index_stats["tail_segments"] == db.live_index_stats["changed_slots"] == 0
            assert db.live_index_stats["base_serial"] == stats["serial_after"]
        db.integrity_check()
        db.close()
    db = dsadb.connect(live=str(path), paged_write=True)
    db.execute("INSERT INTO empty VALUES (100)")
    db.execute("INSERT INTO notes VALUES ('d')")
    assert db.execute("SELECT ROW_ID() FROM empty") == [(4,)]
    db.close()
    db = dsadb.connect(live=str(path))
    assert db.execute("SELECT ROW_ID() FROM notes WHERE v='d'") == [(4,)]
    db.close()
    # Use ordinary paged recovery for the first index. It does not expose
    # a writable SQL handle until the new index has been published.
    (path/"dsadb.idx").unlink()
    migrated = dsadb.compact_paged(str(path))
    assert not migrated["indexed_before"] and migrated["serial_after"] == stats["serial_after"]+3
    db = dsadb.connect(live=str(path), paged_write=True)
    db.execute("UPDATE notes SET v='after' WHERE ROW_ID()=4")
    db.close()
    result = subprocess.run([exe, "--database", path, "--compact-paged", "--memory-stats"],
                            text=True, capture_output=True, check=True)
    assert "segments=1" in result.stderr and "indexed_before=1" in result.stderr and "memory_peak=" in result.stderr, result.stderr
    db = dsadb.connect(live=str(path), reader=True)
    assert db.execute(query) == want
    assert db.live_index_stats["tail_segments"] == 0
    db.close()


def errors(root):
    path = root / "bad"
    base(path)
    db = dsadb.connect(live=str(path), paged_write=True, write_memory=256,
                       temp_directory=str(root / "absent"))
    db.execute("BEGIN")
    db.execute("UPDATE t SET label='saved' WHERE k=1")
    before = db.paged_write_stats
    fail(db, "UPDATE t SET label=? WHERE k=2", ("x"*3000,))
    assert db.paged_write_stats == before
    db.execute("COMMIT")
    assert db.execute("SELECT * FROM t ORDER BY k") == [(1, "saved"), (2, "two")]
    db.close()
    child = [exe, "--database", path, "--paged-write", "--write-memory", "0",
             "--memory-stats", "--temp-dir", root, "-e"]
    p = subprocess.run([*child, "BEGIN; UPDATE t SET label='aborted' WHERE k=2; ROLLBACK;"
                                "INSERT INTO t VALUES(3,'kept')"], text=True, capture_output=True, check=True)
    stats = {k: int(v) for k,v in re.findall(r"(\w+)=(\d+)", p.stderr)}
    assert stats["spill_files"] == 2 and stats["spill_active"] == 0 and stats["spill_written"] > 0
    assert not list(root.glob("dsadb-txn-*"))
    db = dsadb.connect(live=str(path), paged_write=True, write_memory=0)
    db.execute("BEGIN")
    db.execute("DELETE FROM t")
    db.close()
    db = dsadb.connect(live=str(path), reader=True)
    assert db.execute("SELECT * FROM t ORDER BY k") == [(1, "saved"), (2, "two"), (3, "kept")]
    db.close()


with tempfile.TemporaryDirectory() as work:
    folder = Path(work)
    larger_than_memory(folder)
    boundaries(folder)
    repeated(folder)
    errors(folder)
    quota(folder)
    compact(folder)
    first_index(folder)
print("paged transaction spill passed")
