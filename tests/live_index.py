"""Reopen a compacted generation plus committed changes through two independent readers."""
import importlib.util
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# A page of the store's files: 4096 bytes, sealed 4128 (make test-encrypted).
SEALED = bool(os.environ.get("DSADB_TEST_KEY"))
PAGE = 4128 if SEALED else 4096


def same_index(data, base):
    """The same index: byte for byte, or sealed (fresh nonces) as long."""
    return len(data) == len(base) if SEALED else data == base

EXE = sys.argv[1]


def run(directory, sql=None, *options, fail=False):
    args = [EXE, "--database", directory, *options]
    if sql is not None:
        args += ["-e", sql]
    p = subprocess.run(args, text=True, input="", capture_output=True)
    assert p.returncode >= 0 and bool(p.returncode) == fail, (args, p.returncode, p.stderr)
    return p


def counter(proc, name):
    return int(re.search(rf"\b{name}=(\d+)", proc.stderr)[1])


def cli(folder):
    d = folder / "live"
    idx = d / "dsadb.idx"

    def read(sql=None, *args, fail=False):
        return run(d, sql, "--paged", "--scan-stats", *args, fail=fail)

    def match(sql):
        indexed = read(sql)
        regular = run(d, sql)
        assert indexed.stdout == regular.stdout, (sql, indexed.stdout[:200], regular.stdout[:200])
        assert "index_base_serial" in indexed.stderr, indexed.stderr
        return indexed

    rebuild = "--rebuild-live-index"
    run(d, None, rebuild, fail=True)
    assert not d.exists()
    run(d, "CREATE TABLE starter(k INT); DROP TABLE starter")
    assert "STATE" in run(d, None, rebuild, fail=True).stderr
    assert not idx.exists()
    run(d, "VACUUM (INDEXED)")
    read(None, "--integrity-check")
    run(d, """BEGIN;
      CREATE TABLE t(k INT PRIMARY KEY, label TEXT, payload INT);
      INSERT INTO t SELECT value-5000,CONCAT('id',CAST(value AS TEXT)),value%97
        FROM generate_series(1,10000);
      DELETE FROM t WHERE k IN (-4999,-4744,-4743,100,5000);
      CREATE TABLE extra(k INT);
      INSERT INTO extra VALUES (7),(8),(9);
      CREATE TABLE big(k BIGINT PRIMARY KEY);
      INSERT INTO big VALUES(4294967297),(2);
      CREATE TABLE empty(k INT PRIMARY KEY);
      CREATE VIEW v AS SELECT k,label FROM t WHERE k>4900;
      COMMIT;""", "--vacuum-indexed")
    assert SEALED or idx.read_bytes()[:4] == b"DSLI"
    assert idx.stat().st_size < (d / "dsadb.pages").stat().st_size
    base = idx.read_bytes()
    hit = match("SELECT k,label,ROW_ID() FROM t WHERE k=47")
    assert counter(hit, "base_rows") == 1 and counter(hit, "key_probes") == 1
    assert counter(hit, "data_reads") < 10 and counter(hit, "tail_segments") == 0
    run(d, "BEGIN; VACUUM (INDEXED)", fail=True)
    run(d, "VACUUM (INDEXED nonsense)", fail=True)
    run(d, "SELECT 1", "--save-indexed", idx, fail=True)
    read("DELETE FROM t", fail=True)
    run(d, """BEGIN;
      UPDATE t SET k=50010,label='moved' WHERE k=7;
      DELETE FROM t WHERE k=8;
      SAVEPOINT before_bad;
      UPDATE t SET k=60001 WHERE k=9;
      ROLLBACK TO before_bad;
      INSERT INTO t VALUES(7,'reused',100),(8,'new',200);
      INSERT INTO empty VALUES(-99);
      UPDATE extra SET k=0 WHERE ROW_ID()=3;
      COMMIT;
      UPDATE t SET k=25-k WHERE k IN (12,13);
      UPDATE t SET k=25-k WHERE k IN (12,13);
      UPDATE t SET k=27-k WHERE k IN (13,14);
      UPDATE t SET label='again' WHERE k=8;
      DELETE FROM t WHERE k=7;
      BEGIN; DELETE FROM t; ROLLBACK;
      INSERT INTO t VALUES(7,'again',1);
      INSERT INTO t SELECT value+60000,'many',value FROM generate_series(1,270);
      DELETE FROM t WHERE k BETWEEN 60254 AND 60258;
      UPDATE t SET k=-7000 WHERE k=60270;
      ALTER TABLE extra RENAME TO side;
      INSERT INTO big VALUES(-2147483649);""")
    assert same_index(idx.read_bytes(), base)
    # Rebuild from the original generation, never from the current SQL
    # table. Sparse slots, later DDL and multiple edits survive untouched.
    def authoritative():
        return {f.name: f.read_bytes() for f in d.iterdir() if f.is_file() and f != idx}
    original = authoritative()
    idx.unlink()
    run(d, None, rebuild)
    assert same_index(idx.read_bytes(), base) and authoritative() == original
    run(d, None, rebuild, "--memory-limit", "32768", fail=True)
    assert same_index(idx.read_bytes(), base) and authoritative() == original
    run(d, "SELECT 1", rebuild, fail=True)
    run(d, None, rebuild, "--vacuum-indexed", fail=True)
    for sql in [
        "SELECT * FROM t WHERE k=50010",
        "SELECT * FROM t WHERE ROW_ID()=5007",
        "SELECT * FROM t WHERE ROW_ID()=5008",
        "SELECT * FROM t WHERE k IN (8,13,14,7,50010,100,60001,60270,NULL) ORDER BY k",
        "SELECT k FROM t WHERE ROW_ID() IN (5007,5008,10001,10002,10003,10273) ORDER BY ROW_ID() DESC",
        "SELECT * FROM t ORDER BY k LIMIT 8",
        "SELECT k,label FROM t WHERE k>5 ORDER BY k LIMIT 8 OFFSET 2",
        "SELECT k FROM t WHERE k>=4900 ORDER BY k LIMIT 200",
        "SELECT * FROM t ORDER BY ROW_ID() DESC LIMIT 50",
        "SELECT k FROM t WHERE ROW_ID() BETWEEN 9990 AND 10013 ORDER BY ROW_ID()",
        "SELECT k FROM t WHERE k BETWEEN 60240 AND 60270 ORDER BY k",
        "SELECT COUNT(*) FROM t WHERE k>5000",
        "SELECT MIN(k), MAX(k) FROM t",
        "SELECT MIN(ROW_ID()), MAX(ROW_ID()) FROM t",
        "SELECT COUNT(*),SUM(k),SUM(payload) FROM t",
        "SELECT side.k, t.label,ROW_ID(t) FROM side LEFT JOIN t ON side.k=t.k ORDER BY side.k",
        "SELECT * FROM v ORDER BY k",
        "SELECT * FROM big ORDER BY k",
        "SELECT * FROM empty WHERE k=-99",
        "SELECT ROW_ID(), * FROM t ORDER BY ROW_ID()",
    ]:
        match(sql)
    for query in [
        "SELECT k FROM t ORDER BY k DESC LIMIT 8",
        "SELECT k,label FROM t WHERE k<12 AND k>-4998 ORDER BY k DESC LIMIT 37 OFFSET 21",
        "SELECT k FROM t WHERE k BETWEEN -260 AND 3 ORDER BY k DESC LIMIT 300",
        "SELECT k FROM t WHERE k<=8 AND payload>48 ORDER BY k DESC LIMIT 10",
        "SELECT k FROM t WHERE k>=65000 ORDER BY k DESC LIMIT 2",
        "SELECT k FROM t WHERE k<=-10000 ORDER BY k DESC LIMIT 2",
        "SELECT k FROM t WHERE k<50010 ORDER BY k DESC LIMIT 8",
    ]:
        match(query)
    assert counter(match("SELECT k FROM t ORDER BY k DESC LIMIT 8"), "base_rows") == 8
    assert counter(match("SELECT MIN(k),MAX(k) FROM t"), "base_rows") == 0
    proof = match("SELECT label FROM t WHERE k=50010")
    assert counter(proof, "base_rows") == 1 and counter(proof, "changed_slots") < 300
    assert counter(proof, "tail_segments") > 5
    read(None, "--integrity-check")
    run(d, "CHECKPOINT")
    match("SELECT * FROM t WHERE k=8")
    run(d, "VACUUM (INDEXED ON)")
    clean = match("SELECT * FROM t WHERE k=50010")
    assert counter(clean, "tail_segments") == 0
    run(d, "TRUNCATE empty RESTART IDENTITY; INSERT INTO empty VALUES(3); DROP TABLE side; CREATE TABLE side(k INT); INSERT INTO side VALUES(4)")
    match("SELECT ROW_ID(),k FROM empty")
    match("SELECT k FROM side")
    read(None, "--integrity-check")
    # Stale and missing generations cannot supply a result.
    current = idx.read_bytes()
    idx.write_bytes(base)
    assert "index_base_serial" not in read("SELECT * FROM t WHERE k=50010").stderr
    idx.unlink()
    assert "moved" in read("SELECT * FROM t WHERE k=50010").stdout
    idx.write_bytes(current[:-PAGE])
    assert "index_base_serial" not in read("SELECT 1").stderr
    damaged = bytearray(current)
    damaged[99] ^= 1
    idx.write_bytes(damaged)
    assert "index_base_serial" not in read("SELECT 1").stderr
    # A bad leaf must be detected even when ordinary open did not touch it.
    damaged = bytearray(current)
    damaged[-100] ^= 1
    idx.write_bytes(damaged)
    scrub = read(None, "--integrity-check", fail=True)
    assert "CORRUPT" in scrub.stderr
    run(d, None, rebuild)
    read(None, "--integrity-check")
    match("SELECT k FROM side")
    # Refuse foreign regular files, symlinks, and multiply linked files
    # before doing any compaction.
    idx.unlink()
    protected = folder / "unrelated"
    protected.write_bytes(current)
    idx.symlink_to(protected)
    run(d, None, rebuild, fail=True)
    run(d, "VACUUM (INDEXED)", fail=True)
    assert idx.is_symlink() and protected.read_bytes() == current
    idx.unlink()
    idx.hardlink_to(protected)
    run(d, None, rebuild, fail=True)
    idx.unlink()
    idx.write_text("unrelated")
    run(d, "VACUUM (INDEXED)", fail=True)
    assert idx.read_text() == "unrelated"
    idx.unlink()
    run(d, "VACUUM (INDEXED)")
    read(None, "--integrity-check")
    run(d, "VACUUM (INDEXED OFF)")
    assert "index_base_serial" not in read("SELECT 1").stderr
    run(d, "UPDATE t SET label='post-compact' WHERE k=50010")
    run(d, None, rebuild)
    assert counter(match("SELECT label FROM t WHERE k=50010"), "tail_updates") == 1

    # A clean reopen needs only a bounded number of frames.
    scale = folder / "scale"
    run(scale, """CREATE TABLE numbers(k INT PRIMARY KEY, payload INT);
        INSERT INTO numbers SELECT value,value%997 FROM generate_series(1,120000)""",
        "--memory-limit", "134217728", "--vacuum-indexed")
    run(scale, "UPDATE numbers SET payload=73 WHERE k=115000")
    (scale / "dsadb.idx").unlink()
    run(scale, None, rebuild, "--memory-limit", "262144")
    p = run(scale, "SELECT payload FROM numbers WHERE k=115000", "--paged", "--scan-stats",
            "--memory-stats", "--memory-limit", "98304")
    assert p.stdout.splitlines()[1:] == ["73"] and counter(p, "base_rows") == 1
    assert counter(p, "data_reads") < 9 and counter(p, "changed_slots") == 1
    assert (scale / "dsadb.pages").stat().st_size > 10 * 98304
    q = run(scale, "SELECT k FROM numbers WHERE k<115002 ORDER BY k DESC LIMIT 5",
            "--paged", "--scan-stats", "--memory-limit", "98304")
    assert q.stdout.splitlines()[1:] == ["115001","115000","114999","114998","114997"]
    assert counter(q, "base_rows") == 5 and counter(q, "data_reads") < 9
    print("live index scale", p.stderr.strip().replace("\n", " "))


