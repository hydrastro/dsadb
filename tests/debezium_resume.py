"""Interrupt the real connector before, during and after a sink write in a large commit.

The target stores full mutation identities from a fixture with numbered
versions. A duplicate delivery is permitted, a missing version is not.
Run with the same dependencies as tests/debezium.py, plus PostgreSQL
connections over loopback. JVM output stays in the test directory.
"""
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time

N = 66000
CHANGED = 1200


def consume(port, phase):
    from pydbzengine import BasePythonChangeHandler, DebeziumJsonEngine
    done = threading.Event()
    with sqlite3.connect("target.db") as db:
        db.execute("CREATE TABLE IF NOT EXISTS applied (mutation TEXT PRIMARY KEY)")
        db.execute("CREATE TABLE IF NOT EXISTS state (id INTEGER PRIMARY KEY, rev INTEGER NOT NULL)")
        db.execute("CREATE TABLE IF NOT EXISTS pending (phase TEXT PRIMARY KEY)")
    db.close()

    def block(batch):
        # The connector has not received a successful callback yet.
        Path("blocked").write_text(json.dumps([batch[0], batch[-1]]))
        time.sleep(180)
        raise AssertionError("consumer was not interrupted")


    class Sink(BasePythonChangeHandler):
        def handle_batch(self, records):
            batch = []
            for record in records:
                if not record.value():
                    continue
                event = json.loads(str(record.value()))
                if not event or event.get("op") not in ("r", "c", "u", "d"):
                    continue
                before, after = event.get("before") or {}, event.get("after") or {}
                key = (after or before)["id"]
                source = event["source"]
                batch.append([source["table"], event["op"], key, before.get("rev"),
                              after.get("rev"), source.get("lsn")])
            if not batch:
                return
            stop = (phase in ("before", "during") and any(op == "c" and k >= 32000 for _, op, k, *_ in batch)) or (
                phase == "after" and any(op == "d" and k >= 600 for _, op, k, *_ in batch))
            # A separate durable trace records even deliveries rolled back
            # by the kill. The transaction below is the actual sink.
            with open(phase + ".jsonl", "a") as sink:
                for row in batch:
                    sink.write(json.dumps(row) + "\n")
                sink.flush()
                os.fsync(sink.fileno())
            if stop and phase == "before":
                block(batch)
            target = sqlite3.connect("target.db")
            try:
                with target:
                    for i, (table, op, k, old, new, _) in enumerate(batch):
                        # This fixture assigns a new revision to every update.
                        # Several independent mutations have the same LSN.
                        token = json.dumps([table, op, k, old, new])
                        if target.execute("INSERT OR IGNORE INTO applied VALUES (?)", (token,)).rowcount:
                            if op == "d":
                                target.execute("DELETE FROM state WHERE id=?", (k,))
                            else:
                                target.execute("INSERT OR REPLACE INTO state VALUES (?,?)", (k, new))
                        if stop and phase == "during" and i == len(batch) // 2:
                            target.execute("INSERT INTO pending VALUES (?)", (phase,))
                            block(batch)
            finally:
                target.close()
            if stop:
                block(batch)
            if any(k == -1 for _, _, k, *_ in batch):
                done.set()

    props = {
        "name": "dsadb", "connector.class": "io.debezium.connector.postgresql.PostgresConnector",
        "offset.storage": "org.apache.kafka.connect.storage.FileOffsetBackingStore",
        "offset.storage.file.filename": str(Path("offsets.dat").resolve()),
        "offset.flush.interval.ms": "50", "max.batch.size": "256", "max.queue.size": "2048",
        "database.hostname": "127.0.0.1", "database.port": str(port),
        "database.user": "dsadb", "database.password": "dsadb", "database.dbname": "dsadb",
        "topic.prefix": "dsadb", "plugin.name": "pgoutput", "slot.name": "debezium",
        "publication.name": "dbz", "publication.autocreate.mode": "disabled", "snapshot.mode": "initial",
        "key.converter.schemas.enable": "false", "value.converter.schemas.enable": "false",
    }
    engine = DebeziumJsonEngine(properties=props, handler=Sink())
    worker = threading.Thread(target=engine.run, daemon=True)
    worker.start()
    deadline = time.monotonic() + 170
    while not done.wait(0.1):
        if not worker.is_alive() or time.monotonic() >= deadline:
            os._exit(3)
    os._exit(0)


def wait_until(process, predicate, label, timeout=100):
    deadline = time.monotonic() + timeout
    while not predicate():
        if process.poll() is not None or time.monotonic() >= deadline:
            raise AssertionError((label, process.poll()))
        time.sleep(0.1)


