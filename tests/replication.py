"""The change stream (stream.c): replicas and point-in-time recovery, in
one process through the C API.

Random rounds: a primary in a live directory runs random statements
(inserts, updates and deletes of random rows, in autocommit and in blocks
committed or rolled back, savepoints rolled back to; CREATE, DROP, RENAME
and ALTER of tables and columns, indexes, unique constraints, TRUNCATE,
sequences and their values, roles and grants, VACUUM), archiving into a
directory. Its change stream's records are applied, in batches, to a
replica in another live directory (a standby: its own writes fail with
25006). After every batch the two must hold the same rows in every table,
the same columns and the same serial; now and then both are closed and
opened again, which must change nothing. A base backup taken in the middle
of the round is then brought forward by the archive to random serials and
to random times (the times records were committed), and must hold exactly
what the primary held then. Last, the archive refuses another history and
a database behind it.

Usage: replication.py LIBDSADB.so [rounds] [seed]
"""
import ctypes
import os
import random
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, str(got)[:300], str(want)[:300]))


class Record(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("serial", ctypes.c_ulong), ("seconds", ctypes.c_ulong),
                ("micros", ctypes.c_ulong), ("bytes", ctypes.c_void_p), ("size", ctypes.c_size_t)]


STREAM_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(Record))


def bind(lib):
    vp = ctypes.c_void_p
    for name, args, res in (
            ("db_open_paged_writer", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_set_paged_write_memory", [vp, ctypes.c_size_t], ctypes.c_int),
            ("db_compact_paged", [vp, ctypes.c_char_p, ctypes.c_char_p, vp], ctypes.c_int),
            ("db_set_change_stream", [vp, STREAM_FN, vp], ctypes.c_int),
            ("db_stream_apply", [vp, ctypes.POINTER(Record)], ctypes.c_int),
            ("db_stream_serial", [vp], ctypes.c_ulong),
            ("db_set_archive", [vp, ctypes.c_char_p], ctypes.c_int),
            ("db_backup", [vp, ctypes.c_char_p], ctypes.c_int),
            ("db_recover", [vp, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_ulong, ctypes.c_int,
                            ctypes.POINTER(ctypes.c_ulong)], ctypes.c_int),
            ("db_set_standby", [vp, ctypes.c_int], None),
            ("db_store_instance", [vp], ctypes.c_char_p),
            ("db_identity_renew", [vp], ctypes.c_int),
            ("db_identity_history", [vp], ctypes.c_char_p),
            ("db_history_find", [ctypes.c_char_p,ctypes.c_char_p,ctypes.POINTER(ctypes.c_ulong)], ctypes.c_int),
            ("db_identity", [vp], ctypes.c_char_p)):
        f = getattr(lib, name)
        f.argtypes = args
        f.restype = res


class Primary:
    """A live database whose change stream is kept, in order."""

    def __init__(self, engine, path, archive):
        self.engine, self.path, self.archive = engine, path, archive
        self.records = []
        self.callback = STREAM_FN(self.on_record)
        self.open()

    def on_record(self, user, rp):
        r = rp.contents
        data = ctypes.string_at(r.bytes, r.size) if r.size else b""
        self.records.append((r.kind, r.serial, r.seconds, r.micros, data))

    def open(self):
        self.db = Database(self.engine, self.path)
        lib = self.engine.lib
        lib.db_set_change_stream(self.db.handle, self.callback, None)
        check(lib.db_set_archive(self.db.handle, self.archive.encode()), 0, "archive opens")

    def serial(self):
        return self.engine.lib.db_stream_serial(self.db.handle)

    def close(self):
        self.db.close()


def apply(engine, db, records):
    lib = engine.lib
    for kind, serial, seconds, micros, data in records:
        buf = ctypes.create_string_buffer(data, len(data)) if data else None
        rec = Record(kind, serial, seconds, micros, ctypes.cast(buf, ctypes.c_void_p) if buf else None, len(data))
        status = lib.db_stream_apply(db.handle, ctypes.byref(rec))
        if status != 0:
            raise AssertionError(("apply", chr(kind), serial, db.failure()))


def contents(db):
    tables = [r[0] for r in db.run("SELECT table_name FROM information_schema.tables WHERE table_schema = 'public' "
                                   "ORDER BY table_name")]
    out = {}
    for t in tables:
        columns = db.run("SELECT column_name, data_type FROM information_schema.columns WHERE table_name = '%s' "
                         "ORDER BY ordinal_position" % t)
        rows = sorted(db.run('SELECT * FROM "%s"' % t), key=repr)
        out[t] = (columns, rows)
    return out


class Workload:
    def __init__(self, rng):
        self.rng = rng
        self.tables = {}          # name -> list of column names (id first)
        self.serial_tables = 0
        self.sequences = []
        self.roles = 0

    def statement(self):
        rng = self.rng
        if not self.tables or rng.random() < 0.04:
            name = "t%d" % self.serial_tables
            self.serial_tables += 1
            self.tables[name] = ["id", "a", "b"]
            return "CREATE TABLE %s (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)" % name
        name = rng.choice(sorted(self.tables))
        cols = self.tables[name]
        r = rng.random()
        if r < 0.28:
            values = ", ".join("(%d, %d, 'x%d')" % (k, rng.randrange(100), rng.randrange(1000))
                               for k in rng.sample(range(1, 400), rng.randrange(1, 6)))
            return "INSERT INTO %s (id, a, b) VALUES %s ON CONFLICT (id) DO NOTHING" % (name, values)
        if r < 0.45:
            return "UPDATE %s SET a = a + %d WHERE id %% %d = %d" % (name, rng.randrange(1, 9), rng.randrange(2, 7),
                                                                      rng.randrange(2))
        if r < 0.55:
            return "DELETE FROM %s WHERE id %% %d = %d" % (name, rng.randrange(3, 11), rng.randrange(3))
        if r < 0.6 and len(cols) < 6:
            col = "c%d" % rng.randrange(1000)
            if col in cols:
                return "SELECT 1"
            cols.append(col)
            return "ALTER TABLE %s ADD COLUMN %s INTEGER DEFAULT %d" % (name, col, rng.randrange(9))
        if r < 0.63 and len(cols) > 3:
            col = cols.pop()
            return "ALTER TABLE %s DROP COLUMN %s" % (name, col)
        if r < 0.66 and len(cols) > 3:
            old = cols[-1]
            new = "r%d" % rng.randrange(1000)
            if new in cols:
                return "SELECT 1"
            cols[-1] = new
            return "ALTER TABLE %s RENAME COLUMN %s TO %s" % (name, old, new)
        if r < 0.68:
            new = "t%d" % self.serial_tables
            self.serial_tables += 1
            self.tables[new] = self.tables.pop(name)
            return "ALTER TABLE %s RENAME TO %s" % (name, new)
        if r < 0.7 and len(self.tables) > 1:
            del self.tables[name]
            return "DROP TABLE %s" % name
        if r < 0.73:
            return "CREATE INDEX IF NOT EXISTS %s_a ON %s (a)" % (name, name)
        if r < 0.75:
            return "TRUNCATE %s" % name
        if r < 0.79:
            if not self.sequences or rng.random() < 0.3:
                seq = "s%d" % len(self.sequences)
                self.sequences.append(seq)
                return "CREATE SEQUENCE %s" % seq
            return "SELECT nextval('%s')" % rng.choice(self.sequences)
        if r < 0.81:
            self.roles += 1
            return "CREATE ROLE reader%d" % self.roles
        if r < 0.83 and self.roles:
            return "GRANT SELECT ON %s TO reader%d" % (name, rng.randrange(1, self.roles + 1))
        if r < 0.86:
            return "VACUUM"
        return "UPDATE %s SET b = b || 'y' WHERE id < %d" % (name, rng.randrange(50, 400))


def run_round(engine, rng, seed):
    lib = engine.lib
    root = tempfile.mkdtemp(prefix="dsadb-repl-")
    try:
        archive = os.path.join(root, "archive")
        primary = Primary(engine, os.path.join(root, "primary"), archive)
        replica = Database(engine, os.path.join(root, "replica"))
        lib.db_set_standby(replica.handle, 1)
        work = Workload(rng)
        states = {}
        backup_serial = None
        steps = rng.randrange(80, 160)
        for step in range(steps):
            db = primary.db
            if rng.random() < 0.15:
                # A block: committed or rolled back, with a savepoint.
                db.run("BEGIN")
                saved = False
                for k in range(rng.randrange(1, 5)):
                    sql = work.statement()
                    if sql == "VACUUM" or sql.startswith("CREATE ROLE") or sql.startswith("GRANT"):
                        continue
                    if k == 1:
                        db.run("SAVEPOINT p")
                        saved = True
                    try:
                        db.run(sql)
                    except Failure:
                        pass
                    if k == 2 and saved and rng.random() < 0.5:
                        db.run("ROLLBACK TO SAVEPOINT p")
                if rng.random() < 0.7:
                    db.run("COMMIT")
                else:
                    db.run("ROLLBACK")
                    # The workload's own view of the schema follows the database.
                    work.tables = {t: [c[0] for c in columns] for t, (columns, rows) in contents(db).items()}
            else:
                try:
                    db.run(work.statement())
                except Failure:
                    work.tables = {t: [c[0] for c in columns] for t, (columns, rows) in contents(db).items()}
            states[primary.serial()] = (primary.records[-1][2:4] if primary.records else None, contents(db))
            if step == steps // 3:
                check(lib.db_backup(db.handle, os.path.join(root, "backup").encode()), 0, "a base backup")
                backup_serial = primary.serial()
            if rng.random() < 0.3:
                apply(engine, replica, primary.records)
                primary.records = []
                check(lib.db_stream_serial(replica.handle), primary.serial(), "the replica's serial")
                check(contents(replica), contents(db), ("the replica's rows", seed, step))
                names = sorted(contents(replica))
                if names:
                    try:
                        replica.run("INSERT INTO %s (id) VALUES (999999)" % names[0])
                        check("written", "refused", "a standby's write")
                    except Failure as f:
                        check(f.state, "25006", "a standby refuses writes")
            if rng.random() < 0.04:
                primary.close()
                replica.close()
                primary.open()
                replica = Database(engine, os.path.join(root, "replica"))
                lib.db_set_standby(replica.handle, 1)
                apply(engine, replica, primary.records)
                primary.records = []
                check(contents(replica), contents(primary.db), "reopened: the same rows")
        apply(engine, replica, primary.records)
        primary.records = []
        check(contents(replica), contents(primary.db), "the replica at the end")
        final = primary.serial()
        identity = lib.db_identity(primary.db.handle)
        primary.close()
        replica.close()
        # Closing may log the sequences' state: the archive's last record.
        last_archived = max([final] + [r[1] for r in primary.records])
        # Point-in-time recovery: the backup brought forward to serials and times.
        targets = sorted(rng.sample([s for s in states if s >= backup_serial], min(6, len(states))))
        restored = 0
        for target in targets:
            path = os.path.join(root, "restore%d" % target)
            shutil.copytree(os.path.join(root, "backup"), path)
            db = Database(engine, path)
            applied = ctypes.c_ulong()
            use_time = rng.random() < 0.5 and states[target][0] is not None
            when = None
            if use_time:
                seconds, micros = states[target][0]
                import datetime
                when = (datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc) +
                        datetime.timedelta(seconds=seconds, microseconds=micros)).isoformat()
                # Records sharing the target's instant are taken too.
                same = [s for s in states if s > target and states[s][0] == states[target][0]]
                if same:
                    target = max(same)
            status = lib.db_recover(db.handle, archive.encode(), when.encode() if when else None,
                                    0 if use_time else target, 1, ctypes.byref(applied))
            check(status, 0, ("recovery", target, use_time))
            check(contents(db), states[target][1], ("restored", target, "time" if use_time else "serial", seed))
            # Short of the archive's end: a history of its own.
            check(lib.db_identity(db.handle) != identity, target < last_archived, ("a new history", target, final))
            db.close()
            restored += 1
        # Another history archives beside this one, in a directory of its own.
        other = Database(engine, os.path.join(root, "other"))
        other.run("CREATE TABLE z (id INTEGER PRIMARY KEY)")
        check(lib.db_set_archive(other.handle, archive.encode()), 0, "another history archives beside")
        check(os.path.isdir(os.path.join(archive, lib.db_identity(other.handle).decode())), True,
              "in a directory of its own")
        other.close()
        behind = os.path.join(root, "behind")
        shutil.copytree(os.path.join(root, "backup"), behind)
        db = Database(engine, behind)
        if final > backup_serial:
            check(lib.db_set_archive(db.handle, archive.encode()) != 0, True, "a database behind the archive refused")
        db.close()
        return restored
    finally:
        shutil.rmtree(root, ignore_errors=True)


