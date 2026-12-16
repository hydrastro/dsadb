"""K01 integer maps compared against a dictionary and a separate SQL table."""
import importlib.util
from pathlib import Path
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
missing = dsadb.MISSING


def error(kind, fn, *args, **kwargs):
    try:
        fn(*args, **kwargs)
    except kind as exc:
        return exc
    raise AssertionError(fn)


def initialize(path):
    with dsadb.connect(live=str(path)) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT CHECK(v>=0))")
        db.execute("INSERT INTO t VALUES(-1,NULL),(1,7)")
        db.vacuum_indexed()


def history(folder, paged):
    path = str(folder / ("paged" if paged else "resident"))
    shadow = str(folder / ("sql" if paged else "sql2"))
    initialize(path)
    initialize(shadow)
    model = {-1: None, 1: 7}
    rng = random.Random(273)
    all_rows = "SELECT ROW_ID(),k,v FROM t ORDER BY k"
    keys = list(range(-20,21)) + [-2147483648,2147483647]
    checks = 0
    for epoch in range(10):
        with dsadb.connect(live=path, paged_write=paged) as db, dsadb.connect(live=shadow) as ref:
            m = db.kv("t", "k", "v")
            assert isinstance(m, dsadb.IntegerMap)
            assert m.get_many([]) == []
            before = model.copy()
            start = db.execute(all_rows)
            assert start == ref.execute(all_rows)
            if paged:
                pinned = dsadb.connect(live=path, reader=True)
                old = pinned.kv("t", "k", "v")
            for c in (db, ref):
                c.execute("BEGIN")
            for j in range(150):
                if j == 40:
                    save = model.copy()
                    for c in (db, ref):
                        c.execute("SAVEPOINT s")
                if j == 100:
                    for c in (db, ref):
                        c.execute("ROLLBACK TO s")
                        c.execute("RELEASE s")
                    model = save
                key = rng.choice(keys)
                prior = model.get(key, missing)
                op = rng.randrange(6)
                value = rng.choice([None, 0, rng.randrange(10000), 2147483647])
                if op == 0:
                    m.put(key, value)
                    ref.execute("INSERT INTO t VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", (key,value))
                    model[key] = value
                    assert db.changes == ref.changes == 1
                elif op == 1:
                    changed = m.delete(key)
                    ref.execute("DELETE FROM t WHERE k=?", (key,))
                    assert changed == (prior is not missing) == bool(ref.changes)
                    model.pop(key, None)
                elif op == 2:
                    for c in (db,ref):
                        c.execute("UPDATE t SET v=? WHERE k=?", (value,key))
                    if prior is not missing:
                        model[key] = value
                else:
                    expect = rng.choice([missing, None, prior, prior, 0, 7])
                    desired = missing if expect is not missing and rng.randrange(4) == 0 else value
                    changed = m.compare_exchange(key, expect, desired)
                    assert changed == (expect == prior)
                    if expect is missing:
                        ref.execute("INSERT INTO t VALUES(?,?) ON CONFLICT(k) DO NOTHING", (key,desired))
                    else:
                        clause = "DELETE FROM t" if desired is missing else "UPDATE t SET v=?"
                        params = [] if desired is missing else [desired]
                        ref.execute(clause+" WHERE k=? AND v IS NOT DISTINCT FROM ?", (*params,key,expect))
                    assert bool(db.changes) == changed == bool(ref.changes)
                    if changed:
                        if desired is missing:
                            del model[key]
                        else:
                            model[key] = desired
                assert m.get(key) == model.get(key,missing)
                probes = [key,key,rng.choice(keys),-1,2,47,1]
                assert m.get_many(iter(probes)) == [model.get(k,missing) for k in probes]
                checks += 1
                if j % 19 == 0:
                    assert db.execute(all_rows) == ref.execute(all_rows)
            commit = epoch % 3 != 1
            if not commit:
                model = before
            for c in (db,ref):
                c.execute("COMMIT" if commit else "ROLLBACK")
            if paged:
                assert old.get_many(keys) == [before.get(k,missing) for k in keys]
                assert pinned.execute(all_rows) == start
                pinned.close()
                error(ValueError, old.get, 1)
                with dsadb.connect(live=path,reader=True) as new:
                    latest = new.kv("t","k","v")
                    assert latest.get_many(keys) == [model.get(k,missing) for k in keys]
                    error(dsadb.Error,latest.put,1,1)
            assert db.execute(all_rows) == ref.execute(all_rows)
            assert m.get_many(keys) == [model.get(k,missing) for k in keys]
            db.execute("CHECKPOINT")
            db.integrity_check()
        error(ValueError, m.get, 1)
    with dsadb.connect(live=path) as db:
        assert db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
    print("Integer map vs SQL and dictionary", "paged" if paged else "resident", checks, "operations passed")


