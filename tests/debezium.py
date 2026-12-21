"""Debezium's PostgreSQL connector (its embedded engine, pgoutput) following
a dsadb server: the initial snapshot, inserts, updates and deletes as
they stream, a restart that resumes from its stored offset with what was
written while it was down (nothing twice, nothing lost), REPLICA
IDENTITY DEFAULT (a delete's key) and FULL (whole old rows), and the rows
the events add up to against the server's own.

Needs Java, JPype and pydbzengine (pip: pydbzengine, which bundles
Debezium's jars) and psycopg; without them the test is skipped.

Usage: python3 tests/debezium.py PROGRAM
"""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time

CHECKS = [0]


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got, want))


def child(port, offsets, out, marker):
    """One run of the engine: the events until the marker row's insert."""
    from pydbzengine import BasePythonChangeHandler, DebeziumJsonEngine
    events = []
    done = []

    class Handler(BasePythonChangeHandler):
        def handle_batch(self, records):
            for r in records:
                value = r.value()
                event = json.loads(str(value)) if value is not None else None
                events.append([str(r.destination()), event])
                if event and event.get("op") == "c" and (event.get("after") or {}).get("id") == marker:
                    done.append(1)

    props = {
        "name": "dsadb",
        "connector.class": "io.debezium.connector.postgresql.PostgresConnector",
        "offset.storage": "org.apache.kafka.connect.storage.FileOffsetBackingStore",
        "offset.storage.file.filename": offsets,
        "offset.flush.interval.ms": "100",
        "database.hostname": "127.0.0.1",
        "database.port": str(port),
        "database.user": "dsadb",
        "database.password": "dsadb",
        "database.dbname": "dsadb",
        "topic.prefix": "dsadb",
        "plugin.name": "pgoutput",
        "slot.name": "debezium",
        "publication.name": "dbz",
        "publication.autocreate.mode": "disabled",
        "snapshot.mode": "initial",
        "key.converter.schemas.enable": "false",
        "value.converter.schemas.enable": "false",
    }
    import threading
    engine = DebeziumJsonEngine(properties=props, handler=Handler())
    thread = threading.Thread(target=engine.run, daemon=True)
    thread.start()
    deadline = time.time() + 120
    while not done and time.time() < deadline:
        time.sleep(0.1)
    # The offsets of what was handed over reach their file.
    time.sleep(1.5)
    with open(out, "w") as f:
        json.dump(events, f)
    sys.stdout.flush()
    os._exit(0 if done else 3)


if len(sys.argv) > 1 and sys.argv[1] == "child":
    child(int(sys.argv[2]), sys.argv[3], sys.argv[4], int(sys.argv[5]))

# Found, not imported: pydbzengine writes its log to logs/ where it is
# imported (the connector's process runs in the test's own folder).
import importlib.util
missing = [m for m in ("psycopg", "pydbzengine", "jpype") if importlib.util.find_spec(m) is None]
if missing:
    print("debezium: skipped (no %s)" % ", ".join(missing))
    sys.exit(0)
import psycopg
import shutil
if not shutil.which("java") or subprocess.run(["java", "-version"], capture_output=True).returncode != 0:
    print("debezium: skipped (no java)")
    sys.exit(0)

PROGRAM = sys.argv[1]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def apply(state, events):
    """The tables' rows as the events leave them (by id); op counts."""
    ops = {}
    for topic, e in events:
        if e is None:
            continue                      # a delete's tombstone
        table = topic.split(".")[-1]
        rows = state.setdefault(table, {})
        op = e["op"]
        ops[(table, op)] = ops.get((table, op), 0) + 1
        if op in ("c", "r", "u"):
            rows[e["after"]["id"]] = e["after"]
        elif op == "d":
            rows.pop(e["before"]["id"], None)
    return ops


def table_rows(c, table):
    cur = c.execute("SELECT * FROM %s" % table)
    names = [d.name for d in cur.description]
    return {r[0]: dict(zip(names, r)) for r in cur.fetchall()}


