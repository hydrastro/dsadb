#!/usr/bin/env python3
"""Engine settings and what they switch.

SET, SET LOCAL, RESET, SHOW, SHOW ALL, current_setting, set_config, the C
API (db_set_setting, db_get_setting) and the CLI's --set read and change
the settings, with PostgreSQL's scoping: a rollback undoes SET, and SET
LOCAL lasts to the end of its transaction. Then what they change in a
live directory: commits with synchronous_commit off and on, small and
page-spanning ones, sequences, DDL, VACUUM and CHECKPOINT, with reopens
between, against a twin in memory taking the same statements; small
commits share pages, so the data file grows with the data; checkpoint_pages
bounds the log; a process killed with commits that synchronous_commit off
left unsynced reopens with every acknowledged commit; a 1.1 directory
(one segment a page) opens and takes packed commits.

Usage: settings.py DSADB_MODULE.so LIBDSADB.so DSADB_CLI
"""
import ctypes
import importlib.util
import os
import random
import signal
import subprocess
import sys
import tempfile
import time

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def fails(db, sql, sqlstate, dsadb):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        check(e.sqlstate, sqlstate, sql)
        return
    raise AssertionError("no error: " + sql)


def show(db, name):
    return db.execute("SHOW " + name)[0][0]


def scoping(dsadb):
    db = dsadb.connect()
    check(show(db, "synchronous_commit"), "on", "default")
    check(show(db, "checkpoint_pages"), "1024", "default")
    check(show(db, "paged_secondary"), "off", "version 1 indexes by default")
    check(show(db, "paged_bigint_keys"), "on", "BIGINT-keyed tables in wide indexes by default")
    check(show(db, "paged_secondary_types"), "on", "typed postings by default")
    check(show(db, "paged_text_postings"), "on", "lexeme postings by default")
    check(show(db, "paged_unique_probes"), "on", "UNIQUE checks through postings by default")
    check(show(db, "hybrid_point_step"), "cost", "point steps by cost by default")
    check(show(db, "paged_statement_rows"), "16384", "paged statements staged in batches by default")
    check(show(db, "paged_statement_batches"), "memory", "paged statements batched under memory pressure")
    check(show(db, "paged_tail_rows"), "0", "a quarter of the memory budget keeps the change tail")
    check(show(db, "copy_rows"), "16384", "COPY reads its file a piece at a time")
    check(show(db, "paged_runs"), "on", "paged writers write durable runs by default")
    check(show(db, "paged_run_rows"), "0", "a run once the tail would move to pages")
    check(show(db, "paged_run_limit"), "16", "runs a store keeps before they all merge")
    check(show(db, "paged_merge_pace"), "8", "a merge spread over commits")
    check(show(db, "paged_flush_background"), "on", "runs written by a child while the writer commits")
    check(show(db, "compaction_background"), "on", "automatic compactions in the background")
    check(show(db, "paged_wal_pages"), "0", "unlimited paged WAL by default")
    check(show(db, "wal_writer_delay"), "200ms", "default")
    check(db.execute("SHOW ALL")[0][:2], ("at_time_zone", "standard"), "SHOW ALL")
    check(len(db.execute("SHOW ALL")), 81, "SHOW ALL rows")
    check(show(db, "vector_index_scans"), "on", "HNSW indexes read by default")
    check(show(db, "hnsw_ef_search"), "40", "pgvector's ef_search")
    check(show(db, "language"), "sql", "statements are SQL by default")
    check(show(db, "mdx_column_names"), "caption", "MDX names columns by captions by default")
    check(show(db, "mdx_crossjoin_pruning"), "1024", "MDX prunes NON EMPTY crossjoins from 1024 tuples")
    check(show(db, "mdx_key_grouping"), "10000", "MDX groups by keys from 10,000 facts")
    check(show(db, "hybrid_probe_limit"), "16", "default point trial")
    check((show(db, "hybrid_candidates"), show(db, "hybrid_recheck_cost")), ("auto", "32"), "hybrid choice")
    for mode in ("range", "text", "intersect", "scan", "auto"):
        db.execute("SET hybrid_candidates = " + mode)
        check(show(db, "hybrid_candidates"), mode, "a forced candidate list")
    for bad in ("SET hybrid_candidates = both", "SET hybrid_recheck_cost = 0"):
        try:
            db.execute(bad)
            raise AssertionError(bad)
        except dsadb.Error:
            pass
    for limit in (0, 1, 16, 64, 128):
        db.execute(f"SET hybrid_probe_limit = {limit}")
        check(show(db, "hybrid_probe_limit"), str(limit), "point trial")
    for limit in (-1, 129):
        fails(db, f"SET hybrid_probe_limit = {limit}", "22023", dsadb)
    db.execute("RESET hybrid_probe_limit")
    check(show(db, "spatial_delta_limit"), "64", "default point change capacity")
    for limit in (0, 1, 512, 4096):
        db.execute(f"SET spatial_delta_limit = {limit}")
        check(show(db, "spatial_delta_limit"), str(limit), "point change capacity")
    for limit in (-1, 4097):
        fails(db, f"SET spatial_delta_limit = {limit}", "22023", dsadb)
    check(show(db, "spatial_delta_limit"), "4096", "rejected limits leave capacity intact")
    db.execute("RESET spatial_delta_limit")
    for value, text in (("off", "off"), ("'on'", "on"), ("false", "off"), ("1", "on"), ("no", "off"),
                        ("TRUE", "on"), ("\"off\"", "off")):
        db.execute("SET synchronous_commit = " + value)
        check(show(db, "synchronous_commit"), text, value)
    db.execute("SET synchronous_commit TO DEFAULT")
    check(show(db, "synchronous_commit"), "on", "DEFAULT")
    db.execute("SET checkpoint_pages = 64, wal_writer_delay TO '5'")
    check((show(db, "checkpoint_pages"), show(db, "wal_writer_delay")), ("64", "5ms"), "two at once")
    check(db.execute("SELECT current_setting('Checkpoint_Pages')"), [("64",)], "current_setting")
    check(db.execute("SHOW CHECKPOINT_PAGES"), [("64",)], "case")
    db.execute("RESET checkpoint_pages")
    check(show(db, "checkpoint_pages"), "1024", "RESET")
    db.execute("SET synchronous_commit = off")
    db.execute("RESET ALL")
    check((show(db, "synchronous_commit"), show(db, "wal_writer_delay")), ("on", "200ms"), "RESET ALL")
    # Transactions: a rollback undoes SET; SET LOCAL ends with the transaction.
    db.execute("BEGIN")
    db.execute("SET synchronous_commit = off")
    check(show(db, "synchronous_commit"), "off", "SET in a transaction")
    db.execute("ROLLBACK")
    check(show(db, "synchronous_commit"), "on", "rolled back SET")
    db.execute("BEGIN")
    db.execute("SET synchronous_commit = off")
    db.execute("COMMIT")
    check(show(db, "synchronous_commit"), "off", "committed SET")
    db.execute("BEGIN")
    db.execute("SET LOCAL synchronous_commit = on")
    check(show(db, "synchronous_commit"), "on", "SET LOCAL")
    db.execute("COMMIT")
    check(show(db, "synchronous_commit"), "off", "SET LOCAL ended")
    db.execute("SET LOCAL synchronous_commit = on")
    check(show(db, "synchronous_commit"), "off", "SET LOCAL outside a transaction")
    db.execute("BEGIN")
    db.execute("SET LOCAL checkpoint_pages = 9")
    db.execute("SET checkpoint_pages = 8")
    db.execute("SET LOCAL checkpoint_pages = 7")
    check(show(db, "checkpoint_pages"), "7", "LOCAL over SET")
    db.execute("COMMIT")
    check(show(db, "checkpoint_pages"), "8", "SET kept, LOCAL gone")
    db.execute("BEGIN")
    db.execute("SET checkpoint_pages = 3")
    db.execute("ROLLBACK")
    check(show(db, "checkpoint_pages"), "8", "rollback to the value before")
    # set_config: engine settings change; other names give their value back.
    check(db.execute("SELECT set_config('synchronous_commit', 'ON', false)"), [("on",)], "set_config")
    check(show(db, "synchronous_commit"), "on", "set_config applied")
    check(db.execute("SELECT set_config('search_path', 'public', false)"), [("public",)], "foreign name")
    db.execute("BEGIN")
    check(db.execute("SELECT set_config('wal_writer_delay', '50', true)"), [("50ms",)], "local set_config")
    check(show(db, "wal_writer_delay"), "50ms", "local set_config applied")
    db.execute("COMMIT")
    check(show(db, "wal_writer_delay"), "200ms", "local set_config ended")
    check(db.execute("SELECT current_setting('no_such', true)"), [(None,)], "missing_ok")
    check(db.execute("SELECT current_setting(name) FROM (VALUES ('checkpoint_pages')) AS v(name)"),
          [("8",)], "computed name")
    fails(db, "SELECT current_setting('no_such')", "42704", dsadb)
    fails(db, "SET synchronous_commit = maybe", "22023", dsadb)
    fails(db, "SET checkpoint_pages = 'many'", "22023", dsadb)
    fails(db, "SET checkpoint_pages = 99999999999", "22023", dsadb)
    fails(db, "SELECT set_config('checkpoint_pages', '-1', false)", "22023", dsadb)
    fails(db, "SHOW no_such_setting", "42601", dsadb)
    check(show(db, "checkpoint_pages"), "8", "failed SETs change nothing")
    # A prepared statement reads the setting when it runs.
    statement = "SELECT current_setting('checkpoint_pages')"
    check(db.execute(statement), [("8",)], "before")
    db.execute("SET checkpoint_pages = 12")
    check(db.execute(statement), [("12",)], "after")
    # statement_timeout cancels a statement that runs too long (57014);
    # the next one runs.
    check(show(db, "statement_timeout"), "0", "no timeout")
    db.execute("SET statement_timeout = 50")
    fails(db, "SELECT count(*) FROM generate_series(1, 300000000) AS g(x) WHERE x % 7 = 3", "57014", dsadb)
    check(db.execute("SELECT 1"), [(1,)], "after the timeout")
    db.execute("RESET statement_timeout")
    check(db.execute("SELECT count(*) FROM generate_series(1, 1000) AS g(x) WHERE x % 7 = 3"), [(143,)],
          "no timeout again")
    # Settings belong to the connection.
    other = dsadb.connect()
    check(show(other, "checkpoint_pages"), "1024", "per connection")
    other.close()
    db.close()


