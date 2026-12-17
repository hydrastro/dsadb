"""A paged reader must not call a valid expression-index layout tail corrupt."""
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


cli, helper, module = [Path(arg).resolve() for arg in sys.argv[1:]]
spec = importlib.util.spec_from_file_location("dsadb", module)
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
BUDGET = 512 * 1024
COUNT = 5000
QUERY = "SELECT k FROM t WHERE n+7=24 AND LOWER(label)='id17'"


def run(root, *args, fail=None):
    p = subprocess.run([cli,*args],input="",cwd=root,capture_output=True,text=True,timeout=35)
    assert (p.returncode != 0) == (fail is not None), (args,p.stdout,p.stderr)
    if fail:
        assert fail in p.stderr, (args,p.stderr)
    return p


def check_error(fn, status, sqlstate=None):
    try:
        fn()
    except dsadb.Error as e:
        assert e.status == status and (sqlstate is None or e.sqlstate == sqlstate), (e.status,e.sqlstate,e)
    else:
        raise AssertionError(f"open unexpectedly succeeded instead of {status}")


def native(kind, path, key):
    subprocess.run([helper, kind, path, str(key)], check=True, timeout=30)


def stats(p, label):
    return int(re.search(rf"\b{label}=(\d+)",p.stderr)[1])


