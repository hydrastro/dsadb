"""Public CLI and independent format/bitwise oracles for the row-ID release."""
from functools import reduce
from pathlib import Path
import operator
import random
import struct
import subprocess
import sys
import tempfile
import zlib

CLI = sys.argv[1]


def run(*args, sql="", error=None):
    proc = subprocess.run([CLI, *map(str, args)], input=sql, text=True, capture_output=True)
    if error:
        assert proc.returncode != 0 and error in proc.stderr, (args, proc)
    else:
        assert proc.returncode == 0, (args, sql, proc.stderr)
    return proc.stdout.splitlines()


def snapshot(path, rows, maximum=None):
    # Independent one-column table encoder. Omitting the flag gives legacy bytes.
    u32 = lambda n: struct.pack("<I", n)
    payload = u32(1) + b"\x01t" + bytes([1 if maximum is None else 129])
    payload += b"\x01k\x01\x03" + u32(len(rows))
    if maximum is not None:
        payload += u32(maximum)
    for identity, key in rows:
        if maximum is not None:
            payload += u32(identity)
        payload += b"\x01" + u32(key)
    page = (b"DSDB" + u32(1) + u32(0) + u32(len(payload)) + payload).ljust(4092, b"\0")
    path.write_bytes(page + u32(zlib.crc32(page)))


def test_persistence(tmp):
    live = ("--database", tmp / "live.db")
    snap = tmp / "backup.snap"
    seed = ("--database", tmp / "seed.db")
    query = "SELECT ROW_ID() AS rid,k FROM t ORDER BY rid;"
    run(*live, sql="CREATE TABLE t(k INTEGER PRIMARY KEY); INSERT INTO t VALUES(20),(40),(60);")
    run(*live, sql="""BEGIN; SAVEPOINT keep; INSERT INTO t VALUES(1);
        ROLLBACK TO keep; INSERT INTO t VALUES(3); COMMIT;
        DELETE FROM t WHERE k=40; UPDATE t SET k=25 WHERE ROW_ID()=1;
        INSERT INTO t VALUES(60),(70) ON CONFLICT(k) DO UPDATE SET k=excluded.k+1;
        INSERT INTO t VALUES(70) ON CONFLICT DO NOTHING;""")
    expected = ["rid\tk", "1\t25", "3\t61", "4\t3", "5\t70"]
    assert run(*live, sql=query) == expected
    run(*live, sql="CHECKPOINT; VACUUM;")
    assert run(*live, "--save", snap, sql=query) == expected
    assert run("--load", snap, sql=query) == expected
    assert run(*seed, "--load", snap, sql=query) == expected
    assert run("--list-snapshot", snap) == ["table\tcolumns\trows", "t\t1\t4"]
    assert run("--scan-snapshot", snap, "t") == ["k", "25", "61", "3", "70"]
    run("--scan-snapshot", snap, "missing", error="NOT_FOUND")
    assert run(*seed, sql="DELETE FROM t WHERE ROW_ID()>=1; VACUUM;") == ["OK 4", "OK 0"]
    run(*seed, "--save", snap)
    assert run("--scan-snapshot", snap, "t") == ["k"]
    for args in [seed, ("--load", snap), ("--database", tmp/"empty-seed", "--load", snap)]:
        assert run(*args, sql="INSERT INTO t VALUES(9); " + query)[-1] == "6\t9"
    for cond, keys in [
        ("ROW_ID()=2", []), ("2.5 = ROW_ID()", []), ("ROW_ID() < 3.1", [25, 61]),
        ("3 < ROW_ID() AND 6 > ROW_ID()", [3, 70]), ("ROW_ID() > 5", []),
        ("ROW_ID() BETWEEN 5 AND 1", []), ("ROW_ID()>=NULL", []),
        ("ROW_ID() >= 0 AND ROW_ID() < 9999999999999999999.1", [25, 61, 3, 70]),
    ]:
        result = run(*live, sql=f"SELECT k FROM t WHERE {cond} ORDER BY ROW_ID()")
        assert result[1:] == list(map(str, keys)), (cond, result)
    assert run(*live, sql="BEGIN; UPDATE t SET k=k+100 WHERE ROW_ID() IN (1,1,2,3,5) AND k>30;"
               "DELETE FROM t WHERE k=ANY(VALUES (25),(25),(170));"
               "SELECT k FROM t ORDER BY ROW_ID(); ROLLBACK;")[1:-1] == [
                   "OK 2", "OK 2", "k", "161", "3"]
    assert run(*live, sql=query) == expected
    assert "SEARCH USING ROW ID" in run(*live, sql="EXPLAIN SELECT k FROM t WHERE 3=ROW_ID()")
    assert "RANGE USING ROW ID" in run(*live, sql="EXPLAIN SELECT k FROM t WHERE ROW_ID() BETWEEN 3 AND 5")
    for order in ["rid", "ROW_ID()", "1"]:
        sql = f"SELECT ROW_ID() AS rid FROM t WHERE ROW_ID()>=2 ORDER BY {order} DESC OFFSET 1 ROW FETCH NEXT 2 ROWS WITH TIES"
        assert run(*live, sql=sql) == ["rid", "4", "3"]
        assert run(*live, sql="EXPLAIN " + sql)[1] == "RANGE USING ROW ID | ROW ID DESC"
    assert run(*live, sql="SELECT k FROM t ORDER BY ROW_ID() DESC LIMIT 2") == ["k", "70", "3"]
    assert run(*live, sql="UPDATE t SET k=0 WHERE ROW_ID()>4; DELETE FROM t WHERE ROW_ID()>4;") == ["OK 1", "OK 1"]
    run(*live, error="CONSTRAINT", sql="INSERT INTO t VALUES(71),(25)")
    assert run(*live, sql="INSERT INTO t VALUES(71);" + query)[-1] == "6\t71"
    run(*live, sql="CREATE TABLE b(k INTEGER); INSERT INTO b VALUES(61),(0);")
    joined = run(*live, sql="""SELECT ROW_ID(x) AS l,ROW_ID(b) AS r FROM t AS x
        FULL JOIN b ON x.k=b.k ORDER BY l NULLS LAST,r;""")
    assert joined[1:] == ["1\tNULL", "3\t1", "4\tNULL", "6\tNULL", "NULL\t2"], joined
    assert run(*live, sql="""SELECT ROW_ID(x) AS a,ROW_ID(y) AS b FROM t x JOIN t y
        ON ROW_ID(x)=ROW_ID(y) GROUP BY ROW_ID(x),ROW_ID(y) ORDER BY a;""")[1:] == [
        "1\t1", "3\t3", "4\t4", "6\t6"]
    run(*live, sql="SELECT ROW_ID() FROM t JOIN b ON t.k=b.k", error="TYPE")
    run(*live, sql="SELECT ROW_ID(t),COUNT(*) FROM t", error="TYPE")
    run(*live, sql="SELECT ROW_ID(absent) FROM t", error="NOT_FOUND")
    run(*live, sql="SELECT ROW_ID()", error="NOT_FOUND")


