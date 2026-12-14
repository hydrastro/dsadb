"""SERIALIZABLE beside other sessions: serializable snapshot isolation (ssi.c).

Fixed cases first: write skew (the on-call doctors) fails exactly one of
its two transactions, the second to commit, while REPEATABLE READ lets
both commit; transactions on different keys (primary, unique and index
keys) both commit; the read-only anomaly (Fekete, O'Neil and O'Neil's
deposit, withdrawal and report) fails the withdrawal; a reader of what a
committed pivot wrote is doomed; phantoms (inserts into a predicate
another read) count as writes of what was read; a rolled back
transaction's edges go with it; max_pred_locks_per_relation turns many
keys into the table; an autocommit statement under
default_transaction_isolation = serializable takes part;
serializable_isolation = exclusive keeps the database instead; SET
TRANSACTION ISOLATION LEVEL after a query fails (25001); SHOW
TRANSACTION ISOLATION LEVEL and the settings report what is in force.

Then random rounds: sessions run SERIALIZABLE transactions (and
autocommit statements) of point reads, IN lists, index reads, range
reads, scans and updates over fixed rows, each update writing a new version number.
From what the committed transactions read and wrote, the dependency
graph (write-write along each row's versions in commit order,
write-read, read-write antidependencies to the next version) must have
no cycle: the committed transactions are conflict serializable. The
rounds vary max_pred_locks_per_relation and predicate_lock_map.

Usage: serializable.py LIBDSADB.so [rounds] [seed]
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


class Runner:
    def __init__(self, db):
        self.db = db
        self.names = {}

    def session(self, name):
        s = self.db.session()
        self.names[s.value] = name
        return s

    def q(self, s, sql):
        self.db.use(s)
        return self.db.run(sql)

    def fails(self, s, sql, state):
        try:
            self.q(s, sql)
        except Failure as f:
            check(f.state, state, sql)
            return self.names.get(f.holder)
        raise AssertionError(("succeeded", sql))

    def outcome(self, s, sql):
        try:
            self.q(s, sql)
            return "ok"
        except Failure as f:
            return f.state


def write_skew(r, a, b, level):
    r.q(a, "UPDATE doctors SET on_call = TRUE")
    r.q(a, "BEGIN ISOLATION LEVEL " + level)
    r.q(b, "BEGIN ISOLATION LEVEL " + level)
    check(r.q(a, "SELECT count(*) FROM doctors WHERE on_call"), [(2,)], "a sees two on call")
    check(r.q(b, "SELECT count(*) FROM doctors WHERE on_call"), [(2,)], "b sees two on call")
    r.q(a, "UPDATE doctors SET on_call = FALSE WHERE id = 1")
    r.q(b, "UPDATE doctors SET on_call = FALSE WHERE id = 2")
    first = r.outcome(a, "COMMIT")
    second = r.outcome(b, "COMMIT")
    if second != "ok":
        r.q(b, "ROLLBACK") if r.outcome(b, "ROLLBACK") == "ok" else None
    return first, second, r.q(a, "SELECT count(*) FROM doctors WHERE on_call")[0][0]


def fixed(engine):
    db = Database(engine)
    r = Runner(db)
    db.run("CREATE TABLE doctors (id INTEGER PRIMARY KEY, on_call BOOLEAN NOT NULL)")
    db.run("INSERT INTO doctors VALUES (1, TRUE), (2, TRUE)")
    a, b, c = r.session("a"), r.session("b"), r.session("c")
    check(r.q(a, "SHOW TRANSACTION ISOLATION LEVEL"), [("read committed",)], "the default level")
    # Write skew: SERIALIZABLE fails the second to commit; REPEATABLE READ lets both.
    check(write_skew(r, a, b, "SERIALIZABLE"), ("ok", "40001", 1), "write skew prevented")
    check(write_skew(r, a, b, "REPEATABLE READ"), ("ok", "ok", 0), "write skew under snapshot isolation")
    # Different keys: both commit.
    db.use(None)
    db.run("CREATE TABLE acct (id INTEGER PRIMARY KEY, email TEXT UNIQUE, grp INTEGER, v INTEGER NOT NULL)")
    db.run("CREATE INDEX acct_grp ON acct (grp)")
    db.run("INSERT INTO acct SELECT x, 'u' || x, x % 3, 100 FROM generate_series(1, 30) AS g(x)")
    for read_a, read_b in (("id = 1", "id = 2"), ("email = 'u4'", "email = 'u5'"), ("grp = 1", "grp = 2"),
                           ("id IN (10, 11)", "id IN (12, 13)")):
        r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        ia = r.q(a, "SELECT min(id) FROM acct WHERE " + read_a)[0][0]
        ib = r.q(b, "SELECT min(id) FROM acct WHERE " + read_b)[0][0]
        r.q(a, "UPDATE acct SET v = v - 1 WHERE id = %d" % ia)
        r.q(b, "UPDATE acct SET v = v - 1 WHERE id = %d" % ib)
        check((r.outcome(a, "COMMIT"), r.outcome(b, "COMMIT")), ("ok", "ok"), "different keys: " + read_a)
    # The same keys crosswise: one fails, by every kind of key.
    for read_a, read_b, wa, wb in (("id = 1", "id = 2", 2, 1), ("email = 'u4'", "email = 'u5'", 5, 4),
                                   ("grp = 1", "grp = 2", 2, 1), ("id IN (14, 15)", "id IN (16, 17)", 16, 15)):
        r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        r.q(a, "SELECT sum(v) FROM acct WHERE " + read_a)
        r.q(b, "SELECT sum(v) FROM acct WHERE " + read_b)
        r.q(a, "UPDATE acct SET v = v + 1 WHERE id = %d" % wa)
        r.q(b, "UPDATE acct SET v = v + 1 WHERE id = %d" % wb)
        got = (r.outcome(a, "COMMIT"), r.outcome(b, "COMMIT"))
        check(got, ("ok", "40001"), "crosswise: " + read_a)
    # A rolled back reader's edge goes with it: the writer commits.
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT v FROM acct WHERE id = 7")
    r.q(b, "SELECT v FROM acct WHERE id = 8")
    r.q(b, "UPDATE acct SET v = 1 WHERE id = 7")
    r.q(a, "UPDATE acct SET v = 1 WHERE id = 8")
    r.q(a, "ROLLBACK")
    check(r.outcome(b, "COMMIT"), "ok", "the edges of a rolled back transaction")
    # The read-only anomaly: deposit T1, withdrawal T2, report T3.
    db.use(None)
    db.run("CREATE TABLE bank (name TEXT PRIMARY KEY, balance INTEGER NOT NULL)")
    db.run("INSERT INTO bank VALUES ('checking', 0), ('savings', 0)")
    t1, t2, t3 = a, b, c
    r.q(t2, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    total = r.q(t2, "SELECT sum(balance) FROM bank")[0][0]
    r.q(t1, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(t1, "SELECT balance FROM bank WHERE name = 'savings'")
    r.q(t1, "UPDATE bank SET balance = balance + 20 WHERE name = 'savings'")
    check(r.outcome(t1, "COMMIT"), "ok", "the deposit")
    r.q(t3, "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY")
    check(r.q(t3, "SELECT name, balance FROM bank ORDER BY name"), [("checking", 0), ("savings", 20)], "the report")
    check(r.outcome(t3, "COMMIT"), "ok", "the report commits")
    r.q(t2, "UPDATE bank SET balance = balance - %d WHERE name = 'checking'" % (10 + (1 if total < 10 else 0)))
    check(r.outcome(t2, "COMMIT"), "40001", "the withdrawal, a pivot, fails")
    # A reader of what a committed pivot wrote is doomed.
    db.use(None)
    db.run("CREATE TABLE kv (k INTEGER PRIMARY KEY, v INTEGER)")
    db.run("INSERT INTO kv VALUES (1, 0), (2, 0), (3, 0)")
    u, v, t = a, b, c
    r.q(t, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(t, "SELECT 1")
    r.q(u, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(v, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(u, "SELECT v FROM kv WHERE k = 1")
    r.q(v, "UPDATE kv SET v = 1 WHERE k = 1")
    check(r.outcome(v, "COMMIT"), "ok", "the first to commit")
    r.q(u, "UPDATE kv SET v = 1 WHERE k = 2")
    check(r.outcome(u, "COMMIT"), "ok", "the pivot commits (no edge in yet)")
    check(r.outcome(t, "SELECT v FROM kv WHERE k = 2"), "40001", "its reader is doomed")
    r.fails(t, "SELECT 1", "40001")
    r.fails(t, "COMMIT", "40001")
    # Phantoms: an insert into the predicate another read.
    db.use(None)
    db.run("CREATE TABLE shifts (day INTEGER, who TEXT)")
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    check(r.q(a, "SELECT count(*) FROM shifts WHERE day = 1"), [(0,)], "a: nobody yet")
    check(r.q(b, "SELECT count(*) FROM shifts WHERE day = 1"), [(0,)], "b: nobody yet")
    r.q(a, "INSERT INTO shifts VALUES (1, 'alice')")
    r.q(b, "INSERT INTO shifts VALUES (1, 'bob')")
    check((r.outcome(a, "COMMIT"), r.outcome(b, "COMMIT")), ("ok", "40001"), "phantom write skew")
    check(r.q(a, "SELECT count(*) FROM shifts"), [(1,)], "one shift")
    # Key reads that find nothing hold the key: an insert of it is a write of what was read.
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    check(r.q(a, "SELECT v FROM kv WHERE k = 10"), [], "a: no key 10")
    check(r.q(b, "SELECT v FROM kv WHERE k = 11"), [], "b: no key 11")
    r.q(a, "INSERT INTO kv VALUES (11, 0)")
    r.q(b, "INSERT INTO kv VALUES (10, 0)")
    check((r.outcome(a, "COMMIT"), r.outcome(b, "COMMIT")), ("ok", "40001"), "inserted keys another read")
    # Many keys of one table: past max_pred_locks_per_relation, the table.
    for limit, want in ((100, ("ok", "ok")), (2, ("ok", "40001"))):
        r.q(a, "SET max_pred_locks_per_relation = %d" % limit)
        r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        r.q(b, "BEGIN ISOLATION LEVEL SERIALIZABLE")
        for k in (1, 2, 3):
            r.q(a, "SELECT v FROM acct WHERE id = %d" % k)
        r.q(b, "SELECT v FROM acct WHERE id = 20")
        r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 25")
        r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 20")
        check((r.outcome(b, "COMMIT"), r.outcome(a, "COMMIT")), want, "max_pred_locks_per_relation %d" % limit)
    r.q(a, "RESET max_pred_locks_per_relation")
    # An autocommit statement under default_transaction_isolation = serializable.
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT v FROM kv WHERE k = 1")
    r.q(a, "UPDATE kv SET v = v + 1 WHERE k = 2")
    r.q(b, "SET default_transaction_isolation = serializable")
    check(r.q(b, "SHOW transaction_isolation"), [("serializable",)], "outside a transaction: the default")
    r.q(b, "UPDATE kv SET v = (SELECT v FROM kv WHERE k = 2) + 10 WHERE k = 1")
    check(r.outcome(a, "COMMIT"), "40001", "an autocommit statement took part")
    r.q(b, "RESET default_transaction_isolation")
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT v FROM kv WHERE k = 1")
    r.q(a, "UPDATE kv SET v = v + 1 WHERE k = 2")
    r.q(b, "UPDATE kv SET v = (SELECT v FROM kv WHERE k = 2) + 10 WHERE k = 1")
    check(r.outcome(a, "COMMIT"), "ok", "a READ COMMITTED statement does not")
    # serializable_isolation = exclusive: the transaction keeps the database.
    r.q(a, "SET serializable_isolation = exclusive")
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT 1")
    r.fails(b, "UPDATE kv SET v = 0 WHERE k = 3", "55P03")       # exclusive holds the database
    r.q(a, "COMMIT")
    r.q(b, "UPDATE kv SET v = 0 WHERE k = 3")
    r.q(a, "RESET serializable_isolation")
    check(r.q(a, "SHOW serializable_isolation"), [("ssi",)], "the default way")
    # SET TRANSACTION ISOLATION LEVEL comes before any query; levels reported.
    r.q(a, "BEGIN")
    check(r.q(a, "SHOW TRANSACTION ISOLATION LEVEL"), [("read committed",)], "BEGIN's level")
    r.q(a, "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE")
    check(r.q(a, "SHOW transaction_isolation"), [("serializable",)], "SET TRANSACTION's level")
    r.q(a, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")       # SHOW is no query
    r.q(a, "SELECT count(*) FROM kv")
    r.fails(a, "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE", "25001")
    r.q(a, "COMMIT")
    r.q(a, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")      # the next transaction's
    r.q(a, "BEGIN")
    check(r.q(a, "SHOW transaction_isolation"), [("repeatable read",)], "the next transaction's level")
    r.q(a, "COMMIT AND CHAIN")
    check(r.q(a, "SHOW transaction_isolation"), [("repeatable read",)], "AND CHAIN keeps the level")
    r.q(a, "COMMIT")
    r.q(a, "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL SERIALIZABLE")
    check(r.q(a, "SHOW default_transaction_isolation"), [("serializable",)], "session characteristics")
    r.q(a, "BEGIN")
    check(r.q(a, "SHOW transaction_isolation"), [("serializable",)], "a transaction naming none")
    r.q(a, "COMMIT")
    r.q(a, "RESET default_transaction_isolation")
    check(r.q(a, "SELECT setting, vartype FROM pg_settings WHERE name = 'serializable_isolation'"),
          [("ssi", "enum")], "pg_settings")
    r.fails(a, "SET serializable_isolation = sometimes", "22023")
    db.check()
    db.use(None)
    for s in (a, b, c):
        db.free(s)
    db.close()
    # Closed with serializable transactions open, one parked in a session.
    db = Database(engine)
    db.run("CREATE TABLE kv (k INTEGER PRIMARY KEY, v INTEGER)")
    db.run("INSERT INTO kv VALUES (1, 0), (2, 0)")
    x = db.session()
    db.run("BEGIN ISOLATION LEVEL SERIALIZABLE")
    db.run("SELECT v FROM kv WHERE k = 1")
    db.use(x)
    db.run("BEGIN ISOLATION LEVEL SERIALIZABLE")
    db.run("UPDATE kv SET v = 1 WHERE k = 1")
    db.close()


MAPS = ["swiss", "robin_hood", "cuckoo", "open", "coalesced", "linear", "extendible"]


def acyclic(edges, nodes):
    state = {n: 0 for n in nodes}
    for start in nodes:
        if state[start]:
            continue
        stack = [(start, iter(edges.get(start, ())))]
        state[start] = 1
        while stack:
            node, it = stack[-1]
            nxt = next(it, None)
            if nxt is None:
                state[node] = 2
                stack.pop()
                continue
            if state.get(nxt, 0) == 1:
                return False
            if state.get(nxt, 0) == 0:
                state[nxt] = 1
                stack.append((nxt, iter(edges.get(nxt, ()))))
    return True


def random_round(engine, rng):
    db = Database(engine)
    rows = rng.randrange(4, 10)
    groups = rng.randrange(2, 4)
    db.run("CREATE TABLE kv (k INTEGER PRIMARY KEY, g INTEGER NOT NULL, v INTEGER NOT NULL, ver INTEGER NOT NULL)")
    db.run("CREATE INDEX kv_g ON kv (g)")
    db.run("INSERT INTO kv SELECT x, x %% %d, 0, 0 FROM generate_series(1, %d) AS t(x)" % (groups, rows))
    group_of = {k: k % groups for k in range(1, rows + 1)}
    sessions = [db.session() for _ in range(rng.randrange(2, 5))]
    limit = rng.choice([1, 2, 3, 256])
    kind = rng.choice(MAPS)
    state = [{"open": False, "reads": [], "writes": [], "dead": False, "serial": False} for _ in sessions]
    for i, s in enumerate(sessions):
        db.use(s)
        db.run("SET max_pred_locks_per_relation = %d" % limit)
        db.run("SET predicate_lock_map = '%s'" % kind)
        if rng.random() < 0.5:
            # Its autocommit statements are serializable transactions too.
            db.run("SET default_transaction_isolation = serializable")
            state[i]["serial"] = True
    committed = []            # (reads, writes) in commit order
    version = [0]
    stats = {"commits": 0, "serialization": 0, "waits": 0, "autocommit": 0}

    def read(st, result):
        for k, ver in result:
            st["reads"].append((k, ver))

    def statement(st, autocommit):
        action = rng.random()
        if action < 0.25:
            k = rng.randrange(1, rows + 1)
            read(st, [(k, ver) for (ver,) in db.run("SELECT ver FROM kv WHERE k = %d" % k)])
        elif action < 0.4:
            g = rng.randrange(groups)
            read(st, db.run("SELECT k, ver FROM kv WHERE g = %d" % g))
        elif action < 0.5:
            lo = rng.randrange(1, rows + 1)
            read(st, db.run("SELECT k, ver FROM kv WHERE k BETWEEN %d AND %d" % (lo, lo + 2)))
        elif action < 0.54:
            ks = sorted(set(rng.randrange(1, rows + 1) for _ in range(3)))
            read(st, db.run("SELECT k, ver FROM kv WHERE k IN (%s)" % ", ".join(map(str, ks))))
        elif action < 0.6:
            read(st, db.run("SELECT k, ver FROM kv"))
        else:
            k = rng.randrange(1, rows + 1)
            version[0] += 1
            db.run("UPDATE kv SET v = v + 1, ver = %d WHERE k = %d" % (version[0], k))
            st["writes"].append((k, version[0]))

    for step in range(rng.randrange(80, 200)):
        i = rng.randrange(len(sessions))
        st = state[i]
        db.use(sessions[i])
        try:
            if not st["open"]:
                if st["serial"] and rng.random() < 0.2:
                    # An autocommit statement: a serializable transaction of its own.
                    st["reads"], st["writes"] = [], []
                    statement(st, True)
                    committed.append((st["reads"], st["writes"]))
                    stats["autocommit"] += 1
                    continue
                db.run("BEGIN ISOLATION LEVEL SERIALIZABLE" + (" READ ONLY" if rng.random() < 0.1 else ""))
                st.update(open=True, reads=[], writes=[], dead=False)
                continue
            action = rng.random()
            if action < 0.75:
                statement(st, False)
            elif action < 0.93:
                db.run("COMMIT")
                committed.append((st["reads"], st["writes"]))
                stats["commits"] += 1
                st["open"] = False
            else:
                db.run("ROLLBACK")
                st["open"] = False
        except Failure as f:
            if f.state == "25006":            # a write in a READ ONLY transaction
                version[0] += 0
                continue
            if f.state == "55P03":
                stats["waits"] += 1
            elif f.state in ("40001", "40P01"):
                stats["serialization"] += 1
            else:
                raise
            if st["open"]:
                try:
                    db.run("ROLLBACK")
                except Failure:
                    pass
            st["open"] = False
    for i, s in enumerate(sessions):
        db.use(s)
        if state[i]["open"]:
            try:
                db.run("ROLLBACK")
            except Failure:
                pass
    db.use(None)
    # The dependency graph of the committed transactions (0: the initial rows).
    writer = {(k, 0): 0 for k in range(1, rows + 1)}
    chain = {k: [0] for k in range(1, rows + 1)}
    for n, (reads, writes) in enumerate(committed, 1):
        for k, ver in writes:
            writer[(k, ver)] = n
            chain[k].append(ver)
    edges = {}

    def edge(x, y):
        if x != y:
            edges.setdefault(x, set()).add(y)

    for k, versions in chain.items():
        for older, newer in zip(versions, versions[1:]):
            edge(writer[(k, older)], writer[(k, newer)])
    for n, (reads, writes) in enumerate(committed, 1):
        for k, ver in reads:
            check((k, ver) in writer, True, "a committed version read")
            edge(writer[(k, ver)], n)
            versions = chain[k]
            at = versions.index(ver)
            if at + 1 < len(versions):
                edge(n, writer[(k, versions[at + 1])])
    check(acyclic(edges, list(range(len(committed) + 1))), True, "the committed transactions are serializable")
    final = dict(db.run("SELECT k, ver FROM kv"))
    check(final, {k: chain[k][-1] for k in chain}, "each row's last version")
    db.check()
    for s in sessions:
        db.free(s)
    db.close()
    return stats


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 11
    fixed(engine)
    rng = random.Random(seed)
    totals = {"commits": 0, "serialization": 0, "waits": 0, "autocommit": 0}
    for _ in range(rounds):
        stats = random_round(engine, rng)
        for key in totals:
            totals[key] += stats[key]
    print("serializable: %d checks passed (%d commits, %d autocommit statements, %d serialization failures, %d waits)"
          % (CHECKS[0], totals["commits"], totals["autocommit"], totals["serialization"], totals["waits"]))


if __name__ == "__main__":
    main()