def guards(folder):
    with dsadb.connect() as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT CHECK(v>=0))")
        db.execute("CREATE TABLE wrong(k INT PRIMARY KEY,v TEXT)")
        db.execute("CREATE TABLE wide(k INT PRIMARY KEY,v INT,x INT)")
        for name in ('t"; DROP TABLE t; --', "q.t", "t"*64, "wrong", "wide", ""):
            error(dsadb.Error,db.kv,name,"k","v")
        error(dsadb.Error,db.kv,"t","k","k")
        m = db.kv("t","k","v")
        m.put(-1, None)
        assert m.get(-1) is None and m.get(1) is missing
        for args in [(1,missing,missing),(-1,None,-5),(2,missing,2**32)]:
            error(dsadb.Error,m.compare_exchange,*args)
        error(dsadb.Error,m.get_many,[0,2**32])
        error(TypeError,m.get_many,[0,None])
        error(TypeError,m.get,1.0)
        error(TypeError,m.put,1,missing)
        error(TypeError,m.put,1,"1")
        error(OverflowError,m.get,2**100)
        db.execute("BEGIN READ ONLY")
        error(dsadb.Error,m.put,1,3)
        db.execute("ROLLBACK")
        assert m.get_many([-1,1]) == [None,missing]
        m.put(-1, 13)
        db.execute("DROP TABLE t")
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
        error(dsadb.Error,m.get,-1)
        error(dsadb.Error,m.put,-1,4)
        assert db.execute("SELECT * FROM t") == []
        a,b = db.kv("t","k","v"),db.kv("t","k","v")
        m.close()
        a.close()
        a.close()
        b.put(0,0)
        assert b.get(0)==0
        def close_mid_iteration():
            yield 1
            db.close()
            yield 2
        error(ValueError,b.get_many,close_mid_iteration())
        error(ValueError,b.get,0)
    path = str(folder/"pressure")
    initialize(path)
    with dsadb.connect(live=path, paged_write=True) as db:
        m = db.kv("t","k","v")
        db.execute("SET checkpoint_pages=0,paged_wal_pages=4")
        with dsadb.connect(live=path,reader=True) as pin:
            m.put(1,8)
            assert error(dsadb.Error,m.compare_exchange,1,8,9).status == "BUSY"
            assert error(dsadb.Error,m.delete_range,-1,1,limit=1).status == "BUSY"
            assert not db.in_transaction and m.scan() == [(-1,None),(1,8)]
            assert m.get(1) == 8
            assert pin.kv("t","k","v").get(1) == 7
        assert m.compare_exchange(1,8,9)
        assert not m.compare_exchange(1,8,10)
        assert m.get(1) == 9
    print("Integer map error recovery, handle lifetimes and pressure passed")