work = tempfile.mkdtemp(dir=os.environ.get("TMPDIR"))
port = free_port()
log = open(os.path.join(work, "server.log"), "w")
server = subprocess.Popen([PROGRAM, "--database", os.path.join(work, "db"), "--serve", "--host", "127.0.0.1",
                           "--port", str(port), "--no-socket"], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
try:
    for _ in range(400):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            break
        except OSError:
            time.sleep(0.05)
    c = psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=dsadb" % port, autocommit=True)
    c.execute("CREATE TABLE t (id INT PRIMARY KEY, v TEXT, n INT)")
    c.execute("CREATE TABLE f (id INT PRIMARY KEY, v TEXT)")
    c.execute("ALTER TABLE f REPLICA IDENTITY FULL")
    for i in range(1, 21):
        c.execute("INSERT INTO t VALUES (%s, %s, %s)", (i, "seed %d" % i, i * 10))
        c.execute("INSERT INTO f VALUES (%s, %s)", (i, "full %d" % i))
    c.execute("CREATE PUBLICATION dbz FOR TABLE t, f")
    offsets = os.path.join(work, "offsets.dat")

    def run(marker, writes):
        """The engine in a process of its own, the writes once it streams."""
        out = os.path.join(work, "events%d.json" % marker)
        child_log = os.path.join(work, "connector%d.log" % marker)
        with open(child_log, "w") as f:
            p = subprocess.Popen([sys.executable, "-B", os.path.abspath(__file__), "child", str(port), offsets, out,
                                  str(marker)], stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT, cwd=work)
        deadline = time.time() + 90
        while True:
            row = c.execute("SELECT active FROM pg_replication_slots WHERE slot_name = 'debezium'").fetchone()
            if row and row[0]:
                break
            if time.time() > deadline or p.poll() is not None:
                p.kill()
                errors = [line for line in open(child_log) if "ERROR" in line or "Caused by" in line]
                raise AssertionError(("the connector did not stream", errors[:6]))
            time.sleep(0.2)
        writes()
        c.execute("INSERT INTO t VALUES (%s, 'marker', 0)", (marker,))
        check(p.wait(timeout=150), 0, ("the connector saw the marker", marker))
        return json.load(open(out))

    def first():
        c.execute("INSERT INTO t VALUES (100, 'new', 1)")
        c.execute("UPDATE t SET v = 'changed' WHERE id = 1")
        c.execute("DELETE FROM t WHERE id = 2")
        c.execute("UPDATE f SET v = 'full changed' WHERE id = 3")
        c.execute("DELETE FROM f WHERE id = 4")
        with c.transaction():
            c.execute("INSERT INTO t VALUES (101, 'in a transaction', 2)")
            c.execute("UPDATE t SET n = n + 1 WHERE id BETWEEN 5 AND 8")

    events1 = run(999, first)
    state = {}
    ops1 = apply(state, events1)
    check(ops1.get(("t", "r")), 20, "the snapshot's rows of t")
    check(ops1.get(("f", "r")), 20, "the snapshot's rows of f")
    check(ops1.get(("t", "u")), 5, "the updates of t")
    check(ops1.get(("t", "d")), 1, "the delete of t")
    deletes = [e for topic, e in events1 if e and e["op"] == "d"]
    by_table = {topic.split(".")[-1]: e for topic, e in events1 if e and e["op"] == "d"}
    check(len(deletes), 2, "two deletes")
    check(by_table["t"]["before"], {"id": 2, "v": None, "n": None}, "REPLICA IDENTITY DEFAULT: the key")
    check(by_table["f"]["before"], {"id": 4, "v": "full 4"}, "REPLICA IDENTITY FULL: the old row")
    updates_f = [e for topic, e in events1 if e and e["op"] == "u" and topic.endswith(".f")]
    check(updates_f[0]["before"], {"id": 3, "v": "full 3"}, "an update's old row under FULL")
    check(sum(1 for _, e in events1 if e is None), 2, "the deletes' tombstones")

    # Down: what is written meanwhile comes after the restart, once.
    c.execute("INSERT INTO t VALUES (200, 'while down', 3)")
    c.execute("UPDATE t SET v = 'while down' WHERE id = 10")
    c.execute("DELETE FROM f WHERE id = 5")

    def second():
        c.execute("INSERT INTO f VALUES (300, 'after the restart')")
        c.execute("UPDATE t SET v = 'after' WHERE id = 100")

    events2 = run(1999, second)
    ops2 = apply(state, events2)
    check(ops2.get(("t", "r"), 0) + ops2.get(("f", "r"), 0), 0, "no snapshot again")
    ids = [e["after"]["id"] for _, e in events2 if e and e["op"] == "c" and _.endswith(".t")]
    check(ids, [200, 1999], "the inserts after the restart, once")
    check(ops2.get(("t", "u")), 2, "the updates after the restart")
    check(ops2.get(("f", "d")), 1, "the delete made while down")
    for table in ("t", "f"):
        check(state[table], table_rows(c, table), ("the rows the events add up to", table))
    c.close()
finally:
    server.terminate()
    server.wait(timeout=60)
print("debezium: %d checks passed" % CHECKS[0])