def c_api(library):
    lib = ctypes.CDLL(library)
    lib.db_open.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    lib.db_set_setting.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    lib.db_get_setting.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.db_close.argtypes = [ctypes.c_void_p]
    db = ctypes.c_void_p()
    check(lib.db_open(None, ctypes.byref(db)), 0, "db_open")
    out = ctypes.create_string_buffer(32)
    check(lib.db_get_setting(db, b"synchronous_commit", out, 32), 0, "get")
    check(out.value, b"on", "get value")
    check(lib.db_set_setting(db, b"synchronous_commit", b"off"), 0, "set")
    check(lib.db_get_setting(db, b"SYNCHRONOUS_COMMIT", out, 32), 0, "get again")
    check(out.value, b"off", "set value")
    check(lib.db_set_setting(db, b"checkpoint_pages", b" 77 "), 0, "spaces")
    check(lib.db_get_setting(db, b"checkpoint_pages", out, 32), 0, "get int")
    check(out.value, b"77", "int value")
    check(lib.db_set_setting(db, b"nope", b"1"), -7, "DB_NOT_FOUND")
    check(lib.db_set_setting(db, b"checkpoint_pages", b"x"), -6, "DB_RANGE")
    check(lib.db_get_setting(db, b"nope", out, 32), -7, "get unknown")
    check(lib.db_close(db), 0, "close")


