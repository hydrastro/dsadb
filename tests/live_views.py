"""Concurrent paged handles pin independent committed WAL generations."""
import importlib.util
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time

exe, module = sys.argv[1:3]
spec = importlib.util.spec_from_file_location("dsadb", module)
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def reader(path):
    return dsadb.connect(live=str(path), reader=True)


def writer(path):
    return dsadb.connect(live=str(path), paged_write=True, write_memory=256)


def seed(path):
    with dsadb.connect(live=str(path)) as db:
        assert db.live_view_stats is None
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, n INT, v TEXT)")
        db.execute("INSERT INTO t VALUES (1,0,'base'),(2,0,'two')")
        db.vacuum_indexed()


def expect(status, fn, *args, **kwargs):
    try:
        fn(*args, **kwargs)
    except dsadb.Error as e:
        assert e.status == status, (e.status, str(e), status)
    else:
        raise AssertionError((status, fn))


def read(db):
    return db.execute("SELECT ROW_ID(), k, n, v FROM t ORDER BY k")


def ages(path):
    seed(path)
    first, second = reader(path), reader(path)
    zero = first.live_view_stats
    assert zero == second.live_view_stats and zero["reader"]
    expect("BUSY", dsadb.connect, live=str(path))
    expect("BUSY", dsadb.compact_paged, str(path))
    expect("BUSY", dsadb.rebuild_live_index, str(path))
    w = writer(path)
    expect("BUSY", writer, path)
    assert not w.live_view_stats["reader"]
    w.execute("SET checkpoint_pages=3")
    w.execute("BEGIN")
    w.execute("UPDATE t SET v=?, n=1 WHERE k=1", ("x"*9201,))
    w.execute("SAVEPOINT s")
    w.execute("DELETE FROM t WHERE k=2")
    with reader(path) as r:
        assert read(r) == [(1,1,0,"base"), (2,2,0,"two")]
        assert r.live_view_stats == zero
    w.execute("ROLLBACK TO s")
    w.execute("COMMIT")
    assert w.live_view_stats["deferred"] == 1
    middle = reader(path)
    pinned = middle.live_view_stats
    assert pinned["serial"] == zero["serial"]+1 and pinned["mapped_pages"] >= 2
    w.execute("BEGIN")
    w.execute("DELETE FROM t WHERE k=1")
    w.execute("INSERT INTO t VALUES(1,2,'recycled')")
    w.execute("COMMIT")
    assert w.live_view_stats["deferred"] == 2
    newest = reader(path)
    w.close()
    # Read late, including the first time a page is decoded on each handle.
    for r in (first,second):
        assert read(r) == [(1,1,0,"base"),(2,2,0,"two")]
        assert r.execute("SELECT n FROM t WHERE k=1") == [(0,)]
        assert r.live_view_stats == zero
    assert read(middle) == [(1,1,1,"x"*9201),(2,2,0,"two")]
    assert read(newest) == [(3,1,2,"recycled"),(2,2,0,"two")]
    assert newest.live_view_stats["serial"] == pinned["serial"]+1
    for r in (first,second,middle,newest):
        r.integrity_check()
        expect("STATE", r.execute, "UPDATE t SET n=100")
    with writer(path) as w:
        w.execute("UPDATE t SET n=3 WHERE k=1")
        expect("BUSY", w.execute, "CHECKPOINT")
        first.close()
        newest.close()
        second.close()
        expect("BUSY", w.execute, "CHECKPOINT")
        assert middle.live_view_stats == pinned
        assert middle.execute("SELECT n FROM t WHERE ROW_ID()=1") == [(1,)]
        middle.close()
        w.execute("CHECKPOINT")
        v = w.live_view_stats
        assert v["wal_pages"] == 2 and v["epoch"] > zero["epoch"] and v["checkpoints"] == 1
        with reader(path) as r:
            assert read(r) == [(3,1,3,"recycled"),(2,2,0,"two")]
            assert v["serial"] == r.live_view_stats["serial"]
    with dsadb.connect(live=str(path)) as resident:
        expect("BUSY", reader, path)
        expect("BUSY", writer, path)
        resident.integrity_check()