def batches(root, paged):
    path = str(root/("pipeline" if paged else "pipeline-resident"))
    initialize(path)
    model = {-1:None, 1:7}
    rng = random.Random(2027)
    nops = 0
    with dsadb.connect(live=path, paged_write=paged, **({"write_memory":64} if paged else {})) as db:
        m = db.kv("t","k","v")
        assert m.apply([]) == []
        assert m.apply([("check",-1,None),("check",9,missing),("get",1)]) == [None,None,7]
        assert m.apply([("compare_exchange",1,None,10),("get",1)]) == [False,7]
        assert db.changes == 0
        for bad in (("bad",1),("put",1),("get",2,3),("put",2,missing),(),("delete",)):
            error(ValueError, m.apply, [("put",1,9),bad])
            assert m.get(1) == 7
        def fail_before_execution():
            yield ("put",1,9)
            raise RuntimeError("stopped iterator")
        error(RuntimeError,m.apply,fail_before_execution())
        assert m.get(1) == 7
        db.execute("BEGIN READ ONLY")
        assert m.apply([("get",1)]) == [7]
        error(dsadb.Error, m.apply, [("put",1,9)])
        assert db.in_transaction
        db.execute("ROLLBACK")
        if paged:
            pin = dsadb.connect(live=path,reader=True)
            older = pin.kv("t","k","v")
            assert older.apply([("get",1),("check",-1,None)]) == [7,None]
            error(dsadb.Error,older.apply,[("get",1),("put",1,9)])
        for turn in range(120):
            outer = turn%3 != 0
            before = model.copy()
            if outer:
                db.execute("BEGIN")
                db.execute("SAVEPOINT dsadb_kv_batch")
                m.put(1,turn)
                model[1] = turn
            saved = model.copy()
            commands, expected = [], []
            changes = 0
            for _ in range(25):
                k = rng.randint(-7,7)
                old = model.get(k,missing)
                v = rng.choice([None, 0, turn+1])
                action = rng.randrange(5)
                if action == 0:
                    commands.append(("get",k))
                    expected.append(old)
                elif action == 1:
                    commands.append(("put",k,v))
                    expected.append(None)
                    model[k] = v
                    changes += 1
                elif action == 2:
                    commands.append(("delete",k))
                    expected.append(old is not missing)
                    changes += old is not missing
                    model.pop(k,None)
                elif action == 3:
                    commands.append(("check",k,old))
                    expected.append(None)
                else:
                    e = rng.choice([old,old,missing,None,0])
                    desired = missing if e is not missing and rng.randrange(2) else v
                    commands.append(("compare_exchange",k,e,desired))
                    expected.append(e == old)
                    if e == old:
                        if desired is missing:
                            del model[k]
                        else:
                            model[k] = desired
                        changes += 1
            nops += len(commands)
            if paged:
                serial = db.live_view_stats["serial"]
            if turn%4 == 0:
                commands.append(rng.choice([("check",0,9999), ("put",0,-1), ("delete",2**31)]))
                exc = error(dsadb.Error,m.apply,commands)
                assert exc.batch_index == len(commands)-1
                assert db.changes == 0
                model = saved
            else:
                assert m.apply(iter(commands)) == expected
                assert db.changes == changes
            assert db.in_transaction == outer
            if paged:
                assert db.live_view_stats["serial"] == serial + int(not outer and turn%4 != 0 and changes>0)
                assert older.apply([("get",1),("get",-1)]) == [7,None]
            assert db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
            if outer:
                if turn%2:
                    db.execute("ROLLBACK TO dsadb_kv_batch")
                    model = before
                db.execute("COMMIT")
            assert db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
        if paged:
            db.execute("SET paged_wal_pages=4")
            attempted = [("put",i,100) for i in range(8)]
            exc = error(dsadb.Error,m.apply,attempted)
            assert exc.status == "BUSY" and not db.in_transaction
            assert not hasattr(exc,"batch_index")
            assert db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
            pin.close()
            db.execute("CHECKPOINT")
            db.execute("SET paged_wal_pages=3")
            assert error(dsadb.Error,m.apply,attempted).status == "LIMIT"
            assert not db.in_transaction and db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
            db.execute("RESET paged_wal_pages")
        db.integrity_check()
        def closing():
            yield ("delete",1)
            m.close()
        error(ValueError,m.apply,closing())
    with dsadb.connect(live=path) as db:
        assert db.execute("SELECT k,v FROM t ORDER BY k") == sorted(model.items())
        db.integrity_check()
    print("Atomic integer batches", "paged" if paged else "resident", nops, "operations passed")


