"""Opt-in DSIX/DSLI v2 equality, ranges and IN lists, v1 fallback, row
agreement and live replay."""
import importlib.util
import os
import re
import random
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

EXE, MODULE = sys.argv[1:]
if os.environ.get("DSADB_TEST_KEY"):
    # The files' plain headers are read and rewritten here: sealed stores
    # (make test-encrypted) show none.
    print("paged secondary keys: skipped over sealed stores")
    sys.exit(0)
spec = importlib.util.spec_from_file_location("dsadb", MODULE)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
ON = ("--set", "paged_secondary=on")
OFF = ("--set", "paged_secondary=off")
PLAN = "PAGED B+ TREE USING SECONDARY KEY"
PAGE = 4096
SETUP = """
BEGIN;
CREATE TABLE t(k INT PRIMARY KEY, bucket INT, ticket INT UNIQUE, note TEXT);
CREATE INDEX bucket_idx ON t(bucket);
CREATE INDEX same_bucket ON t(bucket);
CREATE INDEX note_idx ON t(note);
INSERT INTO t SELECT value, value%199, value-600, 'row' FROM generate_series(1,1500);
DELETE FROM t WHERE k IN (2,256,300,1499);
UPDATE t SET bucket=NULL, ticket=NULL WHERE k IN (7,8);
INSERT INTO t VALUES (2000,-2147483648,2147483647,'low'),(2001,2147483647,-2147483648,'high');
CREATE TABLE other(v SMALLINT, b INT);
CREATE INDEX other_v ON other(v);
INSERT INTO other VALUES (-5,1),(3,2),(-5,3),(NULL,4);
CREATE TABLE duo(a INT,b INT);
CREATE INDEX pair_idx ON duo(a,b);
INSERT INTO duo VALUES (1,1),(3,2);
CREATE TABLE empty(v INT);
CREATE INDEX empty_idx ON empty(v);
COMMIT;
"""
POINT = "SELECT k,bucket,ticket,ROW_ID() FROM t WHERE bucket=41 ORDER BY ROW_ID()"


def run(*options, sql=None, fails=False):
    if sql is not None:
        options += ("-e", sql)
    p = subprocess.run([EXE, *options], input="", text=True, capture_output=True)
    assert p.returncode >= 0 and bool(p.returncode) == fails, (options, p.stderr)
    return p


def counter(proc, name):
    return int(re.search(rf"\b{name}=(\d+)", proc.stderr)[1])


def version(path):
    with path.open("rb") as file:
        return struct.unpack("<4sI", file.read(8))


