"""Replay empty table layouts without materializing other tables or dropping data."""
import importlib.util
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib


cli, helper, module = [Path(arg).resolve() for arg in sys.argv[1:]]
spec = importlib.util.spec_from_file_location("dsadb", module)
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
BUDGET = 512 * 1024
ROWS = 12000


def run(root, *args, fail=None):
    p = subprocess.run([cli,*args],input="",cwd=root,capture_output=True,text=True,timeout=40)
    assert (p.returncode != 0) == (fail is not None), (args,p.stdout,p.stderr)
    if fail:
        assert fail in p.stderr, (args,p.stderr)
    return p


def check_error(fn, status, sqlstate=None):
    try:
        fn()
    except dsadb.Error as e:
        assert e.status == status and (sqlstate is None or sqlstate==e.sqlstate), (e.status,e.sqlstate,e)
    else:
        raise AssertionError(f"open unexpectedly succeeded instead of {status}")


def native(kind, path, key):
    subprocess.run([helper, kind, path, str(key)], check=True, timeout=30)


def column_names(db):
    return [r[0] for r in db.execute("SELECT column_name FROM information_schema.columns "
                                      "WHERE table_schema='public' AND table_name='t' ORDER BY ordinal_position")]


def expr_empty(root, mode):
    live, snap = root/f"expr-{mode}.live", root/f"expr-{mode}.dsix"
    args = ("--database",live,"--set",f"paged_secondary={mode}")
    payload = "W" * 192
    # The compacted base's t has no physical slots, but its previous
    # row allocated a stable ID. A separate table is much larger than
    # the subsequent reader's memory budget.
    seed = ("CREATE TABLE t(k INT PRIMARY KEY,n INT,label TEXT,c INT); "
            "INSERT INTO t VALUES (1,9,'gone',2); TRUNCATE t CONTINUE IDENTITY; "
            "CREATE TABLE wide(k INT PRIMARY KEY,payload TEXT); "
            f"INSERT INTO wide SELECT value,'{payload}' FROM generate_series(1,{ROWS})")
    run(root,*args,"--memory-limit","33554432","--vacuum-indexed","-e",seed)
    assert (live/"dsadb.pages").stat().st_size > BUDGET * 3
    run(root,*args,"--save-indexed",snap)

    change = ("ALTER TABLE t DROP COLUMN c; ALTER TABLE t ADD COLUMN state INT DEFAULT 3; "
              "CREATE INDEX expr ON t((n+7)); CREATE UNIQUE INDEX uq ON t((n+2)) WHERE state>1")
    run(root,*args,"-e",change)
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as before:
        assert column_names(before) == ["k","n","label","state"]
        assert before.execute("SELECT COUNT(*) FROM t") == [(0,)]
        assert '"expr"' in before.execute("SHOW CREATE TABLE t")[0][1]
        serial = before.live_view_stats["serial"]
    # Paged writer remains out of scope even for the other table.
    run(root,*args,"--paged-write","-e","INSERT INTO wide VALUES(13000,'no')",fail="UNSUPPORTED:")
    check_error(lambda: dsadb.connect(live=str(live),paged_write=True), "UNSUPPORTED", "0A000")
    run(root,*args,"-e","INSERT INTO t(k,n,label) VALUES (17,17,'ID17')")
    with dsadb.connect(snapshot=str(snap),memory_limit=BUDGET) as old:
        assert column_names(old) == ["k","n","label","c"]
        assert old.execute("SELECT COUNT(*) FROM t") == [(0,)]
    native("live",live,17)
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as db:
        assert db.live_view_stats["serial"] > serial
        assert db.execute("SELECT ROW_ID(), k, n, label, state FROM t") == [(2,17,17,"ID17",3)]
        assert db.execute("SELECT k,LENGTH(payload) FROM wide WHERE k=?", (ROWS,)) == [(ROWS,192)]
        assert db.execute("SELECT COUNT(*) FROM wide") == [(ROWS,)]
        assert db.memory_stats["peak"] <= BUDGET
        db.integrity_check()
    with dsadb.connect(live=str(live)) as writer:
        check_error(lambda: writer.execute("INSERT INTO t(k,n,label) VALUES (18,17,'dupe')"), "CONSTRAINT")
        writer.execute("TRUNCATE t CONTINUE IDENTITY")
        writer.execute("DROP INDEX expr")
        writer.execute("DROP INDEX uq")
        writer.execute("ALTER TABLE t DROP COLUMN state")
        writer.execute("ALTER TABLE t ADD COLUMN tag TEXT DEFAULT 'ok'")
        writer.execute("INSERT INTO t(k,n,label) VALUES (19,17,'ID17')")
        assert writer.execute("SELECT ROW_ID(),k,n,label,tag FROM t") == [(3,19,17,"ID17","ok")]
    native("live",live,19)
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as db:
        assert column_names(db) == ["k","n","label","tag"]
        assert db.execute("SELECT ROW_ID(),k,n,label,tag FROM t") == [(3,19,17,"ID17","ok")]
        assert db.execute("SELECT COUNT(*) FROM wide") == [(ROWS,)]
        assert db.memory_stats["peak"] <= BUDGET
        db.integrity_check()
    assert "index_base_serial=" in run(root,*args,"--paged","--scan-stats","-e",
                                       "SELECT k FROM wide WHERE k=12000").stderr


