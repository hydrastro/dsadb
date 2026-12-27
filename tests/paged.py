#!/usr/bin/env python3
"""Compare page-backed SQL to generated results and resident execution."""
import re
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path

exe = sys.argv[1]


def run(*args, sql=None, error=None):
    if sql is not None:
        args += ("-e", sql)
    p = subprocess.run([exe, *args], input="", text=True, capture_output=True)
    if error is not None:
        assert p.returncode and error in p.stderr, (args, p.stderr)
    else:
        assert p.returncode == 0, (args, p.stderr)
    return p


def counter(proc, name):
    return int(re.search(rf"\b{name}=(\d+)", proc.stderr)[1])


def main(folder):
    # Replay the original CREATE and INSERT together, including later edits.
    copies = ("--database", folder / "copies.db")
    run(*copies, sql="""BEGIN;
        CREATE TABLE amounts(id, price) AS VALUES (1,1.2),(2,2.345);
        ALTER TABLE amounts RENAME COLUMN price TO cost;
        UPDATE amounts SET cost=cost+1 WHERE id=2;
        CREATE TABLE template AS TABLE amounts WITH NO DATA;
        COMMIT;""")
    run(*copies, sql="CREATE TABLE failed AS SELECT 1/(id-2) AS x FROM amounts", error="RANGE")
    for mode in [(), ("--paged",)]:
        # VALUES' column is an unconstrained NUMERIC: each value keeps its scale.
        assert run(*copies, *mode, sql="TABLE amounts ORDER BY id").stdout.splitlines() == [
            "id\tcost", "1\t1.2", "2\t3.345"]
        assert run(*copies, *mode, sql="TABLE template").stdout == "id\tcost\n"
        run(*copies, *mode, sql="TABLE failed", error="NOT_FOUND")
    run(*copies, sql="CHECKPOINT")
    assert "3.345" in run(*copies, "--paged", sql="TABLE amounts").stdout

    live = ("--database", folder / "live.db")
    snap = ("--load", folder / "rows.snap")
    budget = ("--memory-limit", "131072", "--sort-memory", "2048")
    n = 4095
    prefix = "A" * 383
    cols = "id INTEGER PRIMARY KEY, label TEXT, bucket INTEGER"
    run(*live, sql=f"""CREATE TABLE t({cols});
        INSERT INTO t SELECT value,CONCAT('{prefix}', CAST(value AS TEXT)),value%13
        FROM generate_series(1,{n});
        UPDATE t SET label='first update' WHERE id=256;
        UPDATE t SET label='edited twice' WHERE id=256;
        UPDATE t SET label=NULL WHERE id=514;
        DELETE FROM t WHERE id=257;
        CREATE TABLE extra(k INT); INSERT INTO extra VALUES(0);
        TRUNCATE extra RESTART IDENTITY; INSERT INTO extra VALUES(7);
        ALTER TABLE extra RENAME TO side; ALTER TABLE side RENAME COLUMN k TO v;
        CREATE TABLE dead(n INT); DROP TABLE dead; CHECKPOINT;""")
    run(*live, "--save", snap[1])
    assert snap[1].stat().st_size > 10 * 131072
    # More transient text than one batch can hold at 128 KiB. Check
    # every byte across short reads and a nonzero offset in both stores.
    wide = ("--database", folder / "wide")
    saved = ("--load", folder / "wide.snap")
    run(*wide, "--save", saved[1], sql="""
        CREATE TABLE wide (id INT PRIMARY KEY, label TEXT);
        INSERT INTO wide SELECT value, repeat('x', 3500) || CAST(value AS TEXT)
        FROM generate_series(1, 150);
        CHECKPOINT;""")
    for store in (wide, saved):
        data = run(*store, "--paged", *budget, "--memory-stats",
                   sql="SELECT id, label FROM wide LIMIT 117 OFFSET 13")
        assert data.stdout.splitlines() == ["id\tlabel"] + [f"{i}\t{'x' * 3500}{i}" for i in range(14, 131)]
        assert 0 < counter(data, "memory_peak") <= 131072
    sqlite = sqlite3.connect(":memory:")
    sqlite.execute(f"CREATE TABLE t({cols})")
    sqlite.executemany("INSERT INTO t VALUES(?,?,?)",
                       ((i, None if i == 514 else 'edited twice' if i == 256 else prefix + str(i), i % 13)
                        for i in range(1, n + 1) if i != 257))
    query = "SELECT id, label FROM t WHERE bucket=8 AND id>17 ORDER BY ROW_ID()"
    expected = ["id\tlabel"] + [f"{i}\t{s}" for i, s in sqlite.execute(query.replace("ROW_ID()", "rowid"))]
    for location in (live, snap):
        run(*location, *budget, sql="SELECT COUNT(*) FROM t", error="LIMIT")
        proc = run(*location, "--paged", *budget, "--memory-stats", "--scan-stats", sql=query)
        assert proc.stdout.splitlines() == expected
        peak = counter(proc, "memory_peak")
        assert 0 < peak <= 131072 and counter(proc, "base_rows") >= len(expected) - 1
        print(f"{location[0]} paged SQL verified {len(expected)-1} filtered rows, "
              f"engine peak {peak} bytes, budget 131072 bytes")
        proc = run(*location, "--paged", "--scan-stats", sql=
                   "SELECT EXISTS(SELECT 1/0 FROM t)")
        assert proc.stdout.splitlines()[-1] == "TRUE" and counter(proc, "base_rows") == 1
        proc = run(*location, "--paged", "--scan-stats", sql=
                   "SELECT value FROM generate_series(1,1000) WHERE value IN (SELECT id FROM t LIMIT 3)")
        assert proc.stdout.splitlines()[1:] == ["1", "2", "3"]
        assert counter(proc, "base_rows") == 3
        # LIMIT should open just the first arm and decode only the requested rows.
        proc = run(*location, "--paged", *budget, "--scan-stats", sql=
                   "SELECT id FROM t UNION ALL SELECT 1/0 LIMIT 3")
        assert proc.stdout.splitlines()[1:] == ["1", "2", "3"]
        assert counter(proc, "base_rows") == 3
        proc = run(*location, "--paged", *budget, sql=
                   "SELECT id FROM t UNION SELECT id FROM t ORDER BY 1 DESC LIMIT 3")
        assert proc.stdout.splitlines()[1:] == ["4095", "4094", "4093"]
        # Both references share one execution. Include nested reads in page counters.
        proc = run(*location, "--paged", "--scan-stats", sql=
                   "WITH q AS (SELECT id FROM t LIMIT 5) "
                   "SELECT SUM(a.id) FROM q a JOIN (TABLE q) b USING(id)")
        assert proc.stdout.splitlines()[-1] == "15"
        assert counter(proc, "base_rows") == 5
        proc = run(*location, "--paged", "--scan-stats", sql="SELECT COUNT(*) FROM t")
        assert proc.stdout.splitlines()[-1] == str(n - 1) and counter(proc, "base_rows") == 0
        proc = run(*location, "--paged", "--scan-stats", sql=
                   "SELECT COUNT(DISTINCT id), COUNT(ROW_ID()), MIN(ROW_ID()), MAX(ROW_ID()) FROM t")
        assert proc.stdout.splitlines()[-1].split() == [str(n-1), str(n-1), "1", str(n)]
        assert counter(proc, "base_rows") == 0
        assert run(*location, "--paged", sql="TABLE side").stdout == "v\n7\n"
        for bound, ids in [
            ("=256", [256]), ("=257", []), ("=514", [514]), ("=256.5", []),
            (">4095", []), ("<1", []), ("=NULL", []), (">=NULL", []),
            ("IN (258,256,256,257,NULL,256.5)", [256, 258]),
            ("= ANY (VALUES (256),(257),(258)) AND bucket=11", [258]),
            ("BETWEEN SYMMETRIC 258.2 AND 254.8", [255, 256, 258]),
            ("BETWEEN 254.8 AND 258.2", [255, 256, 258]), ("BETWEEN 900 AND 5", []),
        ]:
            proc = run(*location, "--paged", "--scan-stats", sql=
                       f"SELECT id FROM t WHERE ROW_ID() {bound} ORDER BY ROW_ID()")
            assert proc.stdout.splitlines()[1:] == list(map(str, ids)), (bound, proc.stdout)
            assert counter(proc, "base_rows") <= 512
        plan = run(*location, "--paged", sql="EXPLAIN SELECT id FROM t WHERE ROW_ID()=1300").stdout
        assert "PAGE RANGE USING ROW ID" in plan
        for predicate, expected_ids, max_blocks in [
            ("id=1300", [1300], 1),
            ("id=8192", [], 0),
            ("15.5 < id AND id < 18", [16, 17], 2),
            ("id BETWEEN SYMMETRIC 258 AND 254", [254, 255, 256, 258], 5),
            ("id IN (3584,3584,128,NULL,9999)", [128, 3584], 2),
            ("id IN (SELECT k FROM (VALUES(3584),(3584),(128),(NULL),(9999)) x(k))", [128, 3584], 2),
            ("ROW_ID() IN (SELECT value FROM generate_series(256,257))", [256], 2),
            ("id = (SELECT 3584)", [3584], 1),
            ("id IN (SELECT 1 WHERE FALSE)", [], 0),
        ]:
            proc = run(*location, "--paged", "--scan-stats", sql=
                       f"SELECT id FROM t WHERE {predicate} ORDER BY ROW_ID()")
            assert proc.stdout.splitlines()[1:] == list(map(str, expected_ids))
            assert counter(proc, "page_ranges") <= max_blocks
        proc = run(*location, "--paged", "--scan-stats", sql=
                   "SELECT id FROM t ORDER BY ROW_ID() DESC LIMIT 3 OFFSET 3000")
        assert proc.stdout.splitlines()[1:] == ["1095", "1094", "1093"]
        assert counter(proc, "base_rows") <= 259
        for sql in [
            "SELECT bucket,MIN(label),MAX(label),COUNT(DISTINCT label) FROM t GROUP BY bucket ORDER BY bucket",
            "SELECT MIN(label),MAX(label),COUNT(DISTINCT label),SUM(id),AVG(bucket) FROM t",
            "SELECT label FROM t WHERE id<500 ORDER BY bucket, id DESC LIMIT 17 OFFSET 2",
            "SELECT DISTINCT bucket FROM t ORDER BY bucket DESC",
            "SELECT ROW_ID(),label FROM t WHERE ROW_ID() BETWEEN 250 AND 260 ORDER BY ROW_ID() DESC",
            "SELECT * FROM t WHERE id % 227=0",
            "SELECT label FROM t WHERE id<260 ORDER BY bucket FETCH FIRST 5 ROWS WITH TIES",
        ]:
            for target in ("0", "2048"):
                args = (*location, "--sort-memory", target)
                assert run(*args, "--paged", sql=sql).stdout == run(*args, sql=sql).stdout, (sql, target)
        assert run(*location, "--paged", "--integrity-check").stdout == "integrity_check: ok\n"
        assert run(*location, "--integrity-check").stdout == "integrity_check: ok\n"
        for sql in [
            "SELECT t.id,side.v FROM t CROSS JOIN side LIMIT 7 OFFSET 3000",
            "SELECT t.id,t.label FROM t JOIN side ON t.bucket=side.v ORDER BY t.id LIMIT 9",
            "SELECT a.id,b.label,ROW_ID(b) FROM t a LEFT JOIN t b ON a.id=b.id WHERE a.id BETWEEN 251 AND 263",
            "SELECT v,b.label FROM side LEFT JOIN t b ON v=b.id",
            "SELECT COUNT(*),MIN(t.label),MAX(t.label) FROM side JOIN t ON side.v=t.bucket",
            "SELECT v,COUNT(*),MAX(label) FROM side JOIN t ON v=bucket GROUP BY v",
            "SELECT ROW_ID(a),ROW_ID(b) FROM side a FULL JOIN side b ON a.v>b.v",
            "SELECT * FROM side a FULL JOIN side b USING(v) LEFT JOIN t ON t.id=v",
            "SELECT t.id FROM t RIGHT JOIN side ON t.bucket=side.v WHERE t.id IS NULL",
            "SELECT DISTINCT b.label FROM t a JOIN t b USING(id) WHERE a.id<15 ORDER BY b.label",
            "SELECT side.v,t.id FROM side JOIN t ON side.v=t.bucket JOIN side r ON r.v=t.bucket ORDER BY t.id LIMIT 5",
        ]:
            for target in ("0", "2048"):
                args = (*location, "--sort-memory", target)
                assert run(*args, "--paged", sql=sql).stdout == run(*args, sql=sql).stdout, (sql, target)
        # One small build table fits in the limited budget while t streams.
        sql = "SELECT COUNT(*) FROM t JOIN side ON t.bucket=side.v"
        assert run(*location, "--paged", *budget, sql=sql).stdout == run(*location, sql=sql).stdout
        # Keys 7 and 8 reuse a block, 3007 selects another, 9007 misses all blocks.
        sql = ("SELECT g.value,t.id FROM generate_series(7,8) g JOIN t ON g.value=t.id")
        proc = run(*location, "--paged", "--scan-stats", *budget, sql=sql)
        assert proc.stdout.splitlines()[1:] == ["7\t7", "8\t8"]
        assert counter(proc, "page_ranges") == 1
        sql = "SELECT t.id FROM generate_series(7,9007,3000) g LEFT JOIN t ON g.value=t.id"
        proc = run(*location, "--paged", "--scan-stats", *budget, sql=sql)
        assert proc.stdout.splitlines()[1:] == ["7", "3007", "NULL", "NULL"]
        assert counter(proc, "page_ranges") == 2
        assert "PAGE PRIMARY KEY JOIN PROBE" in run(*location, "--paged", sql="EXPLAIN " + sql).stdout
        # Returning strings after a right-block eviction exercises batch ownership.
        for select in ("g.value,t.label", "MIN(t.label),MAX(t.label)", "DISTINCT t.label"):
            sql = f"SELECT {select} FROM generate_series(7,9007,3000) g LEFT JOIN t ON g.value=t.id"
            for target in ("0", "2048"):
                opts = (*location, "--sort-memory", target)
                assert run(*opts, "--paged", sql=sql).stdout == run(*opts, sql=sql).stdout
        # These projected inputs exceed the budget if built as full right tables.
        for join_sql in [
            "SELECT g.value,t.id,t.label FROM generate_series(5,9) g JOIN t ON g.value=t.bucket",
            "SELECT g.value,ROW_ID(t),t.id FROM generate_series(300,301) g FULL JOIN t ON g.value=t.bucket",
            "SELECT t.id FROM side RIGHT JOIN t ON side.v=t.bucket",
            "SELECT COUNT(*) FROM side CROSS JOIN t",
            "SELECT MIN(t.label),MAX(t.label) FROM side LEFT JOIN t ON side.v=t.bucket",
            "SELECT t.id,b.v FROM side a RIGHT JOIN t ON a.v=t.bucket LEFT JOIN side b ON b.v=t.bucket",
        ]:
            proc = run(*location, "--paged", *budget, "--join-stats", sql=join_sql)
            assert run(*location, sql=join_sql).stdout == proc.stdout, join_sql
            assert counter(proc, "stream_scans") > 0, proc.stderr
        for predicate, expected_count, max_candidates in [
            ("t.bucket=7 AND side.v<8", 315, 315),
            ("t.id IN (2,2,257,4095,NULL)", 2, 2),
            ("ROW_ID(t) IN (2,2,257,4095)", 2, 2),
        ]:
            sql = "SELECT COUNT(*) FROM t CROSS JOIN side WHERE " + predicate
            proc = run(*location, "--paged", *budget, "--join-stats", sql=sql)
            assert int(proc.stdout.splitlines()[-1]) == expected_count, (predicate, proc.stdout)
            assert counter(proc, "candidates") <= max_candidates, proc.stderr
        sql = ("SELECT l.id,r.v FROM t l CROSS JOIN side r ORDER BY ROW_ID(l) DESC "
               "FETCH FIRST 2 ROWS WITH TIES")
        proc = run(*location, "--paged", *budget, "--scan-stats", sql=sql)
        assert proc.stdout.splitlines()[1:] == [f"{n}\t7", f"{n-1}\t7"]
        assert counter(proc, "base_rows") < 20
        sql = ("SELECT a.v,b.id FROM side a CROSS JOIN t b ORDER BY ROW_ID(a) "
               "FETCH FIRST ROW WITH TIES")
        proc = run(*location, "--paged", *budget, sql=sql)
        assert len(proc.stdout.splitlines()) == n
        sql = ("SELECT ROW_ID() AS rid, MAX(id) FROM t GROUP BY ROW_ID() "
               "ORDER BY rid DESC FETCH FIRST 5 ROWS WITH TIES")
        proc = run(*location, "--paged", *budget, "--scan-stats", sql=sql)
        assert [line.split("\t") for line in proc.stdout.splitlines()[1:]] == [[str(k)] * 2 for k in range(n, n-5, -1)]
        assert counter(proc, "base_rows") == 5
        sql = ("SELECT side.v,MIN(t.label),COUNT(DISTINCT t.bucket) FROM side CROSS JOIN t "
               "GROUP BY ROW_ID(side),side.v HAVING COUNT(*)>1")
        proc = run(*location, "--paged", *budget, sql=sql)
        assert proc.stdout == run(*location, sql=sql).stdout
        sql = ("SELECT id,label,COUNT(*) FROM t GROUP BY id "
               "HAVING id IN (256,257,514) AND COUNT(*)=1 ORDER BY id")
        proc = run(*location, "--paged", *budget, "--scan-stats", sql=sql)
        assert proc.stdout == run(*location, sql=sql).stdout
        assert proc.stdout.splitlines()[1:] == ["256\tedited twice\t1", "514\tNULL\t1"]
        assert counter(proc, "base_rows") <= 768
        sql = ("SELECT a.id,a.label,COUNT(b.id) FROM t a LEFT JOIN t b ON a.id=b.id "
               "GROUP BY a.id HAVING ROW_ID(a)=256")
        # A BIGINT count's batch column (its digits) takes 5 KB more than an
        # INTEGER's did: at 128 KB the join would stream b for want of room.
        wider = ("--memory-limit", "163840", "--sort-memory", "2048")
        proc = run(*location, "--paged", *wider, "--scan-stats", sql=sql)
        assert proc.stdout.splitlines()[1:] == ["256\tedited twice\t1"]
        assert counter(proc, "base_rows") <= 512, proc.stderr
        for mode in ("RIGHT", "FULL"):
            sql = (f"SELECT g.value,t.id,ROW_ID(t) FROM generate_series(255,259) g {mode} "
                   "JOIN t ON g.value=t.id AND t.id<>258")
            proc = run(*location, "--paged", *budget, "--join-stats", sql=sql)
            assert run(*location, sql=sql).stdout == proc.stdout and counter(proc, "stream_scans") > 0
        for where, maximum in [
            ("id BETWEEN 1 AND 10000", 0), ("ROW_ID() >= 1", 0),
            ("id>=255 AND ROW_ID()<=2050", 512), ("900>=id AND 99<id", 512),
            ("id BETWEEN SYMMETRIC 3000 AND 512", 512), ("id>NULL", 0),
            ("id BETWEEN 3 AND 1", 0),
        ]:
            sql = "SELECT COUNT(*),COUNT(id),COUNT(ROW_ID()) FROM t WHERE " + where
            proc = run(*location, "--paged", *budget, "--scan-stats", sql=sql)
            assert run(*location, sql=sql).stdout == proc.stdout and counter(proc, "base_rows") <= maximum
        for sql in [
            "SELECT COUNT(*) FROM t WHERE id>=1 AND bucket=7",
            "SELECT COUNT(label),COUNT(*) FROM t WHERE id>=1",
            "SELECT COUNT(DISTINCT bucket) FROM t WHERE id>=1",
        ]:
            assert run(*location, "--paged", sql=sql).stdout == run(*location, sql=sql).stdout
        assert run(*location, "--paged", *budget, "--integrity-check").stdout == "integrity_check: ok\n"
        sql = "SELECT COUNT(*),MIN(id),MAX(id),MIN(id) FROM t"
        proc = run(*location, "--paged", *budget, "--scan-stats", sql=sql)
        assert proc.stdout == run(*location, sql=sql).stdout and counter(proc, "base_rows") <= 512
        prof = run(*location, "--paged", *budget, sql="EXPLAIN ANALYZE SELECT COUNT(*) FROM t WHERE id>=1")
        header, data = prof.stdout.splitlines()
        metrics = dict(zip(header.split("\t"), data.split("\t")))
        assert metrics["actual_rows"] == "1" and int(metrics["range_count_rows"]) == n-1
        assert metrics["decoded_rows"] == "0" and int(metrics["fetch_us"]) >= 0
        prof = run(*location, "--paged", sql="EXPLAIN ANALYZE SELECT id FROM t "
                   "WHERE id IN (SELECT value FROM generate_series(128,3584,3456)) ORDER BY ROW_ID() DESC")
        header, data = prof.stdout.splitlines()
        metrics = dict(zip(header.split("\t"), data.split("\t")))
        assert metrics["actual_rows"] == "2" and metrics["subquery_access"] == "page ranges"
        assert metrics["subquery_candidates"] == "2" and int(metrics["decoded_rows"]) <= 512
        assert abs(int(metrics["total_us"]) - int(metrics["setup_us"]) - int(metrics["fetch_us"])) <= 1
        for sql in ["UPDATE t SET id=5", "DROP TABLE side", "TRUNCATE t", "CHECKPOINT", "VACUUM",
                    "INSERT INTO t SELECT 0,NULL,1", "BEGIN", "SELECT * FROM OLD TABLE (DELETE FROM t) AS d"]:
            run(*location, "--paged", sql=sql, error="STATE")
    # Widen an old physical block into the key space of distant blocks.
    run(*live, sql="UPDATE t SET id=9000, label='moved' WHERE id=2; DELETE FROM t WHERE id=3")
    for clause in ["id=9000", "id BETWEEN 4089 AND 9001", "ROW_ID() IN (1,2,3,4095)"]:
        sql = f"SELECT id,label FROM t WHERE {clause} ORDER BY ROW_ID() DESC"
        assert run(*live, "--paged", sql=sql).stdout == run(*live, sql=sql).stdout
    # Widened ranges and deleted stored extrema must use current live values.
    run(*live, sql="DELETE FROM t WHERE id=1 OR id=9000")
    for sql in ["SELECT MIN(id),MAX(id) FROM t",
                "SELECT COUNT(*) FROM t WHERE id>=100 AND id<2000",
                "SELECT g.value,t.id FROM generate_series(254,259) g FULL JOIN t ON g.value=t.id"]:
        assert run(*live, "--paged", *budget, sql=sql).stdout == run(*live, sql=sql).stdout
    # Compact sparse physical slots, then handle append, rollback, restore and ID reuse.
    for changes in ["VACUUM; INSERT INTO t VALUES(5000,'tail',0)",
                    "BEGIN; DELETE FROM t; ROLLBACK; UPDATE t SET id=5001 WHERE id=5000",
                    "TRUNCATE t CONTINUE IDENTITY; INSERT INTO t VALUES(1,'first',1)",
                    "TRUNCATE t RESTART IDENTITY; INSERT INTO t VALUES(1,'restart',1)",
                    "ALTER TABLE t RENAME TO tmp; DROP TABLE tmp; CREATE TABLE t(id INT); INSERT INTO t VALUES(9)"]:
        run(*live, sql=changes)
        sql = "SELECT ROW_ID(), id FROM t ORDER BY ROW_ID()"
        assert run(*live, "--paged", sql=sql).stdout == run(*live, sql=sql).stdout
    run("--database", folder/"absent", "--paged", error="NOT_FOUND")
    assert not (folder/"absent").exists()
    data = bytearray(snap[1].read_bytes())
    data[-8] ^= 0x10
    snap[1].write_bytes(data)
    run(*snap, "--paged", error="CORRUPT")
    sqlite.close()


with tempfile.TemporaryDirectory() as work:
    main(Path(work))
print("Paged SQL, sparse ROW_ID access, read-only guards and live edit histories passed")