def produce(q):
    q("BEGIN")
    q(f"INSERT INTO t SELECT value,0 FROM generate_series(1,{N})")
    q(f"UPDATE t SET rev=1 WHERE id BETWEEN 1 AND {CHANGED}")
    q("INSERT INTO excluded VALUES (1, 0)")
    q(f"DELETE FROM t WHERE id BETWEEN 1 AND {CHANGED}")
    q(f"INSERT INTO t SELECT value,2 FROM generate_series(1,{CHANGED})")
    q(f"UPDATE t SET rev=3 WHERE id BETWEEN 1 AND {CHANGED}")
    q("COMMIT")


def check_history(work, cut, expected):
    history, state, unique, positions = {}, {}, set(), set()
    duplicates = 0
    for phase in (cut, "restart"):
        with (work / (phase + ".jsonl")).open() as stream:
            for line in stream:
                table, op, k, old, new, lsn = json.loads(line)
                assert table == "t", ("unpublished change", table, k)
                identity = (op, k, old, new)
                if identity in unique:
                    duplicates += 1
                else:
                    unique.add(identity)
                    history.setdefault(k, []).append((op, old, new))
                if op == "d":
                    state.pop(k, None)
                else:
                    state[k] = new
                if k > 0 and op == "c" and new == 0:
                    positions.add(lsn)
    assert state == expected, ("final state", len(state), len(expected))
    assert set(history) == set(range(-1, N + 1))
    assert history[0] == [("r", None, 0)] and history[-1] == [("c", None, 0)]
    for k in range(1, N + 1):
        want = [("c", None, 0)]
        if k <= CHANGED:
            want.extend([("u", 0, 1), ("d", 1, None), ("c", None, 2), ("u", 2, 3)])
        if k == 1:
            want.append(("u", 3, 4))
        assert history[k] == want, (k, history[k], want)
    target = sqlite3.connect(work / "target.db")
    try:
        assert target.execute("SELECT COUNT(*) FROM pending").fetchone() == (0,), "unfinished batch committed"
        actual = dict(target.execute("SELECT id,rev FROM state"))
        assert actual == expected, ("durable sink state", len(actual), len(expected))
        applied = {tuple(json.loads(s)) for s, in target.execute("SELECT mutation FROM applied")}
        assert applied == {("t", *mutation) for mutation in unique}, "ledger missed a mutation"
    finally:
        target.close()
    # Each initial insert has a position of its own, past one span too.
    assert len(positions) == N, len(positions)
    print(cut, "sink write, unique mutations", len(unique), "duplicates", duplicates,
          "initial insert positions", len(positions), "rows", len(expected), flush=True)


def trial(program, cut, work):
    import psycopg
    from pgoutput import Server
    server = Server(program, str(work / "db"))
    try:
        with psycopg.connect(f"host=127.0.0.1 port={server.port} user=dsadb dbname=dsadb",
                             autocommit=True) as db:
            q = db.execute
            q("CREATE TABLE t(id INT PRIMARY KEY, rev INT)")
            q("ALTER TABLE t REPLICA IDENTITY FULL")
            q("CREATE TABLE excluded(id INT PRIMARY KEY, rev INT)")
            q("INSERT INTO t VALUES (0,0)")
            q("CREATE PUBLICATION dbz FOR TABLE t")

            def active():
                row = q("SELECT active FROM pg_replication_slots WHERE slot_name='debezium'").fetchone()
                return bool(row and row[0])

            for phase in (cut, "restart"):
                log = work / (phase + ".log")
                with log.open("wb") as stream:
                    child = subprocess.Popen([sys.executable, "-B", str(Path(__file__).resolve()),
                                              "child", str(server.port), phase], cwd=work, stdout=stream,
                                             stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                try:
                    if phase != "restart":
                        wait_until(child, lambda: active() and (work / (cut + ".jsonl")).exists(), "snapshot")
                        produce(q)
                        wait_until(child, lambda: (work / "blocked").exists(), "cut")
                        offsets = work / "offsets.dat"
                        wait_until(child, lambda: offsets.exists() and offsets.stat().st_size, "offsets")
                        child.kill()
                        child.wait(timeout=15)
                        deadline = time.monotonic() + 15
                        while active() and time.monotonic() < deadline:
                            time.sleep(0.05)
                        assert not active(), "replication slot still busy"
                        q("UPDATE t SET rev=4 WHERE id=1")
                        q("INSERT INTO excluded VALUES (2,1)")
                        q("INSERT INTO t VALUES (-1,0)")
                    else:
                        assert child.wait(timeout=180) == 0, "restart missed the marker"
                except BaseException:
                    print(log.read_text(errors="replace")[-2000:])
                    raise
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait(timeout=15)
            check_history(work, cut, dict(q("SELECT id,rev FROM t").fetchall()))
    finally:
        server.stop()


if __name__ == "__main__":
    if sys.argv[1] == "child":
        consume(int(sys.argv[2]), sys.argv[3])
    else:
        for point in ("before", "during", "after"):
            with tempfile.TemporaryDirectory() as directory:
                trial(str(Path(sys.argv[1]).resolve()), point, Path(directory))