def exhausted(root, paged):
    path = str(root/("limited-paged" if paged else "limited-resident"))
    initialize(path)
    limit = 384 * 1024
    with dsadb.connect(live=path,paged_write=paged,memory_limit=limit) as db:
        m = db.kv("t","k","v")
        for outer in (False,True):
            if outer:
                db.execute("BEGIN")
                m.put(0,42)
            before = db.execute("SELECT ROW_ID(),k,v FROM t ORDER BY k")
            commands = (("put",k,k) for k in range(2,8194))
            exc = error(dsadb.Error, m.apply, commands)
            assert exc.status == "LIMIT" and exc.batch_index > 0
            assert db.in_transaction == outer and db.memory_stats["peak"] <= limit
            assert db.execute("SELECT ROW_ID(),k,v FROM t ORDER BY k") == before
            assert m.apply([("put",5,4),("delete",5)]) == [None,True]
            if outer:
                db.execute("ROLLBACK")
        db.integrity_check()
    print("Atomic batch under a hard memory cap", "paged" if paged else "resident", "passed")


MIN, MAX = -(2**31), 2**31-1


def scan_model(model, low, high, reverse, limit, after=None):
    rows = sorted(((k,v) for k,v in model.items() if low <= k <= high and
                   (after is None or (k < after if reverse else k > after))),reverse=reverse)
    return rows[:limit]


def check_pages(m, model, rng):
    for rev in (False,True):
        cursor = None
        seen = []
        while True:
            page = m.scan(reverse=rev, after=cursor, limit=rng.choice([31,67,113,256]))
            if not page:
                break
            if cursor is not None:
                assert page[0][0] < cursor if rev else page[0][0] > cursor
            cursor = page[-1][0]
            seen.extend(page)
            assert len(seen) <= len(model)
        assert seen == sorted(model.items(),reverse=rev)
    assert m.scan(after=MAX) == [] and m.scan(after=MIN,reverse=True) == []
    assert m.scan(20,19) == [] and m.scan(limit=0) == []
    assert m.scan() == sorted(model.items())[:100]
    error(ValueError,m.scan,limit=-1)
    error(ValueError,m.scan,after=MAX+1)
    error(ValueError,m.scan,low=MIN-1)
    error(ValueError,m.delete_range,0,1,limit=-1)


