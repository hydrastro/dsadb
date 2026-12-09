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
        for sql in ["UPDATE t SET id=5", "DROP TABLE side", "TRUNCATE t", "CHECKPOINT", "VACUUM",
                    "INSERT INTO t SELECT 0,NULL,1", "BEGIN"]:
            run(*location, "--paged", sql=sql, error="STATE")
    # Widen an old physical block into the key space of distant blocks.
    run(*live, sql="UPDATE t SET id=9000, label='moved' WHERE id=2; DELETE FROM t WHERE id=3")
    for clause in ["id=9000", "id BETWEEN 4089 AND 9001", "ROW_ID() IN (1,2,3,4095)"]:
        sql = f"SELECT id,label FROM t WHERE {clause} ORDER BY ROW_ID() DESC"
        assert run(*live, "--paged", sql=sql).stdout == run(*live, sql=sql).stdout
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