def paged_history(engine):
    """Replay a spilled segment, a compact marker and edits using the new slots."""
    lib = engine.lib

    class Writer(Database):
        def __init__(self, path, archive):
            self.e = engine
            self.handle = ctypes.c_void_p()
            check(lib.db_open_paged_writer(None, path.encode(), ctypes.byref(self.handle)), 0, "paged open")
            check(lib.db_set_paged_write_memory(self.handle, 0), 0, "force spill")
            check(lib.db_set_archive(self.handle, archive.encode()), 0, "resume archive")

    with tempfile.TemporaryDirectory() as root:
        path, replica, archive = [os.path.join(root, x) for x in ("primary", "replica", "archive")]
        db = Database(engine, path)
        db.run("CREATE TABLE t(k INT PRIMARY KEY, label TEXT)")
        db.run("INSERT INTO t VALUES (1,'one'),(2,'two'),(3,'three')")
        db.run("VACUUM (INDEXED)")
        check(lib.db_backup(db.handle, replica.encode()), 0, "backup before paged writes")
        identity = lib.db_identity(db.handle)
        serial = lib.db_stream_serial(db.handle)
        db.close()
        db = Writer(path, archive)
        db.run("BEGIN")
        db.run("DELETE FROM t WHERE k=1")
        db.run("INSERT INTO t VALUES(4,'four')")
        db.run("SAVEPOINT a")
        db.run("UPDATE t SET label='discarded'")
        db.run("ROLLBACK TO a")
        db.run("UPDATE t SET label='" + "w"*9000 + "' WHERE k=2")
        db.run("COMMIT")
        db.run("BEGIN")
        db.run("DELETE FROM t")
        db.run("ROLLBACK")
        check(lib.db_stream_serial(db.handle), serial+1, "one private transaction")
        db.close()
        check(lib.db_compact_paged(None, path.encode(), archive.encode(), None), 0, "archive compact marker")
        db = Writer(path, archive)
        db.run("UPDATE t SET k=8 WHERE k=3")
        query = "SELECT CAST(ROW_ID() AS INT),k,label FROM t ORDER BY k"
        expected = [(2,2,"w"*9000),(4,4,"four"),(3,8,"three")]
        check(db.run(query), expected, "compacted paged primary")
        check(lib.db_stream_serial(db.handle), serial+3, "new generation and next write")
        check(lib.db_identity(db.handle), identity, "history identity")
        db.close()
        db = Database(engine, replica)
        applied = ctypes.c_ulong()
        check(lib.db_recover(db.handle, archive.encode(), None, 0, 1, ctypes.byref(applied)), 0, "archive restore")
        check(applied.value, 3, "restored spill, compaction and update")
        check(db.run(query), expected, "restored primary")
        check(lib.db_stream_serial(db.handle), serial+3, "restored serial")
        db.check()
        db.close()