def cli(program, directory):
    run = subprocess.run([program, "--database", directory, "--set", "synchronous_commit=off",
                          "--set", "checkpoint_pages=4", "-e",
                          "SHOW synchronous_commit; SHOW checkpoint_pages; "
                          "CREATE TABLE c (a INTEGER PRIMARY KEY); INSERT INTO c VALUES (1)"],
                         capture_output=True, text=True)
    check(run.returncode, 0, run.stderr)
    check(run.stdout.split()[:4], ["synchronous_commit", "off", "checkpoint_pages", "4"], "CLI --set")
    run = subprocess.run([program, "--set", "nope=1", "-e", "SELECT 1"], capture_output=True, text=True)
    check((run.returncode, "42704" in run.stderr), (1, True), "CLI unknown setting")
    run = subprocess.run([program, "--set", "synchronous_commit", "-e", "SELECT 1"], capture_output=True,
                         text=True)
    check(run.returncode, 1, "CLI --set needs name=value")


def file_size(directory, name):
    return os.path.getsize(os.path.join(directory, name))


class Workload:
    """The same statements on a live directory and on a twin in memory."""

    def __init__(self, dsadb, directory, rng):
        self.dsadb = dsadb
        self.directory = directory
        self.rng = rng
        self.live = dsadb.connect(live=directory)
        self.twin = dsadb.connect()
        self.next_id = 0
        self.tables = ["w0"]
        for db in (self.live, self.twin):
            db.execute("CREATE TABLE w0 (id INTEGER PRIMARY KEY, v TEXT, n INTEGER)")
            db.execute("CREATE SEQUENCE s")

    def both(self, sql, params=()):
        got = self.live.execute(sql, params)
        want = self.twin.execute(sql, params)
        check(got, want, sql)
        return got

    def step(self):
        rng = self.rng
        roll = rng.random()
        table = rng.choice(self.tables)
        if roll < 0.55:
            # Mostly small rows; some span several pages.
            size = rng.choice((1, 10, 40, 300, 3000, 9000)) if rng.random() < 0.2 else rng.randint(1, 60)
            self.next_id += 1
            self.both("INSERT INTO %s (id, v, n) VALUES (?, ?, ?)" % table,
                      (self.next_id, "x" * size, rng.randint(-5, 5)))
        elif roll < 0.65:
            self.both("UPDATE %s SET n = n + 1, v = v || 'u' WHERE id %% 7 = ?" % table, (rng.randint(0, 6),))
        elif roll < 0.72:
            self.both("DELETE FROM %s WHERE id %% 11 = ?" % table, (rng.randint(0, 10),))
        elif roll < 0.78:
            self.live.execute("SELECT nextval('s')")
            self.twin.execute("SELECT nextval('s')")
        elif roll < 0.82:
            ids = [self.next_id + k + 1 for k in range(rng.randint(2, 30))]
            self.next_id += len(ids)
            self.both("BEGIN")
            for i in ids:
                self.both("INSERT INTO %s (id, v, n) VALUES (?, ?, ?)" % table, (i, "t%d" % i, 0))
            self.both("COMMIT" if rng.random() < 0.8 else "ROLLBACK")
        elif roll < 0.84 and len(self.tables) < 6:
            name = "w%d" % len(self.tables)
            self.tables.append(name)
            self.both("CREATE TABLE %s (id INTEGER PRIMARY KEY, v TEXT, n INTEGER)" % name)
        elif roll < 0.86:
            self.both("ALTER TABLE %s ADD COLUMN IF NOT EXISTS extra INTEGER DEFAULT 3" % table)
        elif roll < 0.87:
            self.both("VACUUM")
        elif roll < 0.88:
            self.live.execute("CHECKPOINT")
        elif roll < 0.92:
            self.both("SET synchronous_commit = %s" % rng.choice(("on", "off")))
        elif roll < 0.94:
            self.both("SET checkpoint_pages = %d" % rng.choice((0, 2, 8, 64, 1024)))
        else:
            self.compare()

    def compare(self):
        for table in self.tables:
            sql = "SELECT * FROM %s ORDER BY id" % table
            check(self.live.execute(sql), self.twin.execute(sql), sql)
        check(self.live.execute("SELECT currval('s')") if self.has_sequence() else None,
              self.twin.execute("SELECT currval('s')") if self.has_sequence() else None, "sequence")

    def has_sequence(self):
        try:
            self.twin.execute("SELECT currval('s')")
            return True
        except self.dsadb.Error:
            return False

    def reopen(self):
        settings = [(name, show(self.live, name)) for name in ("synchronous_commit", "checkpoint_pages")]
        self.live.close()
        self.live = self.dsadb.connect(live=self.directory)
        for name, value in settings:
            self.live.execute("SET %s = %s" % (name, value))
        self.live.integrity_check()
        for table in self.tables:
            sql = "SELECT * FROM %s ORDER BY id" % table
            check(self.live.execute(sql), self.twin.execute(sql), "reopened " + sql)
        check(self.live.execute("SELECT nextval('s')"), self.twin.execute("SELECT nextval('s')"), "sequence")