def pressure(path):
    seed(path)
    with writer(path) as w:
        w.execute("SET checkpoint_pages=0, paged_wal_pages=6")
        assert w.execute("SHOW paged_wal_pages") == [("6",)]
        a = reader(path)
        w.execute("UPDATE t SET n=1 WHERE k=1")
        b = reader(path)
        w.execute("UPDATE t SET n=2 WHERE k=1")
        assert w.live_view_stats["wal_pages"] == 6, w.live_view_stats
        before = w.live_view_stats["serial"]
        assert (path/"dsadb.wal").stat().st_size <= 6*(4128 if os.environ.get("DSADB_TEST_KEY") else 4096)
        expect("BUSY", w.execute, "DELETE FROM t WHERE k=1")
        assert not w.in_transaction and w.paged_write_stats["pending_bytes"] == 0
        assert w.execute("SELECT n FROM t WHERE k=1") == [(2,)]
        w.execute("BEGIN")
        w.execute("UPDATE t SET n=3, v=? WHERE k=1", ("z"*5000,))
        expect("BUSY", w.execute, "COMMIT")
        assert w.in_transaction and w.live_view_stats["serial"] == before
        assert w.execute("SELECT n FROM t WHERE k=1") == [(3,)]
        with reader(path) as r:
            assert r.execute("SELECT n FROM t WHERE k=1") == [(2,)]
        assert read(a)[0][2] == 0 and read(b)[0][2] == 1
        b.close()
        expect("BUSY", w.execute, "COMMIT")
        a.close()
        w.execute("COMMIT")
        assert w.live_view_stats["serial"] == before+1
        assert w.live_view_stats["wal_pages"] <= 6
        w.execute("BEGIN")
        w.execute("SAVEPOINT keep")
        w.execute("UPDATE t SET v=? WHERE k=2", ("L"*50000,))
        expect("LIMIT", w.execute, "COMMIT")
        assert w.in_transaction
        assert w.execute("SELECT v FROM t WHERE k=2") == [("L"*50000,)]
        w.execute("ROLLBACK TO keep")
        w.execute("UPDATE t SET n=4 WHERE k=2")
        w.execute("COMMIT")
    with dsadb.connect(live=str(path)) as db:
        assert read(db) == [(1,1,3,"z"*5000),(2,2,4,"two")]
        db.integrity_check()


def worker(path, mode):
    if mode == "capture":
        return capture(path)
    if mode == "read":
        db = reader(path)
        print("ready", flush=True)
        for _ in sys.stdin:
            print(db.execute("SELECT n FROM t WHERE k=1")[0][0], flush=True)
    elif mode == "write":
        db = writer(path)
        db.execute("UPDATE t SET n=42 WHERE k=1")
        db.execute("BEGIN")
        db.execute("UPDATE t SET n=77,v=? WHERE k=1", ("pending"*1200,))
        print("ready", flush=True)
        sys.stdin.readline()
    else:
        raise ValueError(mode)
    db.close()