def history_boundaries(engine):
    """A base backup shares a history, a promoted copy forks at a known serial."""
    lib = engine.lib
    with tempfile.TemporaryDirectory() as root:
        path = os.path.join(root, 'source')
        replica = os.path.join(root, 'branch')
        source = Database(engine,path)
        source.run("CREATE TABLE t(k INT PRIMARY KEY)")
        source.run("INSERT INTO t VALUES (1),(2),(3)")
        identity = lib.db_identity(source.handle)
        instance = lib.db_store_instance(source.handle)
        check(len(identity),16,'history identifier')
        check(len(instance),16,'store instance')
        serial = lib.db_stream_serial(source.handle)
        counter = "SELECT CAST(xact_commit AS INTEGER) FROM pg_stat_database"
        before = source.run(counter)[0][0]
        check(source.run(counter)[0][0] > before,True,'read-only work changes the commit counter')
        check(lib.db_stream_serial(source.handle),serial,'reads produce no stream record')
        source.run("BEGIN")
        source.run("INSERT INTO t VALUES (4)")
        source.run("ROLLBACK")
        check(lib.db_stream_serial(source.handle),serial,'rollback')
        source.run("CHECKPOINT")
        check(lib.db_stream_serial(source.handle),serial,'checkpoint')
        check(lib.db_backup(source.handle,replica.encode()),0,'base backup')
        branch = Database(engine,replica)
        check(lib.db_identity(branch.handle),identity,'copy shares history')
        check(lib.db_stream_serial(branch.handle),serial,'copy position')
        check(lib.db_store_instance(branch.handle) != instance,True,'copy owns different pages')
        check(lib.db_identity_renew(branch.handle),0,'promotion')
        promoted = lib.db_identity(branch.handle)
        check(promoted != identity,True,'new history')
        fork = ctypes.c_ulong()
        check(lib.db_history_find(lib.db_identity_history(branch.handle),identity,ctypes.byref(fork)),1,'ancestor')
        check(fork.value,serial,'last shared serial')
        source.run("INSERT INTO t VALUES(41)")
        branch.run("INSERT INTO t VALUES(42)")
        check(lib.db_stream_serial(source.handle),lib.db_stream_serial(branch.handle),'same position across forks')
        source.run("DELETE FROM t WHERE k=2")
        source.run("VACUUM")
        check(lib.db_store_instance(source.handle) != instance,True,'compaction rewrites the physical instance')
        check(lib.db_identity(source.handle),identity,'compaction retains history')
        source.close()
        branch.close()
        for directory,history,last in ((path,identity,41),(replica,promoted,42)):
            db = Database(engine,directory)
            check(lib.db_identity(db.handle),history,'history after reopen')
            check(db.run(counter)[0][0],0,'commit counter resets after reopen')
            check(db.run("SELECT k FROM t WHERE ROW_ID()=4"),[(last,)],'same row number on different branches')
            if directory == replica:
                check(lib.db_history_find(lib.db_identity_history(db.handle),identity,ctypes.byref(fork)),1,
                      'ancestor after reopen')
                check(fork.value,serial,'durable branch point')
            db.check()
            db.close()


def main():
    engine = Engine(sys.argv[1])
    bind(engine.lib)
    history_boundaries(engine)
    paged_history(engine)
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 7
    rng = random.Random(seed)
    restored = 0
    for r in range(rounds):
        restored += run_round(engine, rng, (seed, r))
    print("replication: %d checks passed (%d rounds, %d point-in-time recoveries)" % (CHECKS[0], rounds, restored))


if __name__ == "__main__":
    main()
