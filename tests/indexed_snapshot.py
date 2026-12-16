"""DSIX interoperability, exact lookup, bounded open, recovery and corrupt pages."""
import importlib.util
import re
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

exe = sys.argv[1]
PAGE = 4096


def run(*args, sql=None, fails=False):
    if sql is not None:
        args = (*args, "-e", sql)
    p = subprocess.run([exe, *args], input="", text=True, capture_output=True)
    assert bool(p.returncode) == fails and p.returncode >= 0, (args, p.returncode, p.stderr)
    return p


def counter(proc, name):
    return int(re.search(rf"\b{name}=(\d+)", proc.stderr)[1])


def cli(folder):
    src = folder / "test.dsix"
    ordinary = folder / "test.snap"
    query = ("--paged", "--load", src)
    run("--save-indexed", src, sql="SELECT 1")
    run(*query, "--integrity-check")
    run("--save-indexed", src, sql="""
        CREATE TABLE t(k INT PRIMARY KEY, label TEXT);
        INSERT INTO t SELECT value-5000,CONCAT('value-',CAST(value AS TEXT))
            FROM generate_series(1,10000);
        DELETE FROM t WHERE k IN (-4999,-4744,-4743,100,5000);
    """)
    raw = src.read_bytes()
    data, tree, root = struct.unpack_from("<III", raw, 12)
    assert raw[:4] == b"DSIX" and (1 + data + tree) * PAGE == len(raw)
    assert data > 20 and 2 <= tree <= 8 and root > 0
    run(*query, "--integrity-check")
    run("--load", src, "--save", ordinary, sql="SELECT 1")
    assert ordinary.read_bytes() == raw[PAGE:(1 + data) * PAGE]
    assert run("--list-snapshot", src).stdout == run("--list-snapshot", ordinary).stdout
    assert run("--scan-snapshot", src, "t").stdout == run("--scan-snapshot", ordinary, "t").stdout
    point = "SELECT k,label,ROW_ID() FROM t WHERE k=47"
    p = run(*query, "--scan-stats", "--memory-limit", "98304", sql=point)
    assert p.stdout.splitlines()[1:] == ["47\tvalue-5047\t5047"]
    assert counter(p, "key_probes") == 1 and counter(p, "base_rows") == 1
    assert counter(p, "data_reads") <= 4 and counter(p, "index_reads") <= 10
    p = run(*query, "--scan-stats", sql="SELECT * FROM t WHERE ROW_ID()=257")
    assert counter(p, "id_probes") == 1 and counter(p, "base_rows") == 0
    assert "B+ TREE USING PRIMARY KEY" in run(*query, sql="EXPLAIN " + point).stdout
    run(*query, sql="DELETE FROM t", fails=True)
    for sql, maximum in [
        ("SELECT k FROM t WHERE k IN (2,4999,2,100,NULL) ORDER BY k", 2),
        ("SELECT k FROM t WHERE ROW_ID() IN (5000,9999,7,256) ORDER BY ROW_ID() DESC", 3),
        ("SELECT k FROM t WHERE k IN (SELECT value FROM generate_series(1,5)) ORDER BY k", 5),
        ("SELECT k FROM t WHERE k=1 OR k=3 OR k=5 ORDER BY k", 3),
        ("SELECT k FROM t WHERE k>98 ORDER BY k LIMIT 5 OFFSET 300", 305),
        ("SELECT k FROM t WHERE k>98 AND k<103 ORDER BY k LIMIT 5", 3),
        ("SELECT k FROM t WHERE ROW_ID() BETWEEN 3000 AND 3002", 256),
        ("SELECT MIN(ROW_ID()),MAX(ROW_ID()),MIN(k),MAX(k) FROM t", 0),
    ]:
        p = run(*query, "--scan-stats", sql=sql)
        assert p.stdout == run("--load", ordinary, sql=sql).stdout, sql
        assert counter(p, "base_rows") <= maximum, (sql, p.stderr)
    for sql in [
        "SELECT COUNT(*),SUM(k),MIN(k),MAX(k) FROM t",
        "SELECT MIN(ROW_ID()),MAX(ROW_ID()) FROM t",
        "SELECT COUNT(*) FROM t WHERE k BETWEEN -4900 AND 100",
        "SELECT k FROM t WHERE ROW_ID() BETWEEN 236 AND 267 ORDER BY ROW_ID() DESC",
        "SELECT k FROM t WHERE k IN (1, 2999, 100, -4743, NULL) ORDER BY k",
        "SELECT k FROM t WHERE ROW_ID() IN (5000,9999,7,256) ORDER BY k",
        "SELECT k FROM t WHERE k IN (SELECT value FROM generate_series(1,5)) ORDER BY k",
        "SELECT k FROM t WHERE k=47 AND ROW_ID()=5",
        "SELECT k FROM t WHERE k=0.25",
        "SELECT k FROM t ORDER BY ROW_ID() DESC LIMIT 10 OFFSET 256",
        "SELECT k FROM t LIMIT 10 OFFSET 3700",
        "SELECT k FROM t WHERE k >= 4994 ORDER BY k DESC",
    ]:
        assert run(*query, sql=sql).stdout == run("--load", ordinary, sql=sql).stdout, sql

    # A bad unrelated row page is first noticed on demand or during a scrub.
    damaged = folder / "damaged.dsix"
    rebuilt = folder / "rebuilt.dsix"

    def flip(page):
        broken = bytearray(raw)
        broken[page * PAGE + 100] ^= 1
        damaged.write_bytes(broken)

    flip(5)
    read = ("--paged", "--load", damaged)
    run(*read, sql=point)
    run(*read, "--integrity-check", fails=True)
    run("--load", damaged, sql=point, fails=True)
    for page in [1 + data, 1 + data + root, data + tree]:
        flip(page)
        run(*read, "--integrity-check", fails=True)
        run("--load", damaged, "--save-indexed", rebuilt, sql=point)
        run("--paged", "--load", rebuilt, "--integrity-check")
    # A perfectly checksummed data page can still disagree with the tree.
    altered = bytearray(raw)
    at = altered.index(struct.pack("<I", 47) + bytes([1]) + struct.pack("<I", 10) + b"value-5047")
    struct.pack_into("<I", altered, at, 99999)
    base = at // PAGE * PAGE
    struct.pack_into("<I", altered, base + PAGE - 4, zlib.crc32(altered[base:base + PAGE - 4]))
    damaged.write_bytes(altered)
    run("--load", damaged, sql="SELECT k FROM t WHERE k=99999")
    run(*read, sql=point, fails=True)
    run(*read, "--integrity-check", fails=True)
    flip(0)
    run(*read, sql=point, fails=True)
    damaged.write_bytes(raw[:-PAGE])
    run(*read, sql=point, fails=True)