def snapshots(folder):
    old, new = folder / "old.dsix", folder / "new.dsix"
    run("--save-indexed", old, *OFF, sql=SETUP)
    run("--load", old, "--save-indexed", new, *ON, sql="SELECT 1")
    # note TEXT has an index: typed postings (paged_secondary_types) in
    # posting lists, v38.
    assert version(old) == (b"DSIX", 1) and version(new) == (b"DSIX", 38)
    query = ("--load", new, "--paged")
    run(*query, "--integrity-check")
    run("--load", old, "--paged", *ON, "--integrity-check")
    assert PLAN not in run("--load", old, "--paged", *ON, sql="EXPLAIN " + POINT).stdout
    assert PLAN not in run(*query, *OFF, sql="EXPLAIN " + POINT).stdout
    assert PLAN in run(*query, *ON, sql="EXPLAIN " + POINT).stdout
    # Posting lists are the default.
    assert PLAN in run(*query, sql="EXPLAIN " + POINT).stdout
    for sql in [
        POINT, "SELECT k FROM t WHERE 41=bucket AND ticket<>-559 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket=41 ORDER BY ROW_ID() LIMIT 3 OFFSET 2",
        "SELECT k FROM t WHERE bucket=41 ORDER BY ROW_ID() DESC",
        "SELECT k FROM t WHERE bucket=41 ORDER BY k",
        "SELECT k FROM t WHERE bucket=41 AND k>250 ORDER BY k",
        "SELECT k FROM t WHERE bucket=1.5", "SELECT k FROM t WHERE bucket IS NULL ORDER BY k",
        "SELECT k FROM t WHERE ticket=0", "SELECT k FROM t WHERE ticket=2147483647",
        "SELECT k FROM t WHERE bucket=-2147483648", "SELECT COUNT(*) FROM t WHERE bucket=41",
        "SELECT k FROM t WHERE bucket=41 OR ticket=30 ORDER BY k",
        "SELECT b FROM other WHERE v=-5 ORDER BY ROW_ID()", "SELECT * FROM empty WHERE v=0",
        "SELECT b FROM duo WHERE a=1", "SELECT k FROM t WHERE note='low'",
    ]:
        answer = run("--load", new, sql=sql).stdout
        assert run(*query, *ON, sql=sql).stdout == answer, sql
        assert run(*query, *OFF, sql=sql).stdout == answer, sql
    for sql, rows in [(POINT, 8), ("SELECT k FROM t WHERE ticket=0", 1),
                      ("SELECT k FROM t WHERE bucket=888", 0)]:
        hit = run(*query, *ON, "--scan-stats", sql=sql)
        assert counter(hit, "base_rows") == rows, (sql, hit.stderr)
    assert counter(run(*query, *OFF, "--scan-stats", sql=POINT), "base_rows") > 1000
    # Typed postings give a composite index's first column postings too.
    assert PLAN in run(*query, *ON, sql="EXPLAIN SELECT b FROM duo WHERE a=1").stdout

    reader = module.connect(snapshot=str(new))
    reader.execute("SELECT set_config('paged_secondary','on',false)")
    sql = "SELECT k FROM t WHERE bucket=? ORDER BY ROW_ID()"
    for key in [41, None, 25, -2147483648, 41, 2147483647, 0, 888]:
        expected = [i for i in range(1, 1501) if i not in (2, 7, 8, 256, 300, 1499) and i % 199 == key]
        expected += {-2147483648: [2000], 2147483647: [2001]}.get(key, [])
        assert reader.execute(sql, (key,)) == [(k,) for k in expected], key
    reader.close()

    # Change one secondary value while preserving its page CRC and the
    # primary key. Both the targeted hit and a full scrub must reject it.
    raw = bytearray(new.read_bytes())
    marker = struct.pack("<iBiBi", -2147483648, 1, 2147483647, 1, 3) + b"low"
    at = raw.index(marker)
    struct.pack_into("<i", raw, at, 777)
    base = at // PAGE * PAGE
    struct.pack_into("<I", raw, base + PAGE - 4, zlib.crc32(raw[base:base + PAGE - 4]))
    damaged = folder / "damaged.dsix"
    damaged.write_bytes(raw)
    run("--load", damaged, "--paged", *ON, "--integrity-check", fails=True)
    run("--load", damaged, "--paged", *ON, sql="SELECT k FROM t WHERE bucket=-2147483648", fails=True)


RANGE = "PAGED B+ TREE SECONDARY KEY RANGE"
LIST = "PAGED B+ TREE SECONDARY KEY MULTI-PROBE"