def workloads(dsadb, root, rounds):
    for seed in range(rounds):
        rng = random.Random(seed)
        directory = os.path.join(root, "w%d" % seed)
        w = Workload(dsadb, directory, rng)
        for step in range(400):
            w.step()
            if rng.random() < 0.02:
                w.reopen()
        w.compare()
        w.reopen()
        w.live.close()
        w.twin.close()


def packing(dsadb, root):
    """Small commits share pages: the file grows with the data."""
    for mode in ("on", "off"):
        directory = os.path.join(root, "pack_" + mode)
        db = dsadb.connect(live=directory)
        db.execute("SET synchronous_commit = " + mode)
        db.execute("CREATE TABLE p (id INTEGER PRIMARY KEY, v TEXT)")
        for i in range(2000):
            db.execute("INSERT INTO p VALUES (?, ?)", (i, "row %d" % i))
        db.execute("CHECKPOINT")
        db.close()
        size = file_size(directory, "dsadb.pages")
        check(size < 200 * 1024, True, "2000 small commits take %d bytes" % size)
        db = dsadb.connect(live=directory)
        check(db.execute("SELECT count(*), sum(id) FROM p"), [(2000, 1999000)], "packed commits reopen")
        db.integrity_check()
        db.close()


def log_bound(dsadb, root):
    """checkpoint_pages bounds the log; 0 leaves it to CHECKPOINT. The
    log grows in runs of 256 pages (of 4096 bytes, 4128 when sealed)."""
    run = 256 * (4128 if os.environ.get("DSADB_TEST_KEY") else 4096)
    for pages, bounded in ((16, True), (0, False)):
        directory = os.path.join(root, "log_%d" % pages)
        db = dsadb.connect(live=directory)
        db.execute("SET checkpoint_pages = %d" % pages)
        db.execute("CREATE TABLE l (id INTEGER PRIMARY KEY, v TEXT)")
        for i in range(600):
            db.execute("INSERT INTO l VALUES (?, 'v')", (i,))
        log = file_size(directory, "dsadb.wal")
        check(log <= run, bounded, "log of %d bytes, checkpoint_pages %d" % (log, pages))
        db.execute("CHECKPOINT")
        check(file_size(directory, "dsadb.wal") <= run, True, "CHECKPOINT shrinks the log")
        db.close()
        db = dsadb.connect(live=directory)
        check(db.execute("SELECT count(*) FROM l"), [(600,)], "log_bound reopen")
        db.close()