def child(path, mode):
    p = subprocess.Popen([sys.executable, __file__, exe, module, mode, str(path)],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    assert p.stdout.readline().strip() == "ready"
    return p


def processes(path):
    seed(path)
    old = child(path, "read")
    try:
        w = child(path, "write")
        try:
            expect("BUSY", writer, path)
            out = subprocess.check_output([exe, "--database", path, "--paged", "-e",
                                           "SELECT n FROM t WHERE k=1"], text=True, timeout=15)
            assert out.splitlines()[-1] == "42"
            old.stdin.write("read\n")
            old.stdin.flush()
            assert old.stdout.readline().strip() == "0"
        finally:
            w.kill()
            w.wait(timeout=10)
        with writer(path) as db:
            assert read(db)[0] == (1,1,42,"base")
            db.execute("UPDATE t SET n=43 WHERE k=1")
            expect("BUSY", db.execute, "CHECKPOINT")
            old.stdin.write("read\n")
            old.stdin.flush()
            assert old.stdout.readline().strip() == "0"
            old.kill()
            old.wait(timeout=10)
            db.execute("CHECKPOINT")
    finally:
        if old.poll() is None:
            old.kill()
            old.wait(timeout=10)
    with reader(path) as db:
        assert read(db)[0] == (1,1,43,"base")


def retry_busy(fn):
    deadline = time.monotonic() + 15
    while True:
        try:
            return fn()
        except dsadb.Error as e:
            if e.status != "BUSY" or time.monotonic() >= deadline:
                raise
            time.sleep(0.001)


def capture(path):
    print("ready", flush=True)
    sys.stdin.readline()
    for _ in range(90):
        with retry_busy(lambda: reader(path)) as r:
            before = r.live_view_stats
            state = read(r)
            version = state[0][2]
            assert state[1][2] == version and before["serial"] == version + 3
            if version:
                assert state[0][3] == state[1][3] == str(version) * 2393
            time.sleep(0.0007)
            assert read(r) == state and r.live_view_stats == before


def concurrent(path):
    seed(path)
    p = child(path, "capture")
    try:
        with writer(path) as w:
            w.execute("SET checkpoint_pages=25")
            p.stdin.write("go\n")
            p.stdin.flush()
            for i in range(1,111):
                w.execute("BEGIN")
                w.execute("UPDATE t SET n=?,v=?", (i, str(i) * 2393))
                retry_busy(lambda: w.execute("COMMIT"))
            assert p.wait(timeout=45) == 0
            w.execute("CHECKPOINT")
            assert w.live_view_stats["wal_pages"] == 2
    finally:
        if p.poll() is None:
            p.kill()
            p.wait(timeout=10)
    with dsadb.connect(live=str(path)) as db:
        assert db.execute("SELECT n FROM t ORDER BY k") == [(110,), (110,)]


def lock_conflicts(path):
    # Hold the same short-lived capture locks externally so retries are
    # tested deterministically, independently of process scheduling.
    import fcntl
    seed(path)
    with writer(path) as w, (path / "dsadb.wal").open("rb") as gate:
        fcntl.flock(gate, fcntl.LOCK_EX)
        expect("BUSY", reader, path)
        fcntl.flock(gate, fcntl.LOCK_SH)
        w.execute("BEGIN")
        w.execute("UPDATE t SET n=100 WHERE k=1")
        expect("BUSY", w.execute, "COMMIT")
        assert w.in_transaction
        fcntl.flock(gate, fcntl.LOCK_UN)
        w.execute("COMMIT")
        with reader(path) as r:
            assert read(r)[0][2] == 100
        w.execute("CHECKPOINT")


def histories(path):
    seed(path)
    rng = random.Random(2023)
    pinned = []
    with writer(path) as w:
        w.execute("SET checkpoint_pages=32")
        for i in range(120):
            if i % 3 == 0:
                pinned.append((reader(path), read(w)))
            if len(pinned) > 7:
                r, state = pinned.pop(rng.randrange(len(pinned)))
                assert read(r) == state
                r.close()
            w.execute("BEGIN")
            w.execute("UPDATE t SET n=?,v=? WHERE k=1", (i, str(i)*rng.choice([0,5,2200,4011])))
            if i % 2:
                w.execute("UPDATE t SET k=3-k")
            w.execute("ROLLBACK" if i%7 == 0 else "COMMIT")
            r, state = rng.choice(pinned)
            assert read(r) == state and r.execute("SELECT n FROM t WHERE k=2") == [(state[1][2],)]
        for r,state in pinned:
            assert read(r) == state
            r.close()
        w.execute("CHECKPOINT")
        want = read(w)
    with dsadb.connect(live=str(path)) as db:
        assert read(db) == want


if __name__ == "__main__":
    if len(sys.argv) > 3:
        worker(Path(sys.argv[4]), sys.argv[3])
    else:
        with tempfile.TemporaryDirectory() as work:
            for test in (ages, pressure, processes, histories, lock_conflicts, concurrent):
                test(Path(work)/test.__name__)
                print("live views", test.__name__, "passed", flush=True)