def ordered_ranges(folder, paged):
    path = str(folder/("ranges-paged" if paged else "ranges-memory"))
    rng = random.Random(1352)
    keys = [MIN,MAX] + list(range(-2400,2401,3))
    rng.shuffle(keys)
    model = {k:(None if k%13 == 0 else k//2) for k in keys}
    with dsadb.connect(live=path) as init:
        init.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
        init.execute("BEGIN")
        init.executemany("INSERT INTO t VALUES(?,?)",list(model.items()))
        init.execute("COMMIT")
        init.vacuum_indexed()
        if paged:
            init.save_indexed(str(folder/"kv.snap"))
    if paged:
        with dsadb.connect(snapshot=str(folder/"kv.snap")) as snap:
            m = snap.kv("t","k","v")
            check_pages(m, model, rng)
            error(dsadb.Error, m.delete_range, MIN, MAX)
            # Damage only the stored CRC of a data page in this disposable
            # DSIX file. Cached plans must revalidate fresh pager contents.
            assert m.scan(limit=len(model)) == sorted(model.items())
            with (folder/"kv.snap").open("r+b") as f:
                offset = 3*4096 - 1
                f.seek(offset)
                crc_byte = f.read(1)
                f.seek(offset)
                f.write(bytes([crc_byte[0] ^ 1]))
            assert error(dsadb.Error,m.scan,limit=len(model)).status == "CORRUPT"
            with (folder/"kv.snap").open("r+b") as f:
                f.seek(offset)
                f.write(crc_byte)
            assert m.scan(limit=len(model)) == sorted(model.items())
    start = model.copy()
    with dsadb.connect(live=path, paged_write=paged) as db:
        m = db.kv("t","k","v")
        if paged:
            old = dsadb.connect(live=path,reader=True)
            older = old.kv("t","k","v")
            error(dsadb.Error,older.delete_range,MIN,MAX,5)
            for rev in (False,True):
                stats = db.indexed_stats
                expected = sorted(model.items(),reverse=rev)
                assert m.scan(limit=len(model),reverse=rev) == expected
                assert 0 < db.indexed_stats["data_reads"] - stats["data_reads"] < 50
                stats = db.indexed_stats
                order = "DESC" if rev else "ASC"
                assert db.execute("SELECT k,v FROM t ORDER BY k " + order) == expected
                assert db.indexed_stats["key_probes"] - stats["key_probes"] == 1
                filtered = [(k,v) for k,v in expected if v is not None and -1800 < k <= 1300]
                sql = "SELECT k,v FROM t WHERE k>? AND k<=? AND v IS NOT NULL ORDER BY k "
                assert db.execute(sql+order+" LIMIT 50000 OFFSET 75",(-1800,1300)) == filtered[75:]
            assert db.execute("SELECT k FROM t WHERE k>2147483647 ORDER BY k") == []
        check_pages(m,model,rng)
        db.execute("BEGIN")
        db.execute("SAVEPOINT start")
        for i in range(230):
            k = rng.randint(-2700,2700)
            if i%5:
                v = rng.choice([None,i,-i])
                m.put(k,v)
                model[k] = v
            else:
                m.delete(k)
                model.pop(k,None)
            if i%23 == 0:
                lo, hi = sorted((rng.randint(-2400,2400),rng.randint(-2400,2400)))
                rev = bool(i%2)
                cap = rng.choice([0,5,7,23])
                want = scan_model(model,lo,hi,rev,cap)
                assert m.delete_range(lo,hi,cap,reverse=rev) == len(want)
                assert db.changes == len(want)
                for key,_ in want:
                    del model[key]
            if i == 119:
                db.execute("ROLLBACK TO start")
                model = start.copy()
            lo,hi = sorted((k,rng.randint(-2500,2500)))
            after = rng.choice([None,MIN,MAX,rng.randint(lo,hi)])
            reverse = bool(rng.getrandbits(1))
            limit = rng.choice([1, 5, 15, 70, 145, 300, 2048])
            want = scan_model(model,lo,hi,reverse,limit,after)
            got = m.scan(lo,hi,limit,reverse,after)
            assert got == want, (i,lo,hi,limit,reverse,after,got[:3],want[:3])
        db.execute("COMMIT")
        before = db.live_view_stats["serial"] if paged else None
        want = scan_model(model,-99,99,False,None)
        assert m.delete_range(-99,99) == len(want)
        for key,_ in want:
            del model[key]
        if paged:
            assert db.live_view_stats["serial"] == before + 1
            check_pages(older,start,rng)
            old.close()
        check_pages(m,model,rng)
        db.execute("BEGIN READ ONLY")
        error(dsadb.Error,m.delete_range,MIN,MAX,1)
        db.execute("ROLLBACK")
        db.integrity_check()
    with dsadb.connect(live=path,reader=True) as db:
        check_pages(db.kv("t","k","v"),model,rng)
    with dsadb.connect(live=path) as db:
        assert db.execute("SELECT * FROM t ORDER BY k") == sorted(model.items())
    print("Ordered integer scans, keyset paging and range deletes", "paged" if paged else "resident", "passed")


def walk_runs(folder):
    path = str(folder/"walk")
    with dsadb.connect(live=path) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
        db.execute("INSERT INTO t SELECT value,value FROM generate_series(-10000,10000)")
        db.execute("DELETE FROM t WHERE k IN (-7777,7001)")
        db.vacuum_indexed()
    with dsadb.connect(live=path,paged_write=True) as db:
        m = db.kv("t","k","v")
        db.execute("BEGIN")
        db.execute("UPDATE t SET k=-k WHERE k IN (-41,41)")
        db.execute("UPDATE t SET k=10501 WHERE k=0")
        db.execute("DELETE FROM t WHERE k BETWEEN 45 AND 899")
        m.put(88,None)
        m.put(-7777,1)
        db.execute("COMMIT")
    with dsadb.connect(live=path,reader=True,memory_limit=196608) as db:
        m = db.kv("t","k","v")
        expected = {k:k for k in range(-10000,10001) if k not in (7001,0) and not 45 <= k <= 899}
        expected.update({10501:0,41:-41,-41:41,88:None,-7777:1})
        for rev in (True,False):
            counters = db.indexed_stats
            assert m.scan(limit=25000,reverse=rev) == sorted(expected.items(),reverse=rev)
            assert db.indexed_stats["key_probes"] - counters["key_probes"] == 1
            assert db.memory_stats["peak"] <= 196608
        db.integrity_check()
    print("Forward and reverse live B+ tree walks across edits and sparse IDs passed")


def bulk_deadlines(folder):
    path = str(folder/"deadlines")
    snap = str(folder/"deadlines.dsix")
    with dsadb.connect(live=path) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT,e TIMESTAMP)")
        db.execute("""INSERT INTO t SELECT value,
            CASE WHEN value%13=0 THEN NULL ELSE value END,
            CASE WHEN value%3=0 THEN TIMESTAMP '2040-01-01 00:00:00' ELSE NULL END
            FROM generate_series(1,6000)""")
        db.vacuum_indexed()
        db.save_indexed(snap)
    rng = random.Random(12)
    keys = [rng.randint(-300,6300) for _ in range(3000)]
    keys += keys[:20]+[1,1,1,3,3,13,13]
    want = [missing if not 1<=k<=6000 or k%3==0 else None if k%13==0 else k for k in keys]
    raw = [(1<=k<=6000,k if 1<=k<=6000 and k%13 else None) for k in keys]
    for config in (dict(live=path,reader=True),dict(snapshot=snap)):
        for cap in (196608,16*1024**2):
            with dsadb.connect(**config,memory_limit=cap) as db:
                db.set_clock("2040-01-01 00:00:00")
                m = db.kv("t","k","v","e")
                stats = db.indexed_stats
                assert m.get_many(keys)==want
                if cap>196608:
                    assert db.indexed_stats["index_reads"]-stats["index_reads"] < 125
                    assert db.indexed_stats["data_reads"]-stats["data_reads"] < 50
                assert db.lookup_integers("SELECT v FROM t WHERE k=?",keys)==raw
                assert db.lookup_integers("SELECT v FROM t WHERE ROW_ID()=?",keys)==raw
                assert db.memory_stats["peak"]<=cap
    print("Bulk deadline, primary key and row ID probes under tight and normal cache budgets passed")


def expiry(folder, paged):
    path = str(folder/("expiry-paged" if paged else "expiry-memory"))
    t0 = "2040-02-28 23:59:58.125"
    t1 = "2040-02-29 00:00:01.125"
    t2 = "2040-02-29 00:00:08.125"
    with dsadb.connect(live=path) as init:
        init.execute("CREATE TABLE t(v INT, e TIMESTAMP(6), k INT PRIMARY KEY)")
        init.set_clock(t0)
        error(dsadb.Error,init.kv,"t","k","v")
        error(dsadb.Error,init.kv,"t","k","v","k")
        m = init.kv("t","k","v",expiry="e")
        m.apply([("put",1,None,3),("put",2,4,10),("put",3,None),("put",4,4,3),("put",5,0,1)])
        assert m.deadline(1)==t1 and m.deadline(2)==t2 and m.deadline(3) is None
        assert m.deadline(6) is missing
        assert m.ttl(1)==3 and m.ttl(3) is None and m.ttl(6) is missing
        init.vacuum_indexed()
    with dsadb.connect(live=path,paged_write=paged) as db:
        m = db.kv("t","k","v","e")
        db.set_clock("2040-02-29 00:00:01.124999")
        assert m.ttl(1)==1 and m.ttl(2)==8
        assert m.get(1) is None
        db.set_clock(t1)
        assert m.ttl(1) is missing and m.ttl(2)==7
        assert m.get_many([1,1,2,3,4,5,6]*100)==[missing,missing,4,None,missing,missing,missing]*100
        assert m.scan(limit=1)==[(2,4)] and m.scan(reverse=True)==[(3,None),(2,4)]
        assert m.deadline(1) is missing and not m.expire(1,10) and not m.persist(1)
        assert not m.delete(1) and not m.compare_exchange(1,None,0)
        assert not m.compare_exchange(3,missing,8)
        assert not m.persist(3)
        assert m.sweep(limit=0)==0
        error(ValueError,m.sweep,limit=-1)
        assert error(dsadb.Error,m.put,3,0,ttl=0).status=="RANGE"
        db.execute("BEGIN")
        db.execute("SAVEPOINT s")
        assert m.sweep(limit=2)==2 and db.changes==2
        assert db.execute("SELECT k FROM t ORDER BY k")==[(2,),(3,),(4,)]
        db.execute("ROLLBACK TO s")
        assert db.execute("SELECT COUNT(*) FROM t")==[(5,)]
        assert m.delete_range(1,5,limit=1,reverse=True)==1
        assert m.scan()==[(2,4)]
        db.execute("ROLLBACK")
        if paged:
            reader = dsadb.connect(live=path,reader=True)
            reader.set_clock(t0)
            old = reader.kv("t","k","v","e")
            assert old.get(1) is None
            error(dsadb.Error,old.sweep)
        assert m.compare_exchange(1,missing,99) and m.deadline(1) is None
        assert m.expire(3,8) and m.persist(3)
        assert m.apply([("delete_expired",4),("delete_expired",1),("get",1),
                        ("put",6,None,7),("persist",6),("expire",6,7)]) == [True,False,99,None,True,True]
        assert m.deadline(6)==t2
        assert m.sweep()==1 and m.sweep()==0
        assert error(dsadb.Error,m.apply,[("persist",6),("put",2,0,1),("check",2,5)]).batch_index==2
        assert m.deadline(6)==t2 and m.get(2)==4
        m.put(2,7)
        assert m.deadline(2) is None
        if paged:
            assert old.get(1) is None and old.get(5)==0
            reader.set_clock(t1)
            assert old.get(1) is missing and old.get(5) is missing
            reader.close()
        db.set_clock("9999-12-31 23:59:59")
        assert error(dsadb.Error,m.expire,2,1).status=="RANGE"
    with dsadb.connect(live=path,reader=True) as db:
        db.set_clock(t2)
        m = db.kv("t","k","v","e")
        assert m.scan()==[(1,99),(2,7),(3,None)]
        assert db.execute("SELECT COUNT(*) FROM t")==[(4,)]
    print("Expiry, ordering, restart, nested rollback and UTC edges", "paged" if paged else "resident", "passed")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    expiry(root,False)
    expiry(root,True)
    bulk_deadlines(root)
    guards(root)
    history(root, False)
    history(root, True)
    batches(root,False)
    batches(root,True)
    exhausted(root,False)
    exhausted(root,True)
    ordered_ranges(root,False)
    ordered_ranges(root,True)
    walk_runs(root)