def ranges(folder):
    """Ranges and IN lists read their keys' postings, a stripe at a time
    in slot order, and answer as the scan does."""
    snap = folder / "ranges.dsix"
    run("--save-indexed", snap, *ON, sql=SETUP)
    query = ("--load", snap, "--paged")
    for sql, plan in [("SELECT k FROM t WHERE bucket BETWEEN 40 AND 42", RANGE),
                      ("SELECT k FROM t WHERE bucket > 190", RANGE), ("SELECT k FROM t WHERE 5 >= bucket", RANGE),
                      ("SELECT k FROM t WHERE bucket IN (3, 41)", LIST),
                      ("SELECT k FROM t WHERE bucket = 3 AND ticket > 0", PLAN)]:
        assert plan in run(*query, *ON, sql="EXPLAIN " + sql).stdout, sql
    for sql in [
        "SELECT k, bucket FROM t WHERE bucket BETWEEN 40 AND 42 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket > 190 ORDER BY ROW_ID()", "SELECT k FROM t WHERE bucket >= 190 ORDER BY k",
        "SELECT k FROM t WHERE bucket < 3 ORDER BY ROW_ID()", "SELECT k FROM t WHERE 3 > bucket ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket <= 0 AND bucket >= -2147483648 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket > 40 AND bucket < 43 AND ticket <> -559 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket BETWEEN 42 AND 40", "SELECT k FROM t WHERE bucket > 2147483647",
        "SELECT k FROM t WHERE bucket < -2147483648", "SELECT k FROM t WHERE bucket >= 2147483647",
        "SELECT k FROM t WHERE bucket <= -2147483648", "SELECT COUNT(*) FROM t WHERE bucket > -1",
        "SELECT k FROM t WHERE bucket BETWEEN 40 AND 42 ORDER BY ROW_ID() LIMIT 4 OFFSET 3",
        "SELECT k FROM t WHERE bucket BETWEEN 40 AND 42 ORDER BY ROW_ID() DESC",
        "SELECT k FROM t WHERE bucket IN (41, 3, 41, 198, 5000, NULL) ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE bucket IN (2147483647, -2147483648) ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE ticket BETWEEN -10 AND 10 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE ticket IN (0, 1, 2) ORDER BY k",
        "SELECT b FROM other WHERE v BETWEEN -5 AND 3 ORDER BY ROW_ID()", "SELECT * FROM empty WHERE v > 0",
        "SELECT k FROM t WHERE bucket BETWEEN 1.5 AND 3 ORDER BY k", "SELECT k FROM t WHERE bucket > NULL",
    ]:
        answer = run("--load", snap, sql=sql).stdout
        assert run(*query, *ON, sql=sql).stdout == answer, sql
        assert run(*query, sql=sql).stdout == answer, sql
    for sql, rows in [("SELECT k FROM t WHERE bucket BETWEEN 40 AND 42", 24),
                      ("SELECT k FROM t WHERE bucket IN (41, 3)", 16),
                      ("SELECT k FROM t WHERE bucket > 2147483646", 1)]:
        hit = run(*query, *ON, "--scan-stats", sql=sql)
        assert counter(hit, "base_rows") == rows, (sql, hit.stderr)
    reader = module.connect(snapshot=str(snap))
    reader.execute("SELECT set_config('paged_secondary','on',false)")
    resident = module.connect(snapshot=str(snap))
    rng = random.Random(4405)
    for _ in range(120):
        lo = rng.choice([None, rng.randint(-10, 210), -2147483648, 2147483647])
        hi = rng.choice([None, rng.randint(-10, 210), 2147483647])
        sql = "SELECT k, bucket FROM t WHERE bucket BETWEEN ? AND ? ORDER BY ROW_ID()"
        assert reader.execute(sql, (lo, hi)) == resident.execute(sql, (lo, hi)), (lo, hi)
        values = tuple(rng.choice([None, rng.randint(-5, 205)]) for _ in range(3))
        sql = "SELECT k FROM t WHERE bucket IN (?, ?, ?) ORDER BY ROW_ID()"
        assert reader.execute(sql, values) == resident.execute(sql, values), values
        sql = "SELECT k FROM t WHERE bucket > ? AND bucket <= ? ORDER BY ROW_ID() LIMIT 7"
        assert reader.execute(sql, (lo, hi)) == resident.execute(sql, (lo, hi)), (lo, hi)
    reader.close()
    resident.close()


def stripes(folder):
    """A table of three stripes (65,536 slots each) whose keys span several
    of the postings' upper words: ranges cross both."""
    snap = folder / "stripes.dsix"
    big = ("--memory-limit", "1G")
    run(*big, "--save-indexed", snap, *ON, sql="""CREATE TABLE item(id INT PRIMARY KEY, vendor INT);
        CREATE INDEX by_vendor ON item(vendor);
        INSERT INTO item SELECT value, value % 100000 - 50000 FROM generate_series(1, 140000);""")
    query = ("--load", snap, "--paged", *big)
    for sql in ["SELECT count(*) FROM item WHERE vendor BETWEEN -40000 AND 40000",
                "SELECT id FROM item WHERE vendor BETWEEN 39990 AND 40005 ORDER BY ROW_ID()",
                "SELECT id FROM item WHERE vendor > 30000 AND vendor < 30010 ORDER BY ROW_ID() LIMIT 5 OFFSET 4",
                "SELECT id FROM item WHERE vendor IN (-50000, 0, 1, 49999, 77, -12345) ORDER BY ROW_ID()",
                "SELECT count(*) FROM item WHERE vendor < -49990", "SELECT count(*) FROM item WHERE vendor >= 49990"]:
        answer = run(*query, sql=sql).stdout
        assert run(*query, *ON, sql=sql).stdout == answer, sql
    hit = run(*query, *ON, "--scan-stats", sql="SELECT id FROM item WHERE vendor IN (-50000, 0, 1, 49999, 77)")
    assert counter(hit, "base_rows") == 5 and counter(hit, "index_reads") < 100, hit.stderr