def shape_boundaries(root):
    live = root/"holes.live"
    args = ("--database",live)
    run(root,*args,"--vacuum-indexed","-e","CREATE TABLE t(k INT PRIMARY KEY,n INT,label TEXT); "
                                           "INSERT INTO t VALUES(2,17,'ID17')")
    run(root,*args,"-e","DELETE FROM t; CREATE INDEX e ON t((n+7))")
    # Nothing is visible, yet one physical slot in the base still uses
    # the old decoder. Treat this as unsupported until a compaction.
    p = run(root,*args,"--paged","-e","SELECT COUNT(*) FROM t",fail="UNSUPPORTED:")
    assert "CORRUPT" not in p.stderr
    run(root,*args,"--vacuum-indexed")
    assert run(root,*args,"--paged","-e","SELECT COUNT(*) FROM t").stdout.endswith("\n0\n")
    new = root/"new.live"
    args = ("--database",new)
    run(root,*args,"-e","CREATE TABLE t(k INT PRIMARY KEY,n INT,label TEXT); "
                       "CREATE INDEX e ON t((n+7)); INSERT INTO t VALUES(8,17,'ID17')")
    native("live",new,8)

    # The live sidecar was created before the ordinary empty-table
    # layout change. Keep the write gate conservatively explicit.
    plain = root/"plain.live"
    args = ("--database",plain)
    run(root,*args,"--vacuum-indexed","-e","CREATE TABLE t(k INT PRIMARY KEY,n INT,label TEXT)")
    run(root,*args,"-e","ALTER TABLE t ADD COLUMN mark INT DEFAULT 8")
    run(root,*args,"--paged-write","-e","SELECT 1",fail="UNSUPPORTED:")
    run(root,*args,"--vacuum-indexed")
    run(root,*args,"--paged-write","-e","INSERT INTO t(k,n,label) VALUES (1,17,'ID17')")
    assert run(root,*args,"--paged","-e","SELECT mark FROM t").stdout.endswith("\n8\n")

    # A clock default is not a literal default, and SET DATA TYPE can
    # change byte decoding even without changing the column count.
    cases = (
        ("clock","ALTER TABLE t ALTER COLUMN arrived SET DEFAULT CURRENT_TIMESTAMP"),
        ("type","ALTER TABLE t ALTER COLUMN n SET DATA TYPE BIGINT"),
    )
    for name,change in cases:
        args = ("--database",root/f"{name}.live")
        run(root,*args,"--vacuum-indexed","-e","CREATE TABLE t(k INT PRIMARY KEY,n INT,arrived TIMESTAMP(6)); "
                                             "INSERT INTO t VALUES(1,17,NULL)")
        run(root,*args,"-e",change)
        run(root,*args,"--paged","-e","SELECT n FROM t",fail="UNSUPPORTED:")
        assert run(root,*args,"-e","SELECT n FROM t").stdout.endswith("\n17\n")