CHILD = r"""
import importlib.util, sys
spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
db = dsadb.connect(live=sys.argv[2])
db.execute("SET synchronous_commit = off")
db.execute("SET wal_writer_delay = 0")
db.execute("SET checkpoint_pages = " + sys.argv[3])
i = 0
while True:
    db.execute("INSERT INTO k VALUES (?, ?)", (i, "v" * (i % 97)))
    sys.stdout.write("%d\n" % i)
    sys.stdout.flush()
    i += 1
"""


def killed(module_path, dsadb, root):
    """A killed process loses no acknowledged commit, synced or not."""
    rng = random.Random(7)
    for attempt in range(6):
        directory = os.path.join(root, "kill%d" % attempt)
        db = dsadb.connect(live=directory)
        db.execute("CREATE TABLE k (id INTEGER PRIMARY KEY, v TEXT)")
        db.close()
        child = subprocess.Popen([sys.executable, "-c", CHILD, module_path, directory,
                                  str(rng.choice((0, 4, 16, 1024)))],
                                 stdout=subprocess.PIPE, text=True)
        # Killed after a number of acknowledged commits, not after a time:
        # a slow machine (a loaded build sandbox, a disk whose syncs take
        # milliseconds) commits as many before the kill, which then lands
        # at a random point of the commits that follow.
        target = rng.randint(12, 80)
        acknowledged = -1
        deadline = time.time() + 300
        while acknowledged < target and time.time() < deadline:
            line = child.stdout.readline()
            if not line:
                break
            acknowledged = int(line)
        time.sleep(rng.uniform(0, 0.02))
        os.kill(child.pid, signal.SIGKILL)
        child.wait()
        for line in child.stdout:
            acknowledged = int(line)
        child.stdout.close()
        check(acknowledged > 10, True, "the child committed")
        db = dsadb.connect(live=directory)
        db.integrity_check()
        count, top = db.execute("SELECT count(*), max(id) FROM k")[0]
        # Every acknowledged commit is there, and the one in flight may be.
        check(count == top + 1 and acknowledged <= top <= acknowledged + 1, True,
              ("killed", acknowledged, count, top))
        check(db.execute("SELECT count(*) FROM k WHERE length(v) <> id % 97"), [(0,)], "rows intact")
        db.execute("INSERT INTO k VALUES (-1, 'after')")
        db.close()