def test_identity_boundaries(tmp):
    # A row identifier only has meaning within its table and history.
    live = ("--database", tmp/"identity.db")
    query = "SELECT ROW_ID() AS rid,k FROM items ORDER BY rid;"
    run(*live, sql="CREATE TABLE items(k INTEGER PRIMARY KEY); INSERT INTO items VALUES(10),(20),(30);")
    assert run(*live, sql="BEGIN; INSERT INTO items VALUES(90);" + query + "ROLLBACK;")[-2] == "4\t90"
    assert run(*live, sql="INSERT INTO items VALUES(40);" + query)[-1] == "4\t40"
    # Swapping keys changes neither row identity. A committed deletion leaves a hole.
    run(*live, sql="UPDATE items SET k=30-k WHERE k<=20; DELETE FROM items WHERE k=30; VACUUM;")
    rows = ["rid\tk", "1\t20", "2\t10", "4\t40"]
    assert run(*live, sql=query) == rows
    run(*live, sql="ALTER TABLE items ADD COLUMN n INT DEFAULT 0; ALTER TABLE items RENAME TO renamed;")
    assert run(*live, sql=query.replace("items", "renamed")) == rows
    run(*live, sql="ALTER TABLE renamed RENAME TO items; CHECKPOINT;")
    snap = tmp/"identity.snap"
    assert run(*live, "--save", snap, sql=query) == rows
    for branch in (1,2):
        restored = ("--database", tmp/("branch%d.db" % branch), "--load", snap)
        value = 40 + branch
        assert run(*restored, sql="INSERT INTO items(k) VALUES(%d);" % value + query)[-1] == "5\t%d" % value
    assert run(*live, sql="BEGIN; TRUNCATE TABLE items RESTART IDENTITY; ROLLBACK;" + query)[-4:] == rows
    assert run(*live, sql="TRUNCATE TABLE items; INSERT INTO items(k) VALUES(50);" + query)[-1] == "5\t50"
    assert run(*live, sql="TRUNCATE TABLE items RESTART IDENTITY; INSERT INTO items(k) VALUES(60);" +
               query)[-1] == "1\t60"
    assert run(*live, sql="DROP TABLE items; CREATE TABLE items(k INT PRIMARY KEY); INSERT INTO items VALUES(70);" +
               query)[-1] == "1\t70"