def literal_defaults(root, mode):
    live = root/f"default-{mode}.live"
    args = ("--database",live,"--set",f"paged_secondary={mode}")
    seed = ("CREATE TABLE t(k INT PRIMARY KEY,n INT DEFAULT 3,label TEXT DEFAULT 'old', "
            "raw BLOB DEFAULT X'4100', gate INT NOT NULL DEFAULT 7); "
            "INSERT INTO t(k) SELECT value FROM generate_series(1,8000); "
            "UPDATE t SET n=17,label='ID17' WHERE k=17; "
            "UPDATE t SET n=NULL,label=NULL,raw=NULL WHERE k=18")
    run(root,*args,"--vacuum-indexed","-e",seed)
    evolve = ("ALTER TABLE t ALTER COLUMN n SET DEFAULT NULL; "
              "ALTER TABLE t ALTER COLUMN label SET DEFAULT 'later '' value'; "
              "ALTER TABLE t ALTER COLUMN raw SET DEFAULT X'41004200'; "
              "ALTER TABLE t ALTER COLUMN gate DROP DEFAULT; "
              "INSERT INTO t(k,gate) VALUES (9000,9)")
    run(root,*args,"-e",evolve)
    native("live",live,17)
    assert "tail_updates=0" in run(root,*args,"--paged","--scan-stats","-e","SELECT k FROM t WHERE k=9000").stderr
    sql = "SELECT k,n,label,raw,gate FROM t WHERE k IN (16,17,18,9000,9001,9002) ORDER BY k"
    initial = [
        (16,3,"old",b"A\x00",7),
        (17,17,"ID17",b"A\x00",7),
        (18,None,None,None,7),
        (9000,None,"later ' value",b"A\x00B\x00",9),
    ]
    with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as old:
        assert old.execute(sql) == initial
        serial = old.live_view_stats["serial"]
        ddl = old.execute("SHOW CREATE TABLE t")[0][1].lower()
        assert '"n" integer default null' in ddl and '"gate" integer not null' in ddl
        with dsadb.connect(live=str(live),paged_write=True,memory_limit=BUDGET) as writer:
            # Opening the paged writer after the default change needs
            # no compaction. Writable metadata alone did not set the
            # physical-layout guard.
            check_error(lambda:writer.execute("INSERT INTO t(k) VALUES(9001)"), "CONSTRAINT")
            writer.execute("BEGIN")
            writer.execute("INSERT INTO t(k,gate) VALUES(9001,10)")
            writer.execute("UPDATE t SET n=DEFAULT,label=DEFAULT,raw=DEFAULT WHERE k=16")
            assert writer.execute(sql)[0] == (16,None,"later ' value",b"A\x00B\x00",7)
            writer.execute("ROLLBACK")
            assert writer.execute(sql) == initial
            writer.execute("INSERT INTO t(k,gate) VALUES(9002,12)")
            assert writer.execute(sql)[-1] == (9002,None,"later ' value",b"A\x00B\x00",12)
            assert writer.memory_stats["peak"] <= BUDGET
        with dsadb.connect(live=str(live),reader=True,memory_limit=BUDGET) as new:
            assert new.live_view_stats["serial"] == serial+1
            assert new.execute(sql) == initial+[(9002,None,"later ' value",b"A\x00B\x00",12)]
            new.integrity_check()
        assert old.live_view_stats["serial"] == serial
        assert old.execute(sql) == initial
        assert old.memory_stats["peak"] <= BUDGET
    with dsadb.connect(live=str(live)) as resident:
        assert resident.execute(sql) == initial+[(9002,None,"later ' value",b"A\x00B\x00",12)]
        resident.integrity_check()