def exercise(root, secondary):
    live, snap, flat = [root/f"{secondary}.{suffix}" for suffix in ("live","dsix","snap")]
    setting = f"paged_secondary={secondary}"
    args = ("--database",live,"--set",setting)
    budget = ("--memory-limit",str(BUDGET))
    seed = ("CREATE TABLE t(k INT PRIMARY KEY,n INT,label TEXT,flag BOOLEAN); "
            "INSERT INTO t SELECT value,value,CONCAT('ID',CAST(value AS TEXT)),value%2=0 "
            f"FROM generate_series(1,{COUNT}); "
            "CREATE INDEX ordinary ON t(n)")
    run(root,*args,"--vacuum-indexed","-e",seed)
    # Ordinary secondary control: the v2 base has ready postings.
    result = run(root,*args,"--paged",*budget,"--scan-stats","-e","EXPLAIN SELECT k FROM t WHERE n=17")
    assert ("SECONDARY" in result.stdout) == (secondary=="on"), (result.stdout,result.stderr)
    assert stats(result,"tail_segments") == 0
    before = run(root,*args,"-e",QUERY).stdout
    assert before == "k\n17\n"
    definitions = ("CREATE INDEX expr ON t((n+7)); CREATE INDEX words ON t(LOWER(label)); "
                   "CREATE UNIQUE INDEX conditional ON t((n+9)) WHERE flag=TRUE; "
                   "CREATE INDEX ordinary_partial ON t(n) WHERE flag=TRUE")
    run(root,*args,"-e",definitions)
    # Genuine DML appended beyond the offending catalog record must
    # survive both the failed open and the resident compaction.
    edit = "UPDATE t SET label='Changed' WHERE k=17; INSERT INTO t VALUES (9000,17,'ID17',FALSE)"
    run(root,*args,"-e",edit)
    # Capture bytes *after* writer close; read-only failures must not
    # discard or rewrite the already committed WAL or its base index.
    names = ("dsadb.pages","dsadb.wal","dsadb.idx")
    original = {name:(live/name).read_bytes() for name in names}
    p = run(root,*args,"--paged",*budget,"-e",QUERY,fail="UNSUPPORTED:")
    assert "VACUUM (INDEXED)" in p.stderr and "CORRUPT" not in p.stderr
    check_error(lambda: dsadb.connect(live=str(live), reader=True, memory_limit=BUDGET),
                "UNSUPPORTED","0A000")
    native("unsupported",live,9000)
    assert original == {name:(live/name).read_bytes() for name in names}
    run(root,*args,"--rebuild-live-index")
    run(root,*args,"--paged",*budget,"-e",QUERY,fail="UNSUPPORTED:")
    assert run(root,*args,"-e",QUERY).stdout == "k\n9000\n"

    # Resident persistence includes the index definitions; neither the
    # refusal nor the later successful reader has silently omitted them.
    with dsadb.connect(live=str(live)) as writer:
        ddl = writer.execute("SHOW CREATE TABLE t")[0][1].lower()
        for name in ("ordinary","expr","words","conditional","ordinary_partial"):
            assert f'"{name}"' in ddl, ddl
        check_error(lambda: writer.execute("INSERT INTO t VALUES (9001,18,'duplicate',TRUE)"), "CONSTRAINT")
        writer.save_indexed(str(snap))
        writer.save(str(flat))
    run(root,*args,"--vacuum-indexed")
    # Use both snapshot formats and both public APIs.
    native("snapshot",snap,9000)
    native("snapshot",flat,9000)
    native("live",live,9000)
    ddl = run(root,*args,"--paged",*budget,"-e","SHOW CREATE TABLE t").stdout.lower()
    for name in ("ordinary","expr","words","conditional","ordinary_partial"):
        assert f'"{name}"' in ddl, ddl
    with dsadb.connect(snapshot=str(snap),memory_limit=BUDGET) as old:
        assert old.execute(QUERY) == [(9000,)]
        assert old.execute("SELECT COUNT(*) FROM t") == [(5001,)]
        # A detached indexed snapshot remains pinned to the old data
        # while a resident live writer commits to a different source.
        run(root,*args,"-e","DELETE FROM t WHERE k IN (2,4,6); UPDATE t SET n=17,label='Id17' WHERE k=25")
        assert old.execute(QUERY) == [(9000,)]
        assert old.execute("SELECT COUNT(*) FROM t") == [(5001,)]
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as pin:
        assert pin.execute(QUERY+" ORDER BY k") == [(25,),(9000,)]
        assert pin.execute("SELECT COUNT(*) FROM t") == [(4998,)]
        # The named live generation cannot admit a resident writer while
        # the same generation is pinned. Do not pretend a paged writer is supported.
        check_error(lambda: dsadb.connect(live=str(live)), "BUSY")
        assert pin.execute(QUERY+" ORDER BY k") == [(25,),(9000,)]
        assert pin.memory_stats["peak"] <= BUDGET
        pin.integrity_check()
    run(root,*args,"--paged-write","-e","SELECT 1",fail="STATE:")
    plan = run(root,*args,"--paged",*budget,"--scan-stats","-e","EXPLAIN "+QUERY)
    assert "SECONDARY" not in plan.stdout, plan.stdout
    assert stats(plan,"tail_segments") >= 2
    assert stats(plan,"index_base_serial") > 0
    check = "SELECT k FROM t WHERE (n+7=? AND LOWER(label)=?) OR (flag=? AND k=?) ORDER BY k"
    values = (24,"id17",True,18)
    model = {k:(k,f"ID{k}",k%2==0) for k in range(1,COUNT+1) if k not in (2,4,6)}
    model.update({17:(17,"Changed",False),25:(17,"Id17",False),9000:(17,"ID17",False)})
    expected = [(k,) for k,(n,label,flag) in sorted(model.items())
                if (n+7==values[0] and label.lower()==values[1]) or (flag==values[2] and k==values[3])]
    for opts in (dict(),dict(reader=True,memory_limit=BUDGET)):
        with dsadb.connect(live=str(live),**opts) as db:
            assert db.execute(check,values) == expected
            db.integrity_check()

    # Dropping an expression index removes its hidden column (tag 10).
    # Again do not serve the old row layout, even if a sidecar is absent.
    run(root,*args,"-e","DROP INDEX expr")
    run(root,*args,"--paged",*budget,"-e",QUERY,fail="UNSUPPORTED:")
    (live/"dsadb.idx").unlink()
    run(root,*args,"--paged",*budget,"-e",QUERY,fail="UNSUPPORTED:")
    run(root,*args,"--vacuum-indexed")
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as db:
        ddl = db.execute("SHOW CREATE TABLE t")[0][1].lower()
        assert '"expr"' not in ddl and '"conditional"' in ddl, ddl
        assert db.execute(check,values) == expected
        db.integrity_check()

    # Real byte damage remains corruption, not "unsupported", after
    # the supported compaction has made all catalog records readable.
    broken = root/f"{secondary}.broken"
    shutil.copytree(live,broken)
    page = broken/"dsadb.pages"
    raw = bytearray(page.read_bytes())
    assert len(raw) >= 4096
    raw[26] ^= 0x80
    page.write_bytes(raw)
    run(root,"--database",broken,"--paged",*budget,"--integrity-check",fail="CORRUPT:")
    bad_path = root/f"{secondary}.not-a-directory"
    bad_path.write_bytes(b"not a database directory")
    run(root,"--database",bad_path,"--paged","-e","SELECT 1",fail="IO:")


with tempfile.TemporaryDirectory(prefix="dsadb-paged-expression-") as work:
    for mode in ("off","on"):
        exercise(Path(work),mode)
print("Paged expression indexes: fail-closed refusal, resident recovery, compacted live/indexed snapshot parity (v1 and v2)")