def older_format(dsadb, root, old_module):
    """A directory a 1.1 build wrote (one segment a page) takes packed commits."""
    if not old_module:
        return
    directory = os.path.join(root, "old")
    script = ("import importlib.util, sys\n"
              "spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])\n"
              "old = importlib.util.module_from_spec(spec)\n"
              "spec.loader.exec_module(old)\n"
              "db = old.connect(live=sys.argv[2])\n"
              "db.execute('CREATE TABLE o (id INTEGER PRIMARY KEY, v TEXT)')\n"
              "for i in range(50):\n"
              "    db.execute('INSERT INTO o VALUES (?, ?)', (i, 'o%d' % i))\n"
              "db.close()\n")
    subprocess.run([sys.executable, "-c", script, old_module, directory], check=True)
    db = dsadb.connect(live=directory)
    for i in range(50, 300):
        db.execute("INSERT INTO o VALUES (?, ?)", (i, "o%d" % i))
    db.close()
    db = dsadb.connect(live=directory)
    check(db.execute("SELECT count(*), sum(id) FROM o"), [(300, 44850)], "older format extended")
    db.integrity_check()
    db.close()


def store_size(directory):
    """The size of the store's data file, of the generation it is in (a
    background compaction makes the next: dsadb.pages.N)."""
    try:
        with open(os.path.join(directory, "dsadb.generation")) as f:
            name = "dsadb.pages.%d" % int(f.read())
    except FileNotFoundError:
        name = "dsadb.pages"
    return os.path.getsize(os.path.join(directory, name))


def compaction(dsadb, root):
    """compact_ratio: a live store whose log outgrows its rows is rewritten
    after a commit (in the background), and opens with the same rows."""
    directory = os.path.join(root, "compact")
    db = dsadb.connect(live=directory)
    check(db.execute("SHOW compact_ratio"), [("2",)], "compact_ratio default")
    db.execute("SET compact_ratio = 1")
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, v INTEGER)")
    db.executemany("INSERT INTO c VALUES (?, 0)", [(i,) for i in range(1000)])
    sizes = []
    for _ in range(90):
        db.execute("BEGIN")
        db.executemany("UPDATE c SET v = v + 1 WHERE id = ?", [(i,) for i in range(1000)])
        db.execute("COMMIT")
        sizes.append(store_size(directory))
    check(any(b < a for a, b in zip(sizes, sizes[1:])), True, "the store was rewritten")
    check(sizes[-1] < max(sizes), True, ("the store stays small", sizes[-1], max(sizes)))
    db.close()
    db = dsadb.connect(live=directory)
    check(db.execute("SELECT count(*), sum(v) FROM c"), [(1000, 90000)], "the rows after reopening")
    db.integrity_check()
    # 0: only VACUUM rewrites it.
    db.execute("SET compact_ratio = 0")
    sizes = [store_size(directory)]
    for _ in range(80):
        db.execute("BEGIN")
        db.executemany("UPDATE c SET v = v - 1 WHERE id = ?", [(i,) for i in range(1000)])
        db.execute("COMMIT")
        sizes.append(store_size(directory))
    check(all(b >= a for a, b in zip(sizes, sizes[1:])), True, "no rewrite at 0")
    db.close()