def live(folder):
    store = folder / "live"
    base = ("--database", store)
    read = (*base, "--paged", *ON)
    run(*base, *ON, "--vacuum-indexed", sql=SETUP)
    assert version(store / "dsadb.idx") == (b"DSLI", 38)
    run(*base, sql="BEGIN; UPDATE t SET bucket=990 WHERE k=41; ROLLBACK")
    assert PLAN in run(*read, sql="EXPLAIN " + POINT).stdout
    run(*base, sql="""BEGIN;
        UPDATE t SET bucket=990 WHERE k=41;
        DELETE FROM t WHERE k=240;
        INSERT INTO t VALUES(5000,41,3000,'new');
        COMMIT;""")
    assert PLAN in run(*read, sql="EXPLAIN " + POINT).stdout
    hit = run(*read, "--scan-stats", sql=POINT)
    # The tail's codes name only the slot whose version holds the value
    # (the inserted row): the updated row's old posting is passed over.
    assert counter(hit, "base_rows") == 6 and counter(hit, "replacements") == 1, hit.stderr
    spans = ("SELECT k, bucket FROM t WHERE bucket BETWEEN 40 AND 42 ORDER BY ROW_ID()",
             "SELECT k FROM t WHERE bucket IN (41, 990, 3) ORDER BY ROW_ID()",
             "SELECT k FROM t WHERE bucket >= 989 ORDER BY ROW_ID()")
    assert RANGE in run(*read, sql="EXPLAIN " + spans[0]).stdout
    for sql in spans:
        assert run(*read, sql=sql).stdout == run(*base, sql=sql).stdout, sql
    for phase in ("replay", "vacuum", "rebuild"):
        if phase == "vacuum":
            run(*base, *ON, "--vacuum-indexed")
            assert PLAN in run(*read, sql="EXPLAIN " + POINT).stdout
        if phase == "rebuild":
            run(*base, "--rebuild-live-index", *OFF)
            assert version(store / "dsadb.idx") == (b"DSLI", 1)
            assert PLAN not in run(*read, sql="EXPLAIN " + POINT).stdout
        run(*read, "--integrity-check")
        for sql in (POINT, "SELECT k FROM t WHERE bucket=990", "SELECT k FROM t WHERE ticket=3000") + spans:
            assert run(*read, sql=sql).stdout == run(*base, sql=sql).stdout, (phase, sql)