def semantic_damage(root):
    # Flip a semantic byte only after checkpointing disposable fixtures.
    # Recalculate the documented DSDL page CRC so these exercise record
    # validation, rather than only the checksum guard.
    def damaged_copy(live, needle, byte_in_needle, value):
        raw = bytearray((live/"dsadb.pages").read_bytes())
        assert raw.count(needle) == 1
        changed = raw.index(needle) + byte_in_needle
        start = (changed//4096)*4096
        end = start+4096
        assert raw[start:start+4] == b"DSDL"
        used = struct.unpack_from("<I",raw,start+12)[0]
        assert start+16 <= changed < start+16+used
        assert zlib.crc32(raw[start:end-4]) == struct.unpack_from("<I",raw,end-4)[0]
        raw[changed] = value
        struct.pack_into("<I",raw,end-4,zlib.crc32(raw[start:end-4]))
        bad = live.with_suffix(".corrupt")
        shutil.copytree(live,bad)
        (bad/"dsadb.pages").write_bytes(raw)
        members = ("dsadb.pages","dsadb.wal","dsadb.idx")
        before = {name:(bad/name).read_bytes() for name in members}
        for flags in ((),("--paged",),("--paged-write",)):
            result = run(root,"--database",bad,*flags,"-e","SELECT 123",fail="CORRUPT:")
            assert not result.stdout and "UNSUPPORTED" not in result.stderr
        assert before == {name:(bad/name).read_bytes() for name in members}

    live = root/"default-check.live"
    args = ("--database",live)
    run(root,*args,"--vacuum-indexed","-e","CREATE TABLE marker(k INT PRIMARY KEY, phase INT DEFAULT 3); "
                                         "INSERT INTO marker(k) VALUES(1)")
    run(root,*args,"-e","ALTER TABLE marker ALTER COLUMN phase SET DEFAULT 9; "
                       "INSERT INTO marker(k) VALUES(2); CHECKPOINT")
    # Tag 11, counted table and column names, SET DEFAULT (1), literal (0).
    needle = b"\x0b\x06marker\x05phase\x01\x00"
    damaged_copy(live,needle,len(needle)-1,3)
    run(root,*args,"--paged-write","-e","INSERT INTO marker(k) VALUES(3)")
    valid = run(root,*args,"--paged","-e","SELECT k,phase FROM marker ORDER BY k").stdout
    assert valid == "k\tphase\n1\t3\n2\t9\n3\t9\n"

    live = root/"layout-check.live"
    args = ("--database",live)
    run(root,*args,"--vacuum-indexed","-e","CREATE TABLE shape(k INT PRIMARY KEY,v INT)")
    run(root,*args,"-e","ALTER TABLE shape ADD COLUMN z INT DEFAULT 5; "
                       "INSERT INTO shape(k,v) VALUES(1,8); CHECKPOINT")
    # Tag 9, counted table name, add z. Mutating it to the existing k
    # creates an invalid width change without changing record size.
    needle = b"\x09\x05shape\x01z"
    damaged_copy(live,needle,len(needle)-1,ord("k"))
    valid = run(root,*args,"--paged","-e","SELECT ROW_ID(),k,v,z FROM shape").stdout
    assert valid.splitlines()[-1] == "1\t1\t8\t5"


with tempfile.TemporaryDirectory(prefix="dsadb-paged-layout-") as work:
    for mode in ("off","on"):
        expr_empty(Path(work),mode)
        literal_defaults(Path(work),mode)
    shape_boundaries(Path(work))
    semantic_damage(Path(work))
print("Paged layout: v1/v2 empty changes and literal defaults; stable IDs, pins, rollback and refusal")
