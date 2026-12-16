#!/usr/bin/env python3
"""Exercise the installed CLI across sessions, using SQLite for compatible SQL."""
import hashlib
import os
from pathlib import Path
import random
import sqlite3
import subprocess
import sys
import tempfile
import time

binary = sys.argv[1]
runs = 0


def run(*args, expected=0, input_data=b""):
    global runs
    result = subprocess.run([binary, *args], input=input_data, capture_output=True)
    assert result.returncode == expected, (args, result.stderr)
    runs += 1
    return result


# COPY paths are SQL string literals. Temporary names can include quotes.
with tempfile.TemporaryDirectory(prefix="dsadb 'quoted ") as directory:
    data = b"CREATE TABLE t(i INTEGER);\nCOPY t FROM STDIN;\n1\n\\.\nCOPY t TO STDOUT;\nSELECT * FROM t;\n"
    proc = subprocess.run([binary, "--shell", "-XqAt", "-v", "ON_ERROR_STOP=1"],
                          input=data, capture_output=True, env=dict(os.environ, TMPDIR=directory))
    assert proc.returncode == 0 and proc.stdout == b"1\n1\n", proc
    assert not list(Path(directory).iterdir())


def query(db):
    result = run("--database", db, "-e", "SELECT id,n FROM t").stdout.decode().splitlines()
    assert result[0] == "id\tn"
    return sorted(tuple(map(int, row.split("\t"))) for row in result[1:])


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    live, snap, backup = root / "main", root / "seed.snap", root / "backup.snap"
    seed_sql = "CREATE TABLE t(id INT PRIMARY KEY,n INT); INSERT INTO t VALUES (1,10),(2,20)"
    run("--save", snap, "-e", seed_sql)
    digest = hashlib.sha256(snap.read_bytes()).digest()
    run("--database", live, "--load", snap, "-e", "SELECT * FROM t")
    assert b"STATE" in run("--database", live, "--load", snap, expected=1).stderr
    assert hashlib.sha256(snap.read_bytes()).digest() == digest
    assert b"uncommitted" in run("--database", live, "-e", "BEGIN; DELETE FROM t", expected=1).stderr
    assert query(live) == [(1, 10), (2, 20)]
    run("--database", live, "-e", "BEGIN; UPDATE t SET n=0; invalid", expected=1)
    assert query(live) == [(1, 10), (2, 20)]
    run("--database", live, "-e", "INSERT INTO t VALUES (3,30); invalid", expected=1)
    assert query(live) == [(1, 10), (2, 20), (3, 30)]
    for member in ("dsadb.pages", "dsadb.wal"):
        assert b"STATE" in run("--save", live / member, expected=1).stderr
    # Wait until the first process has written to its WAL while its stdin
    # stays open. The second process must see the held exclusive lock. The
    # log reuses its blocks, so the write shows in its bytes, not its size.
    wal = live / "dsadb.wal"
    before = hashlib.sha256(wal.read_bytes()).digest()
    proc = subprocess.Popen([binary, "--database", live], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        proc.stdin.write(b"UPDATE t SET n=n WHERE id=1;\n")
        proc.stdin.flush()
        until = time.monotonic() + 10
        while hashlib.sha256(wal.read_bytes()).digest() == before:
            assert proc.poll() is None and time.monotonic() < until
            time.sleep(.01)
        assert b"BUSY" in run("--database", live, "-e", "SELECT 1", expected=1).stderr
    finally:
        proc.communicate(timeout=10)
        assert proc.returncode == 0

    # Same-table INSERT SELECT and mixed conflicts survive reopen and checkpoint.
    derived = root / "derived"
    run("--database", derived, "-e", seed_sql.replace("id INT PRIMARY KEY,n INT", "id INT,n INT,PRIMARY KEY(id)"))
    run("--database", derived, "-e", "CREATE TABLE IF NOT EXISTS t(x TEXT); "
        "INSERT INTO t SELECT id+1,n+1 FROM t ON CONFLICT(id) DO NOTHING; CHECKPOINT")
    assert query(derived) == [(1,10),(2,20),(3,21)]
    run("--database", derived, "-e", "BEGIN; INSERT INTO t SELECT id+10,n FROM t; ROLLBACK")
    assert query(derived) == [(1,10),(2,20),(3,21)]

    oracle = sqlite3.connect(":memory:", isolation_level=None)
    oracle.executescript(seed_sql + "; INSERT INTO t VALUES (3,30);")
    rng = random.Random(20261207)
    for txn in range(60):
        statements = ["BEGIN", "SAVEPOINT s"]
        for i in range(6):
            row = rng.randrange(1, 55)
            statements.append(rng.choice([
                f"UPDATE t SET n=n+4 WHERE id < {row}",
                f"DELETE FROM t WHERE id={row}",
                f"INSERT INTO t VALUES ({1000+txn*6+i},{row})",
            ]))
        if txn % 3 == 0:
            statements.append("ROLLBACK TO s")
        statements.extend(["RELEASE s", "ROLLBACK" if txn % 5 == 0 else "COMMIT"])
        script = ";".join(statements)
        oracle.executescript(script)
        run("--database", live, "-e", script)
        if txn % 9 == 0:
            run("--database", live, "-e", "VACUUM")
        if txn % 7 == 0:
            run("--database", live, "-e", "CHECKPOINT")
        assert query(live) == sorted(oracle.execute("SELECT id,n FROM t"))
    oracle.close()
    run("--database", live, "--save", backup)
    copy = root / "copy"
    run("--load", backup, "--database", copy)
    assert query(copy) == query(live)
    # Large transactions cross WAL groups and trigger the default automatic checkpoint.
    big = root / "big"
    large = "x" * 55000
    script = ("BEGIN; CREATE TABLE payload(k INT PRIMARY KEY, s TEXT);" +
              "".join(f"INSERT INTO payload VALUES ({k},'{large}');" for k in range(84)) +
              "COMMIT;")
    run("--database", big, input_data=script.encode())
    size = (big / "dsadb.pages").stat().st_size
    # The automatic checkpoint copied the pages home. The log keeps its
    # blocks for later commits; an explicit CHECKPOINT gives them back.
    assert size > 4 * 1024 * 1024 and (big / "dsadb.wal").stat().st_size % 4096 == 0
    run("--database", big, "-e", "CHECKPOINT")
    assert (big / "dsadb.pages").stat().st_size == size and (big / "dsadb.wal").stat().st_size == 8192
    assert run("--database", big, "-e", "SELECT s FROM payload WHERE k=83").stdout == b"s\n" + large.encode() + b"\n"
    run("--database", big, "-e", "UPDATE payload SET s='small' WHERE k=83")
    assert (big / "dsadb.pages").stat().st_size == size
    assert (big / "dsadb.wal").stat().st_size >= 4 * 4096
    assert run("--database", big, "-e", "SELECT s FROM payload WHERE k=83").stdout == b"s\nsmall\n"
    run("--database", big, "-e", "DELETE FROM payload WHERE k<83; VACUUM")
    assert (big / "dsadb.pages").stat().st_size == 4096
    assert (big / "dsadb.wal").stat().st_size == 8192
    run("--database", big, "-e", "UPDATE payload SET k=84 WHERE k=83; INSERT INTO payload VALUES (85,'after')")
    assert run("--database", big, "-e", "SELECT k,s FROM payload ORDER BY k").stdout == b"k\ts\n84\tsmall\n85\tafter\n"
    chars, char_snap = root / "chars", root / "chars.snap"
    run("--database", chars, "-e", "CREATE TABLE t(id INT PRIMARY KEY,v VARCHAR(1)); "
        "INSERT INTO t VALUES(1,'é'),(1,'🐈'),(2,'ß') ON CONFLICT DO UPDATE SET v=excluded.v")
    assert run("--database", chars, "-e",
               "SELECT v,CHAR_LENGTH(v),OCTET_LENGTH(v) FROM t WHERE id=1").stdout.endswith("🐈\t1\t4\n".encode())
    run("--database", chars, "--save", char_snap, "-e", "VACUUM")
    for args in (("--database", chars), ("--load", char_snap)):
        assert b"CONSTRAINT" in run(*args, "-e", "UPDATE t SET v='xy'", expected=1).stderr
    typed, saved = root / "typed", root / "typed.snap"
    run("--database", typed, "-e", "CREATE TABLE t(id SMALLINT PRIMARY KEY,c CHAR(3),v VARCHAR(4));"
        "INSERT INTO t VALUES(-32768,'🐈','x'),(32767,'é','é');"
        "INSERT INTO t VALUES(-32768,'ab','🐈'),(-32768,'zz','s') "
        "ON CONFLICT DO UPDATE SET id=id+1,c=excluded.v WHERE c='🐈'")
    expected = "-32768\tzz \t2\n-32767\t🐈  \t0\n32767\té  \t0\n".encode()
    verify = "SELECT id,c,POSITION('z ' IN c) FROM t ORDER BY id"
    assert run("--database", typed, "-e", verify).stdout.endswith(expected)
    # A predicate skip emits no log bytes and leaves the stored key in place.
    wal = typed / "dsadb.wal"
    before = wal.read_bytes()
    run("--database", typed, "-e", "INSERT INTO t(id) VALUES(32767) "
        "ON CONFLICT DO UPDATE SET id=1/0 WHERE FALSE")
    assert wal.read_bytes() == before
    for maintenance in ("CHECKPOINT", "VACUUM"):
        run("--database", typed, "--save", saved, "-e", maintenance)
        for args in (("--database", typed), ("--load", saved)):
            assert run(*args, "-e", verify).stdout.endswith(expected)
            assert b"RANGE" in run(*args, "-e", "INSERT INTO t(id) VALUES(32768)", expected=1).stderr
            assert b"CONSTRAINT" in run(*args, "-e", "UPDATE t SET c='four'", expected=1).stderr
    num, image = root / "numbers", root / "numbers.snap"
    run("--database", num, "-e", "CREATE TABLE n(id BIGINT PRIMARY KEY,v DECIMAL(38,3)); "
        "INSERT INTO n VALUES (0,0),(-9223372036854775808,-0.0005),"
        "(9223372036854775807,123456789012345678901234567890.1234); DELETE FROM n WHERE id=0")
    sql = "SELECT id,v FROM n ORDER BY id"
    rows = (b"id\tv\n-9223372036854775808\t-0.001\n"
            b"9223372036854775807\t123456789012345678901234567890.123\n")
    for action in (None, "CHECKPOINT", "VACUUM"):
        if action:
            run("--database", num, "--save", image, "-e", action)
            assert run("--load", image, "-e", sql).stdout == rows
        assert run("--database", num, "--sort-memory", "1", "-e", sql).stdout == rows
        assert run("--database", num, "-e", "SELECT v FROM n WHERE id=-9223372036854775808").stdout.endswith(b"-0.001\n")
    defaults, defaults_snap = root / "defaults", root / "defaults.snap"
    run("--database", defaults, "-e", "CREATE TABLE prices(id BIGINT DEFAULT 7, "
        "v DECIMAL(8,2) NOT NULL DEFAULT 1.235, label CHAR(3) DEFAULT 'é');"
        "INSERT INTO prices DEFAULT VALUES")
    for action in (None, "CHECKPOINT", "VACUUM"):
        if action:
            run("--database", defaults, "--save", defaults_snap, "-e", action)
        sources = [("--database", defaults)] + ([("--load", defaults_snap)] if action else [])
        for args in sources:
            result = run(*args, "-e", "BEGIN; INSERT INTO prices DEFAULT VALUES; "
                "UPDATE prices SET label=DEFAULT; SELECT id,v,label FROM prices; ROLLBACK")
            assert result.stdout.count("7\t1.24\té  \n".encode()) == 2
    # Missing or damaged established members fail closed.
    (copy / "dsadb.wal").unlink()
    assert b"CORRUPT" in run("--database", copy, expected=1).stderr
    assert not (copy / "dsadb.wal").exists()
print(f"Live CLI invocations passed: {runs} (60 SQLite-checked transactions)")

with tempfile.TemporaryDirectory() as directory:
    # Shell commands, plain scripts and offline maintenance share one parser.
    live = Path(directory) / "shop"
    snap = Path(directory) / "shop.dsix"
    help_text = run("--help").stdout
    for opt in (b"--shell", b"--paged-write", b"--write-memory", b"--write-spill-limit",
                b"--save-indexed", b"--vacuum-indexed", b"--rebuild-live-index", b"--compact-paged"):
        assert opt in help_text, opt
    for args in [(live, "--compact-paged", "-c", "SELECT 1"),
                 ("--database", live, "--rebuild-live-index", "-f", "-"),
                 (live, "--paged-write", "--paged"), (live, "--paged-write", "--serve"),
                 (live, "--vacuum-indexed", "--paged"), (live, "--paged-write", "-e", "SELECT 1", "-X"),
                 ("-h", "invalid", "--write-memory", "64"), ("-h", "invalid", "--write-spill-limit", "64"),
                 ("-h", "invalid", "--vacuum-indexed"), ("-h", "invalid", "--compact-paged")]:
        assert b"usage:" in run(*args, expected=1).stderr, args
    assert not live.exists()

    read = "SELECT n FROM t WHERE id=1"
    run(live, "-X", "-v", "ON_ERROR_STOP=1", "--vacuum-indexed", "--save-indexed", snap,
        "-c", "CREATE TABLE t(id INT PRIMARY KEY, n INT)", "-c", "INSERT INTO t VALUES (1,10)")
    assert (live / "dsadb.idx").is_file() and snap.read_bytes()[:4] == b"DSIX"
    result = run("--database", live, "--paged-write", "--write-memory", "4K",
                 "--write-spill-limit", "1M", "--scan-stats", "-XqAt",
                 "-c", "UPDATE t SET n=n-1 WHERE id=1", "-c", read)
    assert result.stdout == b"9\n", result
    assert b"write_memory=4096 spill_limit=1048576" in result.stderr, result
    assert run(live, "--paged", "-e", read).stdout == b"n\n9\n"
    run(live, "--compact-paged")
    run(live, "--rebuild-live-index")
    assert run(live, "--paged", "-XAt", "-c", read).stdout == b"9\n"
    # A failed shell command must not overwrite the previous snapshot.
    saved = snap.read_bytes()
    run(live, "-X", "--save-indexed", snap, "-c", "SELECT * FROM absent", expected=1)
    run(live, "-X", "-v", "ON_ERROR_STOP=1", "--save-indexed", snap,
        input_data=b"SELECT * FROM absent;\n", expected=3)
    assert saved == snap.read_bytes()
    assert run("--load", snap, "--paged", "-XAt", "-c", read).stdout == b"10\n"
print("Shell, paged reads and writes, indexed snapshots and offline maintenance passed")

with tempfile.TemporaryDirectory() as directory:
    live = Path(directory) / "calendar"
    snapshot = Path(directory) / "calendar.snap"
    run("--database", live, "-e",
        "CREATE TABLE t(d DATE DEFAULT DATE '2000-02-29', t TIME(3),"
        "stamp TIMESTAMP(3) NOT NULL DEFAULT CURRENT_TIMESTAMP);"
        "INSERT INTO t(t) VALUES(TIME '23:59:59.9996'),(TIME '12:30:01.1234');")
    temporal_query = "SELECT d,t,stamp FROM t ORDER BY t"
    rows = run("--database", live, "-e", temporal_query).stdout.splitlines()[1:]
    assert len(rows) == 2
    first, second = [row.split(b"\t") for row in rows]
    assert first[:2] == [b"2000-02-29", b"00:00:00"]
    assert second[:2] == [b"2000-02-29", b"12:30:01.123"]
    assert first[2] == second[2] and first[2] != b"NULL"
    run("--database", live, "--save", snapshot, "-e", "CHECKPOINT; VACUUM")
    for args in (("--database", live), ("--load", snapshot)):
        assert run(*args, "-e", temporal_query).stdout.splitlines()[1:] == rows
        assert run(*args, "-e", "INSERT INTO t DEFAULT VALUES;"
                   "SELECT COUNT(*) AS n FROM t WHERE stamp IS NOT NULL").stdout.endswith(b"n\n3\n")