def maintenance(folder):
    store = folder / "offline"
    base = ("--database", store)
    index = store / "dsadb.idx"
    read = (*base, "--paged", *ON)
    write = (*base, "--paged-write", *ON)
    compact, rebuild = "--compact-paged", "--rebuild-live-index"
    run(*base, "--vacuum-indexed", *OFF, sql="""
        CREATE TABLE t(k INT PRIMARY KEY,bucket INT,ticket INT UNIQUE);
        CREATE INDEX ix ON t(bucket);
        INSERT INTO t SELECT value,value%199,-value FROM generate_series(1,1500);
        DELETE FROM t WHERE k IN (2,3,200);
        CREATE TABLE u(k INT PRIMARY KEY,v INT);
        CREATE INDEX iu ON u(v);
        INSERT INTO u VALUES(1,1),(2,1),(3,NULL);
    """)
    run(*base, sql="UPDATE t SET bucket=990 WHERE k=41")
    queries = (POINT, "SELECT k FROM t WHERE ticket=-41", "SELECT k FROM t WHERE bucket=990",
               "SELECT k FROM u WHERE v=1 ORDER BY ROW_ID()")
    whole = "SELECT k,bucket,ticket,ROW_ID() FROM t ORDER BY ROW_ID()"

    def verify(ver, rows):
        assert version(index) == (b"DSLI", ver)
        run(*read, "--integrity-check")
        assert run(*read, sql=whole).stdout == rows
        for query in queries:
            assert (PLAN in run(*read, sql="EXPLAIN " + query).stdout) == (ver in (2, 34)), query
            assert run(*read, sql=query).stdout == run(*base, sql=query).stdout

    before = run(*base, sql=whole).stdout
    verify(1, before)
    original = index.read_bytes()
    for operation in (compact, rebuild):
        run(*base, operation, *ON, "--set", "paged_secondary=bad", fails=True)
        run(*base, operation, "--set", "columnar_scans=on", fails=True)
    for operation in (module.compact_paged, module.rebuild_live_index):
        for wrong in ("sometimes", 1):
            try:
                operation(str(store), paged_secondary=wrong)
            except TypeError:
                pass
            else:
                raise AssertionError(("not a setting's value", wrong))
    assert index.read_bytes() == original
    run(*base, compact, *ON)
    verify(34, before)
    run(*write, sql="BEGIN; UPDATE t SET ticket=-42 WHERE k=41", fails=True)
    run(*write, sql="BEGIN; UPDATE t SET bucket=41 WHERE k=41; ROLLBACK")
    verify(34, before)
    run(*write, sql="""BEGIN;
        UPDATE t SET bucket=41,ticket=2041 WHERE k=41;
        DELETE FROM t WHERE k=240;
        INSERT INTO t VALUES(2000,990,-41);
        COMMIT;""")
    after = run(*base, sql=whole).stdout
    assert after != before
    index.unlink()
    module.rebuild_live_index(str(store), paged_secondary=True)
    verify(34, after)
    run(*base, rebuild, *ON, "--set", "paged_secondary=off")
    verify(1, after)
    run(*base, rebuild, "--set", "PAGED_SECONDARY=YES")
    verify(34, after)
    stats = module.compact_paged(str(store), paged_secondary=True)
    assert stats["indexed_before"] and stats["serial_after"] > stats["serial_before"]
    verify(34, after)
    module.compact_paged(str(store), paged_secondary=False)
    verify(1, after)
    module.compact_paged(str(store), paged_secondary=True)
    verify(34, after)
    module.rebuild_live_index(str(store), paged_secondary=False)
    verify(1, after)
    # The setting's names; entries are the versions before lists.
    module.rebuild_live_index(str(store), paged_secondary="entries")
    verify(2, after)
    run(*base, compact, "--set", "paged_secondary=entries")
    verify(2, after)
    module.compact_paged(str(store), paged_secondary="off")
    verify(1, after)
    module.compact_paged(str(store), paged_secondary="on")
    verify(34, after)
    module.rebuild_live_index(str(store), paged_secondary=False)
    run(*base, rebuild)
    verify(34, after)
    print("offline secondary upgrades, repair, replay and downgrade passed")


def expect(db, sql, status):
    try:
        db.execute(sql)
    except module.Error as e:
        assert e.status == status, (sql, e)
        if status == "CONSTRAINT":
            assert e.sqlstate == "23505", (sql, e.sqlstate)
        return
    raise AssertionError(sql)