def time_units(dsadb):
    """Times take and show PostgreSQL's units: a number of milliseconds,
    or a number (a fraction allowed) with us, ms, s, min, h or d, rounded
    to the nearest millisecond, half to even; SHOW gives the largest unit
    the value is a whole number of, pg_settings the milliseconds and 'ms'."""
    db = dsadb.connect()
    for given, shown in (("0", "0"), ("200", "200ms"), ("5000", "5s"), ("1500", "1500ms"), ("60000", "1min"),
                         ("3600000", "1h"), ("'1.5s'", "1500ms"), ("'500us'", "0"), ("'1500us'", "2ms"),
                         ("'2.6ms'", "3ms"), ("'5 ms'", "5ms"), ("'2min'", "2min"), ("'1d'", "1d")):
        db.execute("SET lock_timeout = " + given)
        check(show(db, "lock_timeout"), shown, ("lock_timeout", given))
    check(db.execute("SELECT setting, unit, vartype FROM pg_settings WHERE name = 'lock_timeout'"),
          [("86400000", "ms", "integer")], "pg_settings: milliseconds and the unit")
    for bad in ("'5MS'", "'abc'", "'-5'", "'1y'", "'2d'"):
        fails(db, "SET lock_timeout = " + bad, "22023", dsadb)
    db.execute("SET statement_timeout = '90s'")
    check(show(db, "statement_timeout"), "90s", "statement_timeout")
    check(db.execute("SELECT current_setting('statement_timeout')"), [("90s",)], "current_setting")
    db.execute("SET log_min_duration_statement = -1")
    check(show(db, "log_min_duration_statement"), "-1", "a negative time is bare")
    db.execute("SET log_min_duration_statement = '250ms'")
    check(show(db, "log_min_duration_statement"), "250ms", "log_min_duration_statement")
    db.execute("SET wal_writer_delay = '1s'")
    check(show(db, "wal_writer_delay"), "1s", "wal_writer_delay")
    db.close()


def null_order(dsadb):
    """default_null_order (DuckDB's names) places NULLs for a sort key
    without NULLS FIRST or LAST: ORDER BY, windows and ordered aggregates,
    in statements prepared after the SET. A library starts SQLite's way."""
    db = dsadb.connect()
    db.execute("CREATE TABLE n (id INTEGER, s TEXT)")
    db.execute("INSERT INTO n VALUES (1, NULL), (2, 'b'), (3, 'a')")
    check(show(db, "default_null_order"), "nulls_first_on_asc_last_on_desc", "a library sorts NULLs low")
    for mode, asc, desc in (("nulls_first_on_asc_last_on_desc", [1, 3, 2], [2, 3, 1]),
                            ("nulls_last_on_asc_first_on_desc", [3, 2, 1], [1, 2, 3]),
                            ("nulls_first", [1, 3, 2], [1, 2, 3]), ("nulls_last", [3, 2, 1], [2, 3, 1])):
        db.execute("SET default_null_order = " + mode)
        check([r[0] for r in db.execute("SELECT id FROM n ORDER BY s")], asc, (mode, "ascending"))
        check([r[0] for r in db.execute("SELECT id FROM n ORDER BY s DESC")], desc, (mode, "descending"))
        check(db.execute("SELECT string_agg(id::text, ',' ORDER BY s) FROM n"), [(",".join(map(str, asc)),)],
              (mode, "an ordered aggregate"))
        check([r[1] for r in db.execute("SELECT id, row_number() OVER (ORDER BY s DESC) FROM n ORDER BY id")],
              [desc.index(i) + 1 for i in (1, 2, 3)], (mode, "a window"))
        check([r[0] for r in db.execute("SELECT id FROM n ORDER BY s NULLS FIRST")], [1, 3, 2], (mode, "written"))
    db.execute("BEGIN")
    db.execute("SET LOCAL default_null_order = nulls_first_on_asc_last_on_desc")
    check([r[0] for r in db.execute("SELECT id FROM n ORDER BY s")], [1, 3, 2], "SET LOCAL")
    db.execute("COMMIT")
    check([r[0] for r in db.execute("SELECT id FROM n ORDER BY s")], [3, 2, 1], "SET LOCAL ends with its transaction")
    fails(db, "SET default_null_order = sideways", "22023", dsadb)
    db.close()


def main():
    module_path, library, program = sys.argv[1], sys.argv[2], sys.argv[3]
    old_module = os.environ.get("DSADB_OLD_MODULE")
    rounds = int(os.environ.get("DSADB_SETTINGS_ROUNDS", "6"))
    dsadb = load(module_path)
    scoping(dsadb)
    time_units(dsadb)
    null_order(dsadb)
    c_api(library)
    with tempfile.TemporaryDirectory() as root:
        cli(program, os.path.join(root, "cli"))
        packing(dsadb, root)
        log_bound(dsadb, root)
        compaction(dsadb, root)
        killed(module_path, dsadb, root)
        workloads(dsadb, root, rounds)
        older_format(dsadb, root, old_module)
    print("settings: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