def python_api(folder, module):
    spec = importlib.util.spec_from_file_location("dsadb", module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    path = str(folder / "random")
    rng = random.Random(2023)
    writer = dsadb.connect(live=path)
    writer.execute("CREATE TABLE a(k INT PRIMARY KEY, textval TEXT)")
    keys = list(range(-300, 300)) + [-2147483648, 2147483647]
    rng.shuffle(keys)
    writer.executemany("INSERT INTO a VALUES(?,?)", [(k, str(k)) for k in keys])
    writer.execute("DELETE FROM a WHERE k%11=0")
    writer.vacuum_indexed()
    assert writer.live_index_stats is None
    try:
        dsadb.rebuild_live_index(path)
    except dsadb.Error as e:
        assert "BUSY" in e.status
    else:
        raise AssertionError("rebuild should require the directory lock")
    writer.close()
    for round_no in range(8):
        writer = dsadb.connect(live=path)
        writer.execute("BEGIN")
        for j in range(45):
            k = rng.randint(-350, 350)
            target = rng.randint(-350, 350)
            if j % 4 == 0:
                writer.execute("DELETE FROM a WHERE k=?", (k,))
            elif j % 4 == 1:
                if not writer.execute("SELECT k FROM a WHERE k=?", (target,)):
                    writer.execute("UPDATE a SET k=? WHERE k=?", (target, k))
            elif j % 4 == 2:
                if not writer.execute("SELECT k FROM a WHERE k=?", (k,)):
                    writer.execute("INSERT INTO a VALUES(?,?)", (k, "added"))
            else:
                writer.execute("UPDATE a SET textval=? WHERE k=?", ("z" * (8300 if j == 3 else 37), k))
        writer.execute("COMMIT" if round_no != 3 else "ROLLBACK")
        if round_no == 2:
            writer.execute("CHECKPOINT")
        if round_no == 4:
            writer.vacuum_indexed()
        expected = writer.execute("SELECT ROW_ID(),k,textval FROM a ORDER BY ROW_ID()")
        writer.close()
        if round_no in (1, 3, 5, 7):
            dsadb.rebuild_live_index(path, memory_limit=1024**2)
        reader = dsadb.connect(live=path, reader=True)
        assert reader.live_index_stats is not None
        assert reader.execute("SELECT ROW_ID(),k,textval FROM a ORDER BY ROW_ID()") == expected
        by_key = {k: (i, label) for i, k, label in expected}
        for k in range(-350, 351):
            hit = reader.execute("SELECT ROW_ID(),textval FROM a WHERE k=?", (k,))
            assert hit == ([by_key[k]] if k in by_key else []), (round_no, k)
        for start in [-2147483648, -200, 0, 40, 280, 2147483647]:
            got = reader.execute("SELECT k FROM a WHERE k>=? ORDER BY k LIMIT 25", (start,))
            assert got == [(k,) for k in sorted(by_key) if k >= start][:25]
            got = reader.execute("SELECT k FROM a WHERE k<=? ORDER BY k DESC LIMIT 31", (start,))
            assert got == [(k,) for k in sorted(by_key, reverse=True) if k <= start][:31]
        assert reader.execute("SELECT MIN(k), MAX(k) FROM a") == [(min(by_key), max(by_key))]
        assert reader.execute("SELECT MIN(ROW_ID()), MAX(ROW_ID()) FROM a") == [(expected[0][0], expected[-1][0])]
        reader.integrity_check()
        reader.close()
    print("random replay passed 5608 probes across 8 generations of changes")
    bulk(folder, dsadb)


def bulk(folder, dsadb):
    path = str(folder / "bulk")
    snap = str(folder / "bulk.dsix")
    sql = "SELECT v FROM t WHERE k=?"
    by_id = "SELECT v FROM t WHERE ROW_ID()=?"
    writer = dsadb.connect(live=path)
    writer.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
    writer.execute("INSERT INTO t VALUES(9,NULL),(-1,4),(3,7),(4,8),(2147483647,0),(-2147483648,10)")
    writer.execute("DELETE FROM t WHERE k=3")
    writer.vacuum_indexed()
    writer.execute("UPDATE t SET k=11,v=-4 WHERE k=-1")
    writer.execute("DELETE FROM t WHERE k=4")
    writer.execute("INSERT INTO t VALUES(-1,5)")
    writer.save_indexed(snap)
    writer.close()
    keys = [9,20,11,11,-1,4,0,2147483647,-2147483648]
    expected = [(True,None),(False,None),(True,-4),(True,-4),(True,5),
                (False,None),(False,None),(True,0),(True,10)]
    for options in [dict(live=path), dict(live=path, reader=True), dict(snapshot=snap)]:
        db = dsadb.connect(**options)
        assert not db.lookup_integers(sql, [])
        assert db.lookup_integers(sql, iter(keys)) == expected
        assert db.lookup_integers(sql, keys * 100) == expected * 100
        assert db.lookup_integers(by_id, [1,2,3,4,7,0,-1]) == [
            (True,None),(True,-4),(False,None),(False,None),(True,5),(False,None),(False,None)]
        assert db.lookup_integers("SELECT v FROM t WHERE ?=k LIMIT 0", [9,11]) == [(False,None)] * 2
        assert db.execute(sql, (11,)) == [(-4,)]
        assert db.lookup_integers(sql, [11]) == [(True,-4)]
        for query, values in [(sql, [11,2**32]), ("SELECT v FROM t WHERE k=? AND v IS NULL", keys),
                              ("SELECT k+2 FROM t WHERE k=?", keys), ("DELETE FROM t WHERE k=?", keys)]:
            try:
                db.lookup_integers(query, values)
            except dsadb.Error:
                pass
            else:
                raise AssertionError((query, values))
        assert db.lookup_integers(sql, keys) == expected
        db.close()
    print("bulk probes passed for resident, indexed snapshot and live readers")


with tempfile.TemporaryDirectory() as work:
    cli(Path(work))
    if len(sys.argv) > 2:
        python_api(Path(work), sys.argv[2])
print("live indexed recovery passed")