def grouped_uniques(folder):
    base = ("--database", folder / "keys", *ON)
    run(*base, "--vacuum-indexed", sql="""
        CREATE TABLE t(k INT PRIMARY KEY,b INT,u INT UNIQUE,v INT UNIQUE NULLS NOT DISTINCT,z INT);
        CREATE UNIQUE INDEX uq ON t(z);
        CREATE INDEX ix ON t(b);
        INSERT INTO t SELECT value,value%10,value,-value,value+2 FROM generate_series(1,1000);
        UPDATE t SET v=NULL WHERE k=3;""")
    # New values are checked through the column's postings by default
    # (paged_unique_probes), else by one scan of every row; a NULL among
    # NULLS NOT DISTINCT values has no posting and scans.
    scan = ("--set", "paged_unique_probes=off")
    writer = (*base, "--paged-write", "--scan-stats")
    for sql, rows, probed in [
        ("UPDATE t SET b=99 WHERE k=1", 1, 1),
        ("UPDATE t SET u=u,v=v,z=z WHERE k=1", 1, 1),
        ("UPDATE t SET u=3-u,v=-3-v,z=7-z WHERE k IN (1,2)", 2, 2),
        ("UPDATE t SET v=CASE WHEN k=3 THEN -1 ELSE NULL END WHERE k IN (1,3)", 2, 2),
        ("UPDATE t SET u=2000,v=2000,z=2000 WHERE k=1", 1001, 1),
        ("INSERT INTO t VALUES(2000,1,2000,2000,2000)", 1000, 0),
        ("INSERT INTO t VALUES(2000,1,NULL,2000,NULL)", 1000, 0),
        ("INSERT INTO t VALUES(2000,1,2000,2000,2000),(2001,1,2001,2001,2001)", 1000, 0),
    ]:
        result = run(*writer, *scan, sql=f"BEGIN; {sql}; ROLLBACK")
        assert counter(result, "base_rows") == rows, (sql, result.stderr)
        result = run(*writer, sql=f"BEGIN; {sql}; ROLLBACK")
        assert counter(result, "base_rows") == probed, (sql, result.stderr)
    for sql in ("UPDATE t SET u=1 WHERE k IN (1,2)",
                "UPDATE t SET z=CASE WHEN k=1 THEN 3 ELSE 5 END WHERE k IN (1,2)",
                "UPDATE t SET v=NULL WHERE k IN (1,3)",
                "UPDATE t SET v=NULL WHERE k=1",
                "INSERT INTO t VALUES(2000,1,2000,2000,5)",
                "INSERT INTO t VALUES(2000,1,2000,-999,2000)",
                "INSERT INTO t VALUES(2000,1,1000,2000,2000)",
                "INSERT INTO t VALUES(2000,1,2000,2000,2000),(2001,1,2001,-7,2001)",
                "UPDATE t SET u=2000,v=NULL,z=2000 WHERE k=1"):
        for options in ((), scan):
            result = run(*writer, *options, sql=sql, fails=True)
            assert "23505" in result.stderr, (sql, options, result.stderr)
    # The last constraint must still be checked when memory pressure
    # splits the validation into groups. Derive a limit from this build.
    columns = ",".join(f"a{i} INT UNIQUE" for i in range(10))
    fill = "INSERT INTO s SELECT value" + ",value" * 10
    run(*base, "--vacuum-indexed", sql=f"CREATE TABLE s(k INT PRIMARY KEY,{columns});"
        + fill + " FROM generate_series(1,1000)")
    insert = fill + " FROM generate_series(1001,1250)"
    args = (*writer, *scan, "--memory-stats", "--write-memory", "0")
    # Keep both the calibration and test below the optional 4 MiB pool threshold.
    result = run(*args, "--memory-limit", str(2 << 20), sql=f"BEGIN; {insert}; ROLLBACK")
    assert counter(result, "base_rows") == 1000
    peak = counter(result, "memory_peak")
    for percent in (94, 90, 86, 82, 78):
        limit = peak * percent // 100
        limited = (*args, "--memory-limit", str(limit))
        proc = subprocess.run([EXE, *limited, "-e", f"BEGIN; {insert}; ROLLBACK"],
                              capture_output=True, input="", text=True)
        if proc.returncode:
            assert proc.returncode > 0 and "memory budget" in proc.stderr, proc
            continue
        if counter(proc, "base_rows") < 2000:
            continue
        assert counter(proc, "memory_peak") <= limit
        bad = insert.replace("value FROM", "value-999 FROM")
        assert "23505" in run(*limited, sql=bad, fails=True).stderr
        break
    else:
        raise AssertionError("no grouped validation under memory pressure")
    run(*base, "--paged", "--integrity-check")
    assert run(*base, sql="SELECT COUNT(*) FROM s").stdout.splitlines()[-1] == "1000"


