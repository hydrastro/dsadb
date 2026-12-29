"""Transactional paged writes against the independent resident executor."""
from pathlib import Path
import importlib.util
import random
import re
import subprocess
import sys
import tempfile

exe = sys.argv[1]
spec = importlib.util.spec_from_file_location("dsadb", sys.argv[2])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def cli(path, sql, *options, fail=False):
    p = subprocess.run([exe, "--database", path, *options, "-e", sql],
                       text=True, capture_output=True, input="", timeout=90)
    assert p.returncode >= 0 and bool(p.returncode) == fail, (p.returncode, sql[:100], p.stderr)
    return p.stdout, {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", p.stderr)}


def expect_error(db, sql, args=()):
    try:
        db.execute(sql, args)
    except dsadb.Error as e:
        return e.status
    raise AssertionError(sql)


def seed(path):
    db = dsadb.connect(live=path)
    db.execute("CREATE TABLE a(k INT PRIMARY KEY, label TEXT, v INT DEFAULT 3 CHECK(v >= 0))")
    db.execute("CREATE TABLE b(k INT PRIMARY KEY, v INT)")
    db.execute("CREATE TABLE notes(txt TEXT)")
    db.execute("INSERT INTO notes VALUES('first'),('second')")
    keys = list(range(-300, 300)) + [-2147483648, 2147483647]
    random.Random(2023).shuffle(keys)
    db.execute("BEGIN")
    db.executemany("INSERT INTO a VALUES(?,?,?)", [(k, str(k), k % 11) for k in keys])
    db.execute("DELETE FROM a WHERE k%13=0")
    db.execute("COMMIT")
    db.vacuum_indexed()
    db.close()


def run(root):
    path = str(root / "live")
    seed(path)
    idx = Path(path) / "dsadb.idx"
    before = idx.read_bytes()
    db = dsadb.connect(live=path, paged_write=True)
    assert db.paged_write_stats["pending_bytes"] == 0
    assert db.execute("UPDATE a SET v=42 WHERE k=7 RETURNING k,label,v") == [(7,"7",42)]
    assert db.execute("DELETE FROM a WHERE k=13 RETURNING k") == []
    db.execute("BEGIN")
    db.execute("UPDATE a SET k=15-k WHERE k IN (7,8)")
    db.execute("INSERT INTO b VALUES(1,2),(2,3)")
    db.execute("SAVEPOINT outer_point")
    db.execute("UPDATE b SET v=v+1")
    db.execute("UPDATE b SET v=v+1")
    db.execute("DELETE FROM a WHERE k IN (1,3,7)")
    db.execute("INSERT INTO a(k,label) VALUES (7,'new')")
    db.execute("SAVEPOINT inner_point")
    db.execute("UPDATE a SET label=? WHERE k=7", ("x" * 9300,))
    assert db.execute("SELECT label FROM a WHERE k=7") == [("x"*9300,)]
    db.execute("ROLLBACK TO inner_point")
    db.execute("RELEASE inner_point")
    assert db.execute("SELECT label FROM a WHERE k=7") == [("new",)]
    db.execute("ROLLBACK TO outer_point")
    assert db.execute("SELECT v FROM b ORDER BY k") == [(2,),(3,)]
    assert db.execute("SELECT label,v FROM a WHERE k=8") == [("7",42)]
    assert db.paged_write_stats["pending_records"] == 2
    for sql in ["INSERT INTO a VALUES(8,'duplicate',1)", "UPDATE a SET k=9 WHERE k=7",
                "UPDATE a SET k=4 WHERE k IN (7,8)", "UPDATE a SET v=-1 WHERE k=7",
                "INSERT INTO a VALUES(0,'first',1),(8,'duplicate',2)", "CHECKPOINT"]:
        expect_error(db, sql)
        assert db.paged_write_stats["pending_records"] == 2
    assert not db.execute("SELECT * FROM a WHERE k=0")
    db.execute("UPDATE a SET label=? WHERE k=7", ("💡" * 3200,))
    db.execute("INSERT INTO notes VALUES('three'),('four')")
    db.execute("DELETE FROM notes WHERE ROW_ID()=2")
    db.execute("UPDATE notes SET txt='changed' WHERE ROW_ID()=4")
    db.integrity_check()
    db.execute("COMMIT")
    assert db.live_index_stats["tail_segments"] == 2
    assert db.paged_write_stats == dict(commits=2, records=7, inserts=4, updates=5,
                                        deletes=1, pending_records=0, pending_bytes=0), db.paged_write_stats
    db.execute("BEGIN READ ONLY")
    expect_error(db, "DELETE FROM notes")
    db.execute("ROLLBACK")
    for sql in ["TRUNCATE a", "ALTER TABLE a ADD COLUMN x INT",
                "DROP TABLE a", "CREATE TABLE c(x INT)", "DELETE FROM b WHERE k=1 RETURNING 1/0"]:
        expect_error(db, sql)
    # VACUUM compacts online (tests/online_compaction.py), but not inside
    # a transaction.
    db.execute("BEGIN")
    for sql in ["VACUUM", "VACUUM (INDEXED)"]:
        expect_error(db, sql)
    db.execute("ROLLBACK")
    db.execute("CHECKPOINT")
    db.execute("BEGIN")
    db.execute("DELETE FROM b")
    db.close()  # Uncommitted changes disappear.
    assert idx.read_bytes() == before
    for mode in [{}, dict(reader=True), dict(paged_write=True)]:
        db = dsadb.connect(live=path, **mode)
        assert db.execute("SELECT * FROM b ORDER BY k") == [(1,2),(2,3)]
        assert db.execute("SELECT label FROM a WHERE k=7") == [("💡" * 3200,)]
        assert db.execute("SELECT ROW_ID(),txt FROM notes ORDER BY ROW_ID()") == [(1,"first"),(3,"three"),(4,"changed")]
        db.integrity_check()
        db.close()
    print("transaction, sparse slots, constraints, key swaps and large rows passed", flush=True)


def upserts(root):
    path = str(root/"upserts")
    select = "SELECT ROW_ID(), k, n, v FROM t ORDER BY k"
    merge = ("INSERT INTO t VALUES (?,?,?) ON CONFLICT(k) DO UPDATE "
             "SET n=n+excluded.n, v=excluded.v WHERE excluded.n>0 RETURNING ROW_ID(),k,n,v")
    with dsadb.connect(live=path) as initial:
        initial.execute("CREATE TABLE t(k INT PRIMARY KEY,n INT CHECK(n>=0),v TEXT)")
        initial.execute("INSERT INTO t VALUES(1,10,'old'),(2,20,NULL)")
        initial.vacuum_indexed()
    original = [(1,1,10,"old"), (2,2,20,None)]
    with dsadb.connect(live=path, paged_write=True, write_memory=40) as db:
        with dsadb.connect(live=path, reader=True) as old:
            start = db.live_view_stats["serial"]
            assert db.execute(merge, (1,0,"ignored")) == [] and db.changes == 0
            assert db.live_view_stats["serial"] == start
            assert db.execute(merge, (1,3,None)) == [(1,1,13,None)]
            text = "é漢"*4200
            assert db.execute(merge, (3,1,text)) == [(3,3,1,text)]
            assert db.execute(merge, (3,2,"new")) == [(3,3,3,"new")]
            batch = ("INSERT INTO t VALUES(1,1,'+'), (4,4,'a'),(4,5,'b'),(2,0,'skip'),(1,3,'!') "
                     "ON CONFLICT(k) DO UPDATE SET n=n+excluded.n,v=COALESCE(v,'')||excluded.v "
                     "WHERE excluded.n>0 RETURNING ROW_ID(),k,n,v")
            assert db.execute(batch) == [(1,1,14,"+"),(4,4,4,"a"),(4,4,9,"ab"),(1,1,17,"+!")]
            assert db.changes == 4 and db.live_view_stats["serial"] == start+4
            assert db.paged_write_stats["pending_records"] == 0
            assert old.execute(select) == original
            assert db.paged_spill_stats["files"] > 0
            before = db.execute(select)
            with dsadb.connect(live=path, reader=True) as r:
                assert r.execute(select) == before
            # One conflict per input row, changing the owner of the old key.
            sql = ("INSERT INTO t VALUES(1,1,'a'),(1,2,'b') ON CONFLICT(k) DO UPDATE "
                   "SET k=11 RETURNING ROW_ID(),k,n")
            db.execute("BEGIN")
            db.execute("SAVEPOINT s")
            assert db.execute(sql) == [(1,11,17),(5,1,2)]
            assert db.execute("SELECT n FROM t WHERE k=11") == [(17,)]
            db.execute("ROLLBACK TO s")
            assert db.execute(select) == before
            assert db.execute(merge, (1,1,"prior")) == [(1,1,18,"prior")]
            prior = db.execute(select)
            pending = db.paged_write_stats.copy()
            failures = [
                "INSERT INTO t VALUES(1,1,'a'),(2,30,NULL) ON CONFLICT(k) DO UPDATE SET n=n-excluded.n",
                "INSERT INTO t VALUES(5,1,'a'),(6,1,'b'),(1,1,NULL) ON CONFLICT(k) DO UPDATE SET k=2",
                "INSERT INTO t VALUES(5,1,'a'),(2,1,NULL) ON CONFLICT(k) DO UPDATE SET n=0 RETURNING 4/n",
                "INSERT INTO t VALUES(1,1,'a'),(1,1,'b'),(2,1,NULL) ON CONFLICT(k) DO UPDATE SET n=1/(k-2)",
            ]
            for bad in failures:
                expect_error(db, bad)
                assert db.execute(select) == prior and db.paged_write_stats == pending
                db.integrity_check()
            db.execute("ROLLBACK")
            for bad in failures:
                expect_error(db, bad)
                assert not db.in_transaction and db.execute(select) == before
                assert db.live_view_stats["serial"] == start+4
            db.execute("SET paged_wal_pages=3")
            assert expect_error(db, batch) == "BUSY"
            assert db.execute(select) == before
            assert old.execute(select) == original
        assert expect_error(db, batch) == "LIMIT"
        assert db.execute(select) == before
        db.execute("RESET paged_wal_pages")
        db.execute("BEGIN")
        db.execute(sql)
        db.execute(batch)
        db.execute("COMMIT")
        expected = db.execute(select)
        assert [x[:3] for x in expected] == [(5,1,6),(2,2,20),(3,3,3),(4,4,18),(1,11,17)]
        db.integrity_check()
    for mode in (dict(reader=True),dict(paged_write=True),{}):
        with dsadb.connect(live=path, **mode) as db:
            assert db.execute(select) == expected
            db.integrity_check()
    print("mixed paged UPSERT, statement rollback, WAL pressure and recovery passed")


def random_histories(root):
    dbs = [str(root / name) for name in ("normal", "paged")]
    for path in dbs:
        seed(path)
    rng = random.Random(419)
    comparisons = 0
    for epoch in range(10):
        pair = [dsadb.connect(live=path, paged_write=bool(i)) for i, path in enumerate(dbs)]
        def compare(sql, args=()):
            nonlocal comparisons
            answers = []
            for db in pair:
                try:
                    answers.append(("ok", db.execute(sql, args), db.changes))
                except dsadb.Error as exc:
                    answers.append(("error", exc.status))
            assert answers[0] == answers[1], (epoch, sql, str(args)[:100], str(answers)[:400])
            comparisons += 1
        compare("BEGIN")
        for j in range(90):
            if j in (20, 50):
                compare("SAVEPOINT here")
            if j in (35, 75):
                compare("ROLLBACK TO here")
                compare("RELEASE here")
            k, t = rng.randint(-360, 360), rng.randint(-360, 360)
            sql, params = rng.choice([
                ("UPDATE a SET k=? WHERE k=? RETURNING k", (t,k)),
                ("UPDATE a SET v=v+? WHERE k=? RETURNING k,v", (t%32-5,k)),
                ("INSERT INTO a VALUES(?,?,?)", (k,"new",j)),
                ("DELETE FROM a WHERE k=? RETURNING k", (k,)),
                ("UPDATE a SET v=v+1 WHERE k BETWEEN ? AND ?", (k,k+6)),
                ("UPDATE a SET label=? WHERE ROW_ID()=?", ("z" * (8300 if j%7 == 0 else j),j+20)),
                ("INSERT INTO b VALUES(?,NULL) ON CONFLICT DO NOTHING", (k,)),
                ("INSERT INTO b VALUES(?,?),(?,?),(?,1) ON CONFLICT(k) DO UPDATE "
                 "SET v=COALESCE(v,0)+excluded.v RETURNING ROW_ID(),k,v", (k,j,t,j)),
                ("INSERT INTO a VALUES(?,?,?) ON CONFLICT(k) DO UPDATE "
                 "SET v=v+excluded.v,label=excluded.label WHERE excluded.v>3 RETURNING k,label,v", (k,"x",j%13)),
                ("UPDATE a SET v=777 WHERE k IN (?,?,?)", (k,t,k)),
                ("DELETE FROM a WHERE k IN (?,?)", (t,k)),
            ])
            compare(sql, params)
            compare("SELECT ROW_ID(),k,label,v FROM a WHERE k=?", (k,))
            if j%10 == 0:
                compare("SELECT k,v FROM a WHERE k>=? ORDER BY k DESC LIMIT 25", (k,))
                compare("SELECT COUNT(*),MIN(k),MAX(k),SUM(v) FROM a")
        compare("ROLLBACK" if epoch in (2,7) else "COMMIT")
        compare("SELECT ROW_ID(),k,label,v FROM a ORDER BY ROW_ID()")
        compare("SELECT ROW_ID(),k,v FROM b ORDER BY k")
        if epoch % 3 == 0:
            compare("CHECKPOINT")
        for db in pair:
            db.integrity_check()
            db.close()
        if epoch == 4:
            db = dsadb.connect(live=dbs[0])
            db.vacuum_indexed()
            db.close()
            stats = dsadb.compact_paged(dbs[1])
            assert stats["changed_slots"] and stats["segments"]
        if epoch == 8:
            dsadb.rebuild_live_index(dbs[1])
    print("resident and paged SQL agreed on", comparisons, "statements", flush=True)


def merged_histories(root):
    """Runs of one-row statements on one table share undo records; the
    savepoints between them, rollbacks to them and whole rollbacks undo
    exactly what the resident writer does."""
    dbs = [str(root / name) for name in ("merged_normal", "merged_paged")]
    for path in dbs:
        seed(path)
    rng = random.Random(907)
    comparisons = 0
    for epoch in range(8):
        pair = [dsadb.connect(live=path, paged_write=bool(i)) for i, path in enumerate(dbs)]

        def compare(sql, args=()):
            nonlocal comparisons
            answers = []
            for db in pair:
                try:
                    answers.append(("ok", db.execute(sql, args), db.changes))
                except dsadb.Error as exc:
                    answers.append(("error", exc.status))
            assert answers[0] == answers[1], (epoch, sql, str(args)[:100], str(answers)[:400])
            comparisons += 1
        compare("BEGIN")
        points = []
        for j in range(400):
            roll = rng.random()
            if roll < 0.03:
                name = "p%d" % j
                compare("SAVEPOINT " + name)
                points.append(name)
            elif roll < 0.05 and points:
                name = rng.choice(points)
                compare("ROLLBACK TO " + name)
                points = points[:points.index(name) + 1]
            elif roll < 0.06 and points:
                name = points.pop(rng.randrange(len(points)))
                compare("RELEASE " + name)
                points = [p for p in points if int(p[1:]) < int(name[1:])]
            k = rng.randint(-300, 300)
            sql, params = rng.choice([
                ("UPDATE a SET v=v+1 WHERE k=?", (k,)),
                ("UPDATE a SET v=v+1 WHERE k=?", (k,)),
                ("UPDATE a SET label=? WHERE k=?", ("l%d" % j, k)),
                ("UPDATE a SET k=? WHERE k=?", (k + 1000, k)),
                ("DELETE FROM a WHERE k=?", (k,)),
                ("UPDATE b SET v=? WHERE k=?", (j, k)),
                ("INSERT INTO b VALUES(?,?) ON CONFLICT DO NOTHING", (k, j)),
                # Two rows changed, then the third fails its CHECK: the
                # statement's own records go, the earlier ones stay.
                ("INSERT INTO a VALUES(?,'u',0),(?,'u',0),(?,'u',1000) ON CONFLICT(k) DO UPDATE "
                 "SET v=v-excluded.v", (k, k + 1, k + 2)),
            ])
            compare(sql, params)
            if j % 50 == 0:
                compare("SELECT COUNT(*),MIN(k),MAX(k),SUM(v) FROM a")
        compare("ROLLBACK" if epoch in (1, 5) else "COMMIT")
        compare("SELECT ROW_ID(),k,label,v FROM a ORDER BY ROW_ID()")
        compare("SELECT ROW_ID(),k,v FROM b ORDER BY k")
        for db in pair:
            db.integrity_check()
            db.close()
    print("merged undo records agreed on", comparisons, "statements", flush=True)


def merged_overlaps(root):
    """A slot that two merged records both changed keeps the earlier
    before-image: rolled back, to a savepoint or whole, it reads as it
    did before both, and committed, with every change."""
    path = str(root / "overlaps")
    seed(path)
    keys = (1, 2, 3, 4, 1, 5, 2, 6, 1, 7, 3, 3, 8, 1)
    for end in ("ROLLBACK", "ROLLBACK TO", "COMMIT"):
        with dsadb.connect(live=path, paged_write=True) as db:
            before = dict(db.execute("SELECT k, v FROM a"))
            db.execute("BEGIN")
            if end == "ROLLBACK TO":
                db.execute("UPDATE a SET v = v + 100 WHERE k = 9")
                db.execute("SAVEPOINT s")
            for k in keys:
                db.execute("UPDATE a SET v = v + 1 WHERE k = ?", (k,))
            want = dict(before)
            for k in keys:
                want[k] += 1
            if end == "ROLLBACK TO":
                want[9] += 100
            assert dict(db.execute("SELECT k, v FROM a")) == want, ("inside", end)
            db.execute(end + (" s" if end == "ROLLBACK TO" else ""))
            if end == "ROLLBACK":
                want = before
            elif end == "ROLLBACK TO":
                want = dict(before)
                want[9] += 100
                db.execute("COMMIT")
            got = dict(db.execute("SELECT k, v FROM a"))
            assert got == want, (end, {k: (got.get(k), want.get(k)) for k in want if got.get(k) != want.get(k)})
            db.integrity_check()
        with dsadb.connect(live=path) as db:
            assert dict(db.execute("SELECT k, v FROM a")) == want, ("reopened", end)
    print("merged records that changed one slot twice passed", flush=True)


def large(root):
    path = root / "large"
    cli(path, "CREATE TABLE t(k INT PRIMARY KEY,v INT);"
        "INSERT INTO t SELECT value,value%997 FROM generate_series(1,120000)",
        "--memory-limit", "134217728", "--vacuum-indexed")
    sql = """BEGIN; UPDATE t SET v=88 WHERE k=119999 RETURNING k;
             DELETE FROM t WHERE k=110000; INSERT INTO t VALUES(130000,73); COMMIT;
             SELECT k,v FROM t WHERE k IN (119999,110000,130000) ORDER BY k"""
    out, stats = cli(path, sql, "--paged-write", "--memory-limit", "131072", "--scan-stats", "--memory-stats")
    assert out.splitlines()[-2:] == ["119999\t88","130000\t73"], out
    assert stats["paged_commits"] == 1 and stats["write_records"] == 3 and stats["tail_segments"] == 1
    assert stats["memory_peak"] < 131072 and stats["data_reads"] < 20, stats
    print("120000-row paged writer", stats, flush=True)
    for mode in [(), ("--paged",), ("--paged-write",)]:
        out, _ = cli(path, "SELECT COUNT(*),MAX(k) FROM t", *mode)
        assert out.splitlines()[-1] == "120000\t130000"
    cli(path, "UPDATE t SET v=1", "--paged-write", "--memory-limit", "131072", fail=True)
    assert cli(path,"SELECT v FROM t WHERE k=119999","--paged")[0].splitlines()[-1] == "88"


def guards(root):
    path = root / "guard"
    cli(path, "CREATE TABLE t(k INT PRIMARY KEY,v INT UNIQUE)")
    cli(path, "SELECT 1", "--paged-write", fail=True)
    # Without postings (paged_secondary off), the UNIQUE key is a
    # resident writer's.
    cli(path, "SET paged_secondary = off; VACUUM (INDEXED)")
    cli(path, "INSERT INTO t VALUES(1,2)", "--paged-write", fail=True)
    cli(path, "SELECT 1", "--paged", "--paged-write", fail=True)
    cli(path, "CREATE TABLE child(v INT REFERENCES t(k)); VACUUM (INDEXED)")
    cli(path, "SELECT 1", "--paged-write", fail=True)
    # An index built without BIGINT keys (paged_bigint_keys off): such a
    # key is a resident writer's, and the paged writer says so; reads and
    # other tables work. With the default, 64-bit keys, it writes them.
    for keys in ("off", "on"):
        wide = root / ("wide_" + keys)
        db = dsadb.connect(live=str(wide))
        db.execute("SET paged_bigint_keys = " + keys)
        db.execute("CREATE TABLE w(k BIGINT PRIMARY KEY, v INT)")
        db.execute("CREATE TABLE n(k INT PRIMARY KEY, v INT)")
        db.execute("INSERT INTO w VALUES(3, 0), (9007199254740993, 1)")
        db.execute("INSERT INTO n VALUES(3, 0)")
        db.vacuum_indexed()
        db.close()
        db = dsadb.connect(live=str(wide), paged_write=True)
        if keys == "off":
            try:
                db.execute("UPDATE w SET v = 2 WHERE k = 3")
                raise AssertionError("a paged write on a BIGINT key")
            except dsadb.Error as e:
                assert e.sqlstate == "55000" and "INTEGER primary key" in str(e), (e.sqlstate, str(e))
            assert sorted(db.execute("SELECT k, v FROM w")) == [(3, 0), (9007199254740993, 1)]
        else:
            db.execute("UPDATE w SET v = 2 WHERE k = 9007199254740993")
            assert sorted(db.execute("SELECT k, v FROM w")) == [(3, 0), (9007199254740993, 2)]
        db.execute("UPDATE n SET v = 2 WHERE k = 3")
        assert db.execute("SELECT v FROM n") == [(2,)]
        db.close()
    # A sequence advances under a resident writer: the paged writer says so.
    seq = root / "sequence"
    db = dsadb.connect(live=str(seq))
    db.execute("CREATE TABLE q(k INT PRIMARY KEY, n BIGINT)")
    db.execute("CREATE SEQUENCE s")
    db.execute("INSERT INTO q VALUES (1, nextval('s'))")
    db.vacuum_indexed()
    db.close()
    db = dsadb.connect(live=str(seq), paged_write=True)
    for sql in ("INSERT INTO q VALUES (2, nextval('s'))", "SELECT nextval('s')", "SELECT setval('s', 9)"):
        try:
            db.execute(sql)
            raise AssertionError(("a paged writer advanced a sequence", sql))
        except dsadb.Error as e:
            assert e.sqlstate == "55000" and "sequences" in str(e), (sql, e.sqlstate, str(e))
    db.execute("INSERT INTO q VALUES (2, 2)")
    assert sorted(db.execute("SELECT k, n FROM q")) == [(1, 1), (2, 2)]
    db.close()


with tempfile.TemporaryDirectory() as work:
    folder = Path(work)
    upserts(folder)
    run(folder)
    random_histories(folder)
    merged_histories(folder)
    merged_overlaps(folder)
    large(folder)
    guards(folder)
print("paged writer passed")