def python_api(folder, module):
    spec = importlib.util.spec_from_file_location("dsadb", module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    path = folder / "many.dsix"
    db = dsadb.connect()
    assert not any(db.indexed_stats.values())
    db.execute("CREATE TABLE a(k INTEGER PRIMARY KEY, label TEXT)")
    keys = [-2147483648, 2147483647] + [(i * 43) % 1031 - 515 for i in range(1031)]
    db.executemany("INSERT INTO a VALUES(?,?)", [
        (k, "l" * (8300 if i == 500 else 1 + i % 23)) for i, k in enumerate(keys)])
    db.execute("DELETE FROM a WHERE k IN (0, 211, -124)")
    db.execute("CREATE TABLE b(k BIGINT PRIMARY KEY)")
    db.execute("INSERT INTO b VALUES (4294967297),(2)")
    db.execute("CREATE TABLE c(x SMALLINT)")
    db.execute("INSERT INTO c VALUES (3),(4)")
    db.execute("CREATE TABLE empty(k INT PRIMARY KEY)")
    db.execute("CREATE VIEW av AS SELECT k FROM a WHERE k > 42")
    db.save_indexed(path)
    reader = dsadb.connect(snapshot=str(path))
    for sql in [
        "SELECT ROW_ID(),k,label FROM a ORDER BY k",
        "SELECT k FROM av ORDER BY k",
        "SELECT k,label FROM a ORDER BY k LIMIT 9",
        "SELECT k,label FROM a WHERE k > 21 ORDER BY k LIMIT 8 OFFSET 450",
        "SELECT k FROM a WHERE k BETWEEN -260 AND 1 ORDER BY k LIMIT 32",
        "SELECT k FROM a WHERE k>2147483647 ORDER BY k LIMIT 4",
        "SELECT k FROM a WHERE k< -2147483648 ORDER BY k LIMIT 2",
        "SELECT k FROM a WHERE k >= 0.1 ORDER BY k LIMIT 5",
        "SELECT k FROM a WHERE k IS NOT NULL AND k%7=2 ORDER BY k LIMIT 6",
        "SELECT k FROM a ORDER BY k DESC LIMIT 10",
        "SELECT k FROM a WHERE k=0 ORDER BY k LIMIT 10",
        "SELECT k FROM a WHERE ROW_ID()=NULL",
        "SELECT k FROM a WHERE ROW_ID() BETWEEN SYMMETRIC 512 AND 200 ORDER BY ROW_ID()",
        "SELECT a.k,b.k FROM a LEFT JOIN b ON a.k=b.k WHERE a.k<5 ORDER BY a.k",
        "SELECT b.k,a.k FROM b LEFT JOIN a ON a.k=b.k ORDER BY b.k",
        "SELECT c.x,a.label FROM c LEFT JOIN a ON c.x=a.k AND a.k=4 ORDER BY c.x",
        "SELECT * FROM b WHERE k=4294967297",
        "SELECT * FROM c WHERE ROW_ID()=2",
        "SELECT COUNT(*) FROM empty",
        "SELECT MIN(k),MAX(k) FROM a",
        "SELECT c.x,a.label FROM c LEFT JOIN a ON c.x=a.k ORDER BY c.x",
        "SELECT k FROM a WHERE k=CAST(4294967297 AS BIGINT)",
    ]:
        assert reader.execute(sql) == db.execute(sql), sql
    for values in [(1, 2, 1, 0), (None, -15, 211, 13), (3, 5, 6, 9), (3, None, 1, 4)]:
        for column in ("k", "ROW_ID()"):
            sql = f"SELECT k, label FROM a WHERE {column} IN (?,?,?,?) AND k<>5 ORDER BY ROW_ID() DESC"
            assert reader.execute(sql, values) == db.execute(sql, values), values
    before = reader.indexed_stats
    assert reader.execute("SELECT a.k FROM c JOIN a ON c.x=a.k ORDER BY a.k") == [(3,), (4,)]
    assert reader.indexed_stats["key_probes"] == before["key_probes"] + 2
    for lower in (-2147483648, -502, -301, -5, -1, 0, 1, 5, 210, 211, 511, 516, 2147483647):
        sql = "SELECT k, label FROM a WHERE k >= ? ORDER BY k LIMIT ? OFFSET ?"
        args = (lower, 9, 1)
        assert reader.execute(sql, args) == db.execute(sql, args), lower
    for i, k in enumerate(keys, 1):
        for name, value in [("k", k), ("ROW_ID()", i)]:
            sql = f"SELECT ROW_ID(),k,label FROM a WHERE {name}=?"
            assert reader.execute(sql, (value,)) == db.execute(sql, (value,)), (i, k, name)
    assert reader.indexed_stats["key_probes"] >= len(keys)
    assert reader.indexed_stats["id_probes"] >= len(keys)
    reader.integrity_check()
    # Existing file handles continue to see the old immutable generation.
    db.execute("INSERT INTO c VALUES(5)")
    db.save_indexed(path)
    assert reader.execute("SELECT COUNT(*) FROM c") == [(2,)]
    newer = dsadb.connect(snapshot=str(path))
    assert newer.execute("SELECT COUNT(*) FROM c") == [(3,)]
    for conn in [reader, newer, db]:
        conn.close()


with tempfile.TemporaryDirectory() as work:
    cli(Path(work))
    if len(sys.argv) > 2:
        python_api(Path(work), sys.argv[2])
print("indexed snapshots passed")