def writer(folder):
    store = folder / "writable"
    base = ("--database", store)
    schema = """
        CREATE TABLE t(k INT PRIMARY KEY,b INT,u INT UNIQUE,v INTEGER UNIQUE NULLS NOT DISTINCT);
        CREATE INDEX ix ON t(b);
        CREATE TABLE q(k INT PRIMARY KEY,b SMALLINT);
        CREATE INDEX qb ON q(b);
        CREATE TABLE h(k INT PRIMARY KEY,n TEXT);
        CREATE INDEX hn ON h(n);
        CREATE TABLE m(a INT,b INT,UNIQUE(a,b));
        INSERT INTO t VALUES(1,1,1,22),(2,2,2,NULL),(3,2,3,33),(4,NULL,NULL,44);
        INSERT INTO q VALUES(1,1),(2,2);
    """
    run(*base, *ON, "--vacuum-indexed", sql=schema)
    select = "SELECT ROW_ID(), k,b,u,v FROM t ORDER BY ROW_ID()"
    one = "SELECT ROW_ID(),k,u FROM t WHERE b=? ORDER BY ROW_ID()"
    with module.connect(live=str(store), paged_write=True, write_memory=40) as db:
        db.execute("SET paged_secondary=off")
        expect(db, "DELETE FROM t", "STATE")
        db.execute("SET paged_secondary=on")
        for sql in ("INSERT INTO t VALUES(1,2,3,4) ON CONFLICT DO NOTHING",
                    "INSERT INTO t VALUES(1,2,3,4) ON CONFLICT(k) DO UPDATE SET b=4"):
            expect(db, sql, "STATE")
        # An empty table's index has postings of no rows: the writer
        # fills it, and its probes and UNIQUE checks read the tail's codes.
        db.execute("INSERT INTO h VALUES(1,'one'),(2,'two'),(3,'two')")
        assert db.execute("SELECT k FROM h WHERE n='two' ORDER BY k") == [(2,), (3,)]
        assert "SECONDARY" in "".join(str(r[0]) for r in db.execute("EXPLAIN SELECT k FROM h WHERE n='two'"))
        db.execute("DELETE FROM h")
        assert db.execute("SELECT count(*) FROM h WHERE n='two'") == [(0,)]
        db.execute("INSERT INTO m VALUES(1,2),(1,3)")
        expect(db, "INSERT INTO m VALUES(1,2)", "CONSTRAINT")
        db.execute("DELETE FROM m")
        with module.connect(live=str(store), reader=True) as pinned:
            pinned.execute("SELECT set_config('paged_secondary','on',false)")
            original = pinned.execute(select)
            assert pinned.execute(one, (2,)) == [(2, 2, 2), (3, 3, 3)]
            db.execute("BEGIN")
            db.execute("UPDATE t SET u=3-u WHERE k<3")
            assert db.execute("SELECT k FROM t WHERE u=2") == [(1,)]
            db.execute("SAVEPOINT a")
            db.execute("UPDATE t SET k=k+10,b=NULL WHERE b=2")
            assert db.execute(one, (2,)) == []
            db.execute("DELETE FROM t WHERE k=1")
            db.execute("INSERT INTO t VALUES (7,2,2,22)")
            assert db.execute(one, (2,)) == [(5, 7, 2)]
            db.execute("ROLLBACK TO a")
            assert db.execute(one, (2,)) == [(2, 2, 1), (3, 3, 3)]
            before = db.execute(select)
            for sql in ("INSERT INTO t VALUES(5,2,1,55)", "INSERT INTO t VALUES(5,2,NULL,NULL)",
                        "INSERT INTO t VALUES(5,2,5,55),(6,2,5,66)",
                        "UPDATE t SET u=99 WHERE k<3", "UPDATE t SET u=3 WHERE k=1",
                        "UPDATE t SET v=NULL WHERE k=1"):
                expect(db, sql, "CONSTRAINT")
                assert db.execute(select) == before
            db.execute("INSERT INTO t VALUES(5,2,NULL,55)")
            assert db.execute("UPDATE t SET b=99 WHERE b=2 RETURNING k") == [(2,), (3,), (5,)]
            db.execute("UPDATE t SET k=9,b=99 WHERE k=1")
            assert db.execute(one, (99,)) == [(1, 9, 2), (2, 2, 1), (3, 3, 3), (5, 5, None)]
            assert db.execute(one + " LIMIT 2 OFFSET 1", (99,)) == [(2, 2, 1), (3, 3, 3)]
            db.execute("INSERT INTO q VALUES(2,7),(3,7) ON CONFLICT(k) DO UPDATE SET b=excluded.b")
            assert db.execute("SELECT k FROM q WHERE b=7 ORDER BY ROW_ID()") == [(2,), (3,)]
            assert db.paged_spill_stats["files"] > 0
            saved = db.execute(select)
            assert pinned.execute(select) == original
            db.execute("COMMIT")
            assert pinned.execute(one, (2,)) == [(2, 2, 2), (3, 3, 3)]
            with module.connect(live=str(store), reader=True) as fresh:
                fresh.execute("SELECT set_config('paged_secondary','on',false)")
                assert fresh.execute(select) == saved
                assert fresh.execute(one, (99,)) == db.execute(one, (99,))
        db.execute("BEGIN")
        db.execute("DELETE FROM t WHERE b=99")
        assert not db.execute(one, (99,))
        db.execute("ROLLBACK")
        assert db.execute(select) == saved
        db.execute("CHECKPOINT")
    run(*base, "--paged", "--integrity-check")
    with module.connect(live=str(store)) as resident:
        assert resident.execute(select) == saved
        expect(resident, "INSERT INTO t VALUES(10,9,2,77)", "CONSTRAINT")
    run(*base, "--rebuild-live-index", *OFF)
    run(*base, "--paged-write", *ON, sql="DELETE FROM t", fails=True)