def test_format(tmp):
    snap = tmp / "fixture.snap"
    query = "SELECT ROW_ID() AS rid,k FROM t;"
    snapshot(snap, [(None, 42), (None, 33)])
    assert run("--load", snap, sql=query)[1:] == ["1\t42", "2\t33"]
    assert run("--scan-snapshot", snap, "t") == ["k", "42", "33"]
    snapshot(snap, [(4294967294, 42)], 4294967294)
    for args in [("--load", snap), ("--database", tmp/"edge.db", "--load", snap)]:
        assert run(*args, sql="INSERT INTO t VALUES(33);" + query)[-1] == "4294967295\t33"
    edge = ("--database", tmp/"edge.db")
    assert run(*edge, sql="SELECT k FROM t WHERE ROW_ID() = 4294967295") == ["k", "33"]
    for sql in ["INSERT INTO t VALUES(44)", "INSERT INTO t VALUES(44) ON CONFLICT(k) DO UPDATE SET k=43"]:
        run(*edge, sql=sql, error="LIMIT")
    assert run(*edge, sql="VACUUM;" + query)[-2:] == ["4294967294\t42", "4294967295\t33"]
    for ids, maximum in [([0], 1), ([2, 1], 2), ([1, 1], 2), ([1, 3], 2), ([1, 2], 1)]:
        snapshot(snap, list(zip(ids, range(len(ids)))), maximum)
        run("--load", snap, sql=query, error="CORRUPT")
        run("--scan-snapshot", snap, "t", error="CORRUPT")
    snapshot(snap, [(None, 42)])
    with snap.open("ab") as out:
        out.write(snap.read_bytes())
    run("--list-snapshot", snap, error="CORRUPT")


def test_bits():
    rng = random.Random(1600)
    for width, typ in [(32, "INTEGER"), (64, "BIGINT")]:
        lo, hi = -(1 << (width-1)), (1 << (width-1))-1
        values = [lo, hi, -1, 0, 3, 3, 3, 7] + [rng.randint(lo, hi) for _ in range(120)]
        mask = (1 << width)-1
        sql = f"CREATE TABLE bits(i INTEGER,v {typ},w {typ}); INSERT INTO bits VALUES"
        sql += ",".join(f"({i},{v},{values[~i]})" for i, v in enumerate(values)) + ";"
        actual = run(sql=sql + "SELECT BITAND(v,w),BITOR(v,w),BITXOR(v,w),BITNOT(v),BIT_COUNT(v) FROM bits ORDER BY i;")
        expected = ["\t".join(map(str, (v & w, v | w, v ^ w, ~v, (v & mask).bit_count())))
                    for v, w in zip(values, reversed(values))]
        assert actual[3:] == expected
        fold = """SELECT BIT_AND(v),BIT_OR(v),BIT_XOR(v),BIT_XOR(DISTINCT v),
            BIT_XOR(v) FILTER(WHERE i<7),SOME(i<3),ANY(i<0) FROM bits;"""
        expected_fold = [reduce(operator.and_, values), reduce(operator.or_, values),
                         reduce(operator.xor, values), reduce(operator.xor, set(values)),
                         reduce(operator.xor, values[:7]), "TRUE", "FALSE"]
        for memory in ("0", "1"):
            assert run("--sort-memory", memory, sql=sql+fold)[-1] == "\t".join(map(str, expected_fold))
            grouped = run("--sort-memory", memory, sql=sql + """SELECT MOD(i,4) AS g,
                BIT_XOR(DISTINCT v) FROM bits GROUP BY MOD(i,4) ORDER BY g""")
            assert grouped[3:] == [f"{i}\t{reduce(operator.xor, set(values[i::4]))}" for i in range(4)]
    assert run(sql="SELECT BIT_COUNT(-1),BIT_COUNT(CAST(-1 AS BIGINT)),BITOR(NULL,4),BIT_XOR(NULL)")[-1] == "32\t64\tNULL\tNULL"
    for sql in ["SELECT BITOR(1.0,1)", "SELECT BIT_COUNT(FALSE)", "SELECT BIT_XOR('1')"]:
        run(sql=sql, error="TYPE")


with tempfile.TemporaryDirectory() as root:
    test_persistence(Path(root))
    test_identity_boundaries(Path(root))
    test_format(Path(root))
test_bits()
print("Row identity, portable snapshots and 32/64-bit bitwise oracle checks passed")