def randomized(folder):
    # Compare against a separately populated resident table after each edit.
    store = folder / "random"
    sqls = ("CREATE TABLE r(k INT PRIMARY KEY,b INT,u INT UNIQUE)",
            "CREATE INDEX ib ON r(b)",
            "INSERT INTO r SELECT value,value%11,value-100 FROM generate_series(1,500)",
            "DELETE FROM r WHERE k IN (5,9,22,374)")
    run("--database", store, *ON, "--vacuum-indexed", sql=";".join(sqls))
    probe = "SELECT k,b,u,ROW_ID() FROM r WHERE b=? ORDER BY ROW_ID()"
    all_rows = "SELECT k,b,u,ROW_ID() FROM r ORDER BY ROW_ID()"
    rng = random.Random(6703)
    with module.connect() as model, module.connect(live=str(store), paged_write=True, write_memory=64) as db:
        for sql in sqls:
            model.execute(sql)
        db.execute("SET paged_secondary=on")

        def both(sql, args=()):
            expected = model.execute(sql, args)
            got = db.execute(sql, args)
            assert got == expected, (sql, args, got[:4], expected[:4])

        for cycle in range(12):
            both("BEGIN")
            for step in range(10):
                k = rng.randint(1, 500)
                b = rng.choice([None, 0, 3, 10, 11, -7, 2147483647])
                new = 1000 + cycle * 10 + step
                if step == 3:
                    both("SAVEPOINT a")
                if step == 7:
                    both("ROLLBACK TO a")
                if step % 4 == 0:
                    both("INSERT INTO r VALUES(?,?,?) RETURNING ROW_ID()", (new, b, -new))
                elif step % 4 == 1:
                    both("DELETE FROM r WHERE k=? RETURNING k", (k,))
                else:
                    both("UPDATE r SET b=?,u=? WHERE k=? RETURNING k", (b, -new, k))
                both(probe, (b,))
                both(probe + " LIMIT 5 OFFSET 1", (rng.randrange(11),))
                lo = rng.randrange(-8, 12)
                both("SELECT k,b,ROW_ID() FROM r WHERE b BETWEEN ? AND ? ORDER BY ROW_ID()",
                     (lo, lo + rng.randrange(4)))
                both("SELECT k FROM r WHERE b IN (?, ?) ORDER BY ROW_ID()", (rng.randrange(11), b))
                both("SELECT k FROM r WHERE u=?", (-new,))
            both("ROLLBACK" if cycle % 3 == 2 else "COMMIT")
            both(all_rows)
        both("UPDATE r SET b=3 WHERE k<360")
        both(probe, (3,))
        both(all_rows)
    args = ("--database", store, "--paged", *ON)
    run(*args, "--integrity-check")
    # Most rows changed: the tail's codes still name the changed slots
    # with the value, so the probe stays and reads no other rows.
    assert PLAN in run(*args, sql="EXPLAIN SELECT k FROM r WHERE b=3").stdout
    hit = run(*args, "--scan-stats", sql="SELECT k FROM r WHERE b=3")
    assert counter(hit, "base_rows") < 100 and counter(hit, "tail_codes_dropped") == 0, hit.stderr


with tempfile.TemporaryDirectory() as work:
    snapshots(Path(work))
    ranges(Path(work))
    stripes(Path(work))
    live(Path(work))
    maintenance(Path(work))
    writer(Path(work))
    grouped_uniques(Path(work))
    randomized(Path(work))
print("paged secondary equality, ranges and IN lists OK")
