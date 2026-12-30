#!/usr/bin/env python3
"""System-versioned tables (SQL:2011 T180): GENERATED ALWAYS AS ROW START
and ROW END columns, PERIOD FOR SYSTEM_TIME, WITH SYSTEM VERSIONING and
FOR SYSTEM_TIME queries.

Random INSERT, UPDATE, DELETE, MERGE and upsert statements, alone or in
transactions that commit or roll back, run at times set with db_set_clock
and are compared with a Python model of every version: each row a
version's start and end, the transaction's time ending the versions it
replaces (none when they began in the same transaction) and starting the
new ones, and the clock going back refused. Random FOR SYSTEM_TIME AS OF,
FROM ... TO, BETWEEN [SYMMETRIC] and ALL queries, bounds as literals and
parameters, are compared with the model. Fixed cases cover the
definitions, the reserved history, column DDL, views, joins, referential
actions, triggers, the information schema and persistence."""
import ctypes as C
import datetime
import os
import random
import shutil
import sys
import tempfile

from windows import Engine
from portions import changing, fetch, setup

BASE = datetime.datetime(2024, 1, 1)
END = "9999-12-31 23:59:59.999999"


def stamp(n):
    """Time n, in seconds after BASE."""
    return (BASE + datetime.timedelta(seconds=n)).strftime("%Y-%m-%d %H:%M:%S")


def lit(n):
    return "NULL" if n is None else "TIMESTAMP '%s'" % stamp(n)


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


TABLE = ("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER, s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP(6) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING")


class Model:
    """Current rows {id: (v, start)} and history [(id, v, start, end)]."""

    def __init__(self):
        self.current = {}
        self.history = []

    def copy(self):
        m = Model()
        m.current = dict(self.current)
        m.history = list(self.history)
        return m

    def versions(self):
        return ([(i, v, s, None) for i, (v, s) in self.current.items()] +
                [tuple(h) for h in self.history])

    def replace(self, ident, t):
        """The current version of ident ends at t: None if it began later."""
        v, s = self.current[ident]
        if s > t:
            return None
        if s < t:
            self.history.append((ident, v, s, t))
        return v


def selected(versions, kind, a, b):
    out = []
    for ident, v, s, end in versions:
        e = float("inf") if end is None else end
        if kind == "ALL":
            keep = True
        elif a is None or (kind != "AS OF" and b is None):
            keep = False
        elif kind == "AS OF":
            keep = s <= a < e
        elif kind == "FROM":
            keep = a < b and s < b and a < e
        else:
            lo, hi = (min(a, b), max(a, b)) if kind == "SYMMETRIC" else (a, b)
            keep = lo <= hi and s <= hi and lo < e
        if keep:
            out.append((ident, v, stamp(s), END if end is None else stamp(end)))
    return sorted(out)


def random_rounds(library, rounds, seed):
    rng = random.Random(seed)
    e = Engine(library)
    lib = e.lib
    setup(lib)
    lib.db_set_clock.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_set_clock.restype = C.c_int
    lib.db_bind_timestamp.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p]
    lib.db_bind_timestamp.restype = C.c_int
    expect(e, TABLE, [])
    model = Model()
    now = 0
    stats = {"statements": 0, "transactions": 0, "rollbacks": 0, "refused": 0, "queries": 0, "versions": 0}
    query = C.c_void_p()
    assert lib.db_prepare(e.db, b"SELECT id, v, s, e FROM t FOR SYSTEM_TIME AS OF ?", C.byref(query)) == 0

    def check_queries():
        versions = model.versions()
        times = sorted({s for _, _, s, _ in versions} | {x for _, _, _, x in versions if x is not None})
        for _ in range(3):
            pick = lambda: rng.choice(times) + rng.choice([-1, 0, 0, 1]) if times and rng.random() < 0.8 \
                else rng.randrange(-5, now + 5)
            kind = rng.choice(["AS OF", "FROM", "BETWEEN", "SYMMETRIC", "ALL"])
            a, b = pick(), pick()
            if rng.random() < 0.05:
                a = None
            if kind == "AS OF":
                spec = "AS OF %s" % lit(a)
            elif kind == "FROM":
                spec = "FROM %s TO %s" % (lit(a), lit(b))
            elif kind == "BETWEEN":
                spec = "BETWEEN %s AND %s" % (lit(a), lit(b))
            elif kind == "SYMMETRIC":
                spec = "BETWEEN SYMMETRIC %s AND %s" % (lit(a), lit(b))
            else:
                spec = "ALL"
            sql = "SELECT x.id, x.v, x.s, x.e FROM t FOR SYSTEM_TIME %s AS x" % spec
            got = e.run(sql)
            assert sorted(got, key=repr) == sorted(selected(versions, kind, a, b), key=repr), (sql, got)
            stats["queries"] += 1
        a = rng.randrange(-5, now + 5)
        assert lib.db_bind_timestamp(query, 1, stamp(a).encode()) == 0
        assert lib.db_execute(query) == 0
        got = fetch(e, query)
        lib.db_reset(query)
        assert sorted(got, key=repr) == sorted(selected(versions, "AS OF", a, None), key=repr), (a, got)

    def statement(m, t):
        """A random change, its SQL and the model after it, or None when it
        is refused (a version would end before it starts)."""
        op = rng.randrange(6)
        ids = sorted(m.current)
        if op == 0 or not ids:
            new = [rng.randrange(1, 30) for _ in range(rng.randrange(1, 4))]
            new = [i for n, i in enumerate(new) if i not in new[:n] and i not in m.current]
            if not new:
                return None, None
            values = [rng.randrange(100) for _ in new]
            for i, v in zip(new, values):
                m.current[i] = (v, t)
            return "INSERT INTO t (id, v) VALUES " + ", ".join("(%d, %d)" % p for p in zip(new, values)), m
        if op in (1, 2):
            limit = rng.randrange(100)
            chosen = [i for i in ids if m.current[i][0] < limit]
            add = rng.randrange(1, 5)
            for i in chosen:
                old = m.replace(i, t)
                if old is None:
                    return "UPDATE t SET v = v + %d WHERE v < %d" % (add, limit), "refused"
                m.current[i] = (old + add, t)
            return "UPDATE t SET v = v + %d WHERE v < %d" % (add, limit), m
        if op == 3:
            chosen = rng.sample(ids, min(len(ids), rng.randrange(1, 3)))
            for i in chosen:
                if m.replace(i, t) is None:
                    return "DELETE FROM t WHERE id IN (%s)" % ", ".join(map(str, chosen)), "refused"
                del m.current[i]
            return "DELETE FROM t WHERE id IN (%s)" % ", ".join(map(str, chosen)), m
        if op == 4:
            i, v = rng.randrange(1, 30), rng.randrange(100)
            sql = "INSERT INTO t (id, v) VALUES (%d, %d) ON CONFLICT (id) DO UPDATE SET v = excluded.v" % (i, v)
            if i in m.current and m.replace(i, t) is None:
                return sql, "refused"
            m.current[i] = (v, t)
            return sql, m
        i, v = rng.randrange(1, 30), rng.randrange(100)
        sql = ("MERGE INTO t USING (SELECT %d AS id, %d AS v) AS src ON t.id = src.id "
               "WHEN MATCHED AND src.v > 50 THEN DELETE WHEN MATCHED THEN UPDATE SET v = src.v "
               "WHEN NOT MATCHED THEN INSERT (id, v) VALUES (src.id, src.v)" % (i, v))
        if i in m.current:
            if m.replace(i, t) is None:
                return sql, "refused"
            if v > 50:
                del m.current[i]
            else:
                m.current[i] = (v, t)
        else:
            m.current[i] = (v, t)
        return sql, m

    for _ in range(rounds):
        # The clock mostly moves on, sometimes stands still or goes back.
        now += rng.choice([1, 1, 2, 5, 0, -3])
        lib.db_set_clock(e.db, stamp(now).encode())
        if rng.random() < 0.25:
            stats["transactions"] += 1
            expect(e, "BEGIN", [])
            trial = model.copy()
            t = None
            refused = False
            for _ in range(rng.randrange(1, 4)):
                # The transaction's time is read when it first changes a row.
                sql, after = statement(trial.copy(), now if t is None else t)
                if sql is None:
                    continue
                if after == "refused":
                    expect(e, sql, -6)
                    refused = True
                    stats["refused"] += 1
                    break
                expect(e, sql, [])
                if t is None and (after.current != trial.current or after.history != trial.history):
                    t = now
                trial = after
                now += rng.choice([0, 1])
                lib.db_set_clock(e.db, stamp(now).encode())
            if refused or rng.random() < 0.2:
                expect(e, "ROLLBACK", [])
                stats["rollbacks"] += 1
            else:
                expect(e, "COMMIT", [])
                model = trial
        else:
            sql, after = statement(model.copy(), now)
            if sql is None:
                continue
            if after == "refused":
                expect(e, sql, -6)
                stats["refused"] += 1
            else:
                expect(e, sql, [])
                model = after
                stats["statements"] += 1
        expected = sorted((i, v, stamp(s), END) for i, (v, s) in model.current.items())
        got = sorted(e.run("SELECT id, v, s, e FROM t"))
        assert got == expected, (sql, got, expected, now)
        check_queries()
    lib.db_finalize(query)
    stats["versions"] = len(model.versions())
    return stats


def fixed(library):
    e = Engine(library)
    lib = e.lib
    setup(lib)
    lib.db_set_clock.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_set_clock.restype = C.c_int
    count = [0]

    def case(sql, expected):
        expect(e, sql, expected)
        count[0] += 1

    def clock(n):
        assert lib.db_set_clock(e.db, stamp(n).encode()) == 0

    for sql, error in [
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e))",
             "system versioning needs ROW START and ROW END columns"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END) WITH SYSTEM VERSIONING", "system versioning needs"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, e TIMESTAMP, "
             "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", "system versioning needs"),
            ("CREATE TABLE bad (a INTEGER) WITH SYSTEM VERSIONING", "system versioning needs"),
            ("CREATE TABLE bad (a TIMESTAMP, b TIMESTAMP, PERIOD FOR SYSTEM_TIME (a, b))", "system versioning needs"),
            ("CREATE TABLE bad (a TIMESTAMP, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (a, e)) WITH SYSTEM VERSIONING",
             "PERIOD FOR SYSTEM_TIME names the ROW START and ROW END columns"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START)", "system versioning needs"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (e, s)) WITH SYSTEM VERSIONING",
             "PERIOD FOR SYSTEM_TIME names the ROW START and ROW END columns"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, a)) WITH SYSTEM VERSIONING",
             "PERIOD FOR SYSTEM_TIME names the ROW START and ROW END columns"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP(3) GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP(6) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING",
             "the ROW START and ROW END columns have one type"),
            ("CREATE TABLE bad (a INTEGER, s DATE GENERATED ALWAYS AS ROW START, "
             "e DATE GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING",
             "a row start or row end column is a TIMESTAMP"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED BY DEFAULT AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING",
             "a row start or row end column is GENERATED ALWAYS"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "s2 TIMESTAMP GENERATED ALWAYS AS ROW START, e TIMESTAMP GENERATED ALWAYS AS ROW END, "
             "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", "a table has one ROW START column"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, e2 TIMESTAMP GENERATED ALWAYS AS ROW END, "
             "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", "a table has one ROW END column"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e), "
             "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", "a table has one SYSTEM_TIME period"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW MIDDLE)", "expected SQL keyword"),
            ("CREATE TABLE bad (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM", "expected"),
            ("CREATE TABLE " + "x" * 56 + " (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING",
             "a system-versioned table's name has at most 55 bytes"),
            ('CREATE TABLE "x$history" (a INTEGER)', "names ending in $history")]:
        case(sql, error)
    case('CREATE TABLE "$history" (a INTEGER)', [])
    case('DROP TABLE "$history"', [])
    case("CREATE TABLE " + "y" * 55 + " (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("DROP TABLE " + "y" * 55, [])
    # Account balances, with an application-time period too.
    case("CREATE TABLE account (id INTEGER PRIMARY KEY, owner TEXT, balance INTEGER, "
         "vf DATE, vt DATE, PERIOD FOR validity (vf, vt), "
         "row_start TIMESTAMP(6) GENERATED ALWAYS AS ROW START, row_end TIMESTAMP(6) GENERATED ALWAYS AS ROW END, "
         "PERIOD FOR SYSTEM_TIME (row_start, row_end), CHECK (balance >= 0)) WITH SYSTEM VERSIONING", [])
    case("SELECT column_name, is_nullable FROM information_schema.columns WHERE table_name = 'account' "
         "AND column_name LIKE 'row%' ORDER BY 1", [("row_end", "NO"), ("row_start", "NO")])
    case("SELECT period_name, start_column_name, end_column_name FROM information_schema.periods "
         "WHERE table_name = 'account' ORDER BY 1", [("SYSTEM_TIME", "row_start", "row_end"), ("validity", "vf", "vt")])
    case("SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE '%history%'", [(0,)])
    case("SELECT COUNT(*) FROM information_schema.columns WHERE table_name LIKE '%history%'", [(0,)])
    clock(0)
    case("INSERT INTO account (id, owner, balance, vf, vt) VALUES (1, 'ada', 100, DATE '2024-01-01', DATE '2025-01-01'), "
         "(2, 'bob', 50, DATE '2024-01-01', DATE '2025-01-01')", [])
    case("INSERT INTO account VALUES (3, 'cy', 1, DATE '2024-01-01', DATE '2025-01-01', DEFAULT, DEFAULT)", [])
    case("INSERT INTO account VALUES (4, 'dee', 1, DATE '2024-01-01', DATE '2025-01-01', "
         "TIMESTAMP '2020-01-01 00:00:00', DEFAULT)", "a generated column takes only DEFAULT")
    case("SELECT id, row_start, row_end FROM account ORDER BY id",
         [(1, stamp(0), END), (2, stamp(0), END), (3, stamp(0), END)])
    clock(10)
    case("UPDATE account SET balance = balance - 30 WHERE id = 1 RETURNING balance, row_start, row_end",
         [(70, stamp(10), END)])
    case("UPDATE account SET row_end = DEFAULT, balance = 75 WHERE id = 1", [])
    case("UPDATE account SET row_start = TIMESTAMP '2020-01-01 00:00:00'", "a generated column takes only DEFAULT")
    case("UPDATE account SET balance = -1 WHERE id = 2", "violates check constraint")
    clock(20)
    case("DELETE FROM account WHERE id = 3", [])
    case("UPDATE account FOR PORTION OF validity FROM DATE '2024-06-01' TO DATE '2024-07-01' SET balance = 0 "
         "WHERE id = 2", "duplicate key value violates unique constraint")
    case("SELECT id, balance, row_start, row_end FROM account FOR SYSTEM_TIME ALL ORDER BY row_start, id",
         [(1, 100, stamp(0), stamp(10)), (2, 50, stamp(0), END), (3, 1, stamp(0), stamp(20)),
          (1, 75, stamp(10), END)])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME AS OF %s ORDER BY id" % lit(10), [(1, 75), (2, 50), (3, 1)])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME AS OF %s ORDER BY id" % lit(9), [(1, 100), (2, 50), (3, 1)])
    # A historical source has the same named application period as a current one.
    # The other table deliberately excludes the day being queried.
    case("CREATE TABLE season (id INT, a DATE, b DATE, PERIOD FOR validity (a, b))", [])
    case("INSERT INTO season VALUES (1, DATE '2024-01-01', DATE '2024-02-01')", [])
    for spec, expected in [("", [(75,)]), (" AS OF " + lit(9), [(100,)]),
                           (" FROM %s TO %s" % (lit(9), lit(11)), [(75,), (100,)]),
                           (" BETWEEN %s AND %s" % (lit(9), lit(10)), [(75,), (100,)]),
                           (" ALL", [(75,), (100,)])]:
        source = "account" + (" FOR SYSTEM_TIME" + spec if spec else "") + " AS r"
        day = " CONTAINS DATE '2024-02-29' ORDER BY balance"
        case("SELECT balance FROM " + source + " WHERE id = 1 AND validity" + day, expected)
        for pair in (source + " JOIN season AS t", "season AS t JOIN " + source):
            stmt = "SELECT balance FROM " + pair + " ON r.id = t.id WHERE "
            case(stmt + "r.validity" + day, expected)
            case(stmt + "PERIOD(r.vf, r.vt)" + day, expected)
            case(stmt + "t.validity" + day, [])
            case(stmt + "validity" + day, "ambiguous period")
    case("DROP TABLE season", [])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME AS OF DATE '2024-01-01' ORDER BY id",
         [(1, 100), (2, 50), (3, 1)])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME AS OF DATE '2023-12-31' ORDER BY id", [])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME FROM %s TO %s ORDER BY 1, 2" % (lit(10), lit(11)),
         [(1, 75), (2, 50), (3, 1)])
    case("SELECT id, balance FROM account FOR SYSTEM_TIME FROM %s TO %s ORDER BY 1, 2" % (lit(5), lit(10)),
         [(1, 100), (2, 50), (3, 1)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME FROM %s TO %s" % (lit(10), lit(10)), [(0,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN %s AND %s" % (lit(10), lit(10)), [(3,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN ASYMMETRIC %s AND %s" % (lit(11), lit(10)), [(0,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN SYMMETRIC %s AND %s" % (lit(11), lit(9)), [(4,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF NULL", [(0,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME FROM NULL TO %s" % lit(5), [(0,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN %s AND NULL" % lit(5), [(0,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF CURRENT_TIMESTAMP", [(2,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF '2024-01-01'", "FOR SYSTEM_TIME bounds are timestamps")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF balance", "FOR SYSTEM_TIME bounds cannot read rows")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF (SELECT MAX(row_start) FROM account)",
         "FOR SYSTEM_TIME bounds cannot read rows")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS OF CAST(ROW_ID() AS TIMESTAMP)", "ROW_ID")
    # Bounds of another type are refused when the statement is prepared.
    stmt = C.c_void_p()
    assert lib.db_prepare(e.db, b"SELECT 1 FROM account FOR SYSTEM_TIME AS OF 'soon'", C.byref(stmt)) == -5
    assert lib.db_prepare(e.db, b"SELECT 1 FROM account FOR SYSTEM_TIME FROM 1 TO 2", C.byref(stmt)) == -5
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME", "expected SQL keyword")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME AS %s" % lit(1), "expected SQL keyword")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME FROM %s %s" % (lit(1), lit(2)), "expected SQL keyword")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN %s OR %s" % (lit(1), lit(2)), "expected SQL keyword")
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME BETWEEN %s AND %s AND TRUE" % (lit(1), lit(2)),
         "unsupported clause")
    case("SELECT COUNT(*) FROM account FOR PORTION OF validity", "unsupported clause")
    case("CREATE TABLE plain (a INTEGER)", [])
    case("SELECT COUNT(*) FROM plain JOIN account FOR SYSTEM_TIME AS OF TIMESTAMP '2024-01-01 00:00:00' + "
         "CAST(ROW_ID(plain) AS INTEGER) * INTERVAL '1' SECOND ON TRUE", "FOR SYSTEM_TIME bounds cannot read rows")
    case("SELECT COUNT(*) FROM plain JOIN account FOR SYSTEM_TIME AS OF TIMESTAMP '2024-01-01 00:00:00' + "
         "plain.a * INTERVAL '1' SECOND ON TRUE", "FOR SYSTEM_TIME bounds cannot read rows")
    case("SELECT * FROM plain FOR SYSTEM_TIME ALL", "FOR SYSTEM_TIME needs a system-versioned table")
    case("SELECT * FROM plain p JOIN account FOR SYSTEM_TIME ALL AS a ON a.id = p.a", [])
    case("SELECT * FROM plain p JOIN account AS a ON a.id = p.a", [])
    case("SELECT account.id FROM account FOR SYSTEM_TIME AS OF %s WHERE account.balance = 100" % lit(0), [(1,)])
    case("SELECT x.id FROM plain JOIN account FOR SYSTEM_TIME AS OF %s x ON TRUE WHERE x.balance = 100" % lit(0),
         [])
    # The catalog's views and WITH queries are not versioned tables, even
    # when one of those has their name.
    case("CREATE TABLE tables (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("SELECT * FROM information_schema.tables FOR SYSTEM_TIME ALL", "FOR SYSTEM_TIME needs a system-versioned table")
    case("SELECT * FROM plain JOIN information_schema.tables FOR SYSTEM_TIME ALL ON TRUE",
         "FOR SYSTEM_TIME needs a system-versioned table")
    case("WITH tables AS (SELECT 1 AS a) SELECT * FROM plain JOIN tables FOR SYSTEM_TIME ALL ON TRUE",
         "FOR SYSTEM_TIME needs a system-versioned table")
    case("DROP TABLE tables", [])
    case("SELECT * FROM account a JOIN plain FOR SYSTEM_TIME ALL ON a.id = plain.a",
         "FOR SYSTEM_TIME needs a system-versioned table")
    case("CREATE VIEW av AS SELECT id FROM account", [])
    case("SELECT * FROM av FOR SYSTEM_TIME ALL", "FOR SYSTEM_TIME needs a system-versioned table")
    case("WITH account AS (SELECT 1 AS id) SELECT * FROM account FOR SYSTEM_TIME ALL",
         "FOR SYSTEM_TIME needs a system-versioned table")
    case("SELECT * FROM information_schema.tables FOR SYSTEM_TIME ALL", "FOR SYSTEM_TIME needs a system-versioned table")
    case("SELECT * FROM plain JOIN information_schema.tables FOR SYSTEM_TIME ALL ON TRUE",
         "FOR SYSTEM_TIME needs a system-versioned table")
    # Joins, aliases, subqueries and views of versions.
    case("SELECT now.id, now.balance, then.balance FROM account AS now JOIN account FOR SYSTEM_TIME AS OF %s "
         "AS then ON now.id = then.id ORDER BY 1" % lit(5), [(1, 75, 100), (2, 50, 50)])
    case("SELECT id FROM account FOR SYSTEM_TIME AS OF %s x WHERE x.id NOT IN (SELECT id FROM account) "
         "ORDER BY 1" % lit(5), [(3,)])
    case("SELECT (SELECT COUNT(*) FROM account FOR SYSTEM_TIME ALL AS h WHERE h.id = a.id) FROM account a "
         "ORDER BY a.id", [(2,), (1,)])
    case("CREATE VIEW opening AS SELECT id, balance FROM account FOR SYSTEM_TIME AS OF %s" % lit(1), [])
    case("SELECT * FROM opening ORDER BY id", [(1, 100), (2, 50), (3, 1)])
    case('SELECT COUNT(*) FROM "account$history"', [(2,)])
    # The history belongs to the engine.
    for sql in ['INSERT INTO "account$history" SELECT * FROM "account$history"',
                'UPDATE "account$history" SET balance = 0', 'DELETE FROM "account$history"',
                'TRUNCATE TABLE "account$history"', 'DROP TABLE "account$history"',
                'ALTER TABLE "account$history" ADD COLUMN x INTEGER',
                'ALTER TABLE "account$history" RENAME TO free',
                'ALTER TABLE plain RENAME TO "plain$history"',
                'CREATE VIEW "v$history" AS SELECT 1 AS one']:
        case(sql, "names ending in $history")
    # It takes ordinary indexes, which find a key's versions.
    case('CREATE UNIQUE INDEX hx ON "account$history" (id)', "indexes are not unique")
    case('CREATE INDEX hx ON "account$history" (id)', [])
    for key in (1, 2, 3, 9):
        want = e.run('SELECT id, balance, row_start FROM account FOR SYSTEM_TIME ALL WHERE (id = %d) IS TRUE ORDER BY 3' % key)
        assert isinstance(want, list) and (want or key == 9), (key, want)
        case('SELECT id, balance, row_start FROM account FOR SYSTEM_TIME ALL WHERE id = %d ORDER BY 3' % key, want)
    case('DROP INDEX hx', [])
    for sql in ["ALTER TABLE account ADD COLUMN x INTEGER", "ALTER TABLE account DROP COLUMN owner",
                "ALTER TABLE account ALTER COLUMN owner SET DEFAULT 'x'", "ALTER TABLE account RENAME COLUMN owner TO who",
                "TRUNCATE TABLE account"]:
        case(sql, "a system-versioned table's columns cannot change, nor can it be truncated")
    case("ALTER TABLE account RENAME TO " + "z" * 56, "at most 55 bytes")
    case("CREATE INDEX by_owner ON account (owner)", [])
    case("ALTER TABLE account ADD CONSTRAINT owner_key UNIQUE (owner)", [])
    case("CREATE TABLE copy (LIKE account INCLUDING ALL)", [])
    case("INSERT INTO copy VALUES (9, 'x', 1, DATE '2020-01-01', DATE '2020-01-02', TIMESTAMP '2020-01-01 00:00:00', "
         "TIMESTAMP '2021-01-01 00:00:00')", [])
    case("SELECT * FROM copy FOR SYSTEM_TIME ALL", "FOR SYSTEM_TIME needs a system-versioned table")
    # The clock going back cannot end a version before it starts.
    clock(25)
    case("INSERT INTO account (id, owner, balance, vf, vt) VALUES (7, 'gus', 7, DATE '2024-01-01', DATE '2025-01-01')", [])
    clock(15)
    case("UPDATE account SET balance = 1 WHERE id = 7", "invalid row version")
    case("DELETE FROM account WHERE id >= 7", "invalid row version")
    case("INSERT INTO account (id, owner, balance, vf, vt) VALUES (7, 'gus', 8, DATE '2024-01-01', DATE '2025-01-01') "
         "ON CONFLICT (id) DO UPDATE SET balance = 8",
         "invalid row version")
    case("MERGE INTO account USING (SELECT 7 AS id) AS m ON account.id = m.id WHEN MATCHED THEN DELETE",
         "invalid row version")
    case("SELECT balance FROM account WHERE id = 7", [(7,)])
    clock(25)
    case("DELETE FROM account WHERE id = 7", [])
    clock(15)
    case("DELETE FROM account WHERE id = 2", [])
    case("INSERT INTO account (id, owner, balance, vf, vt) VALUES (5, 'eve', 5, DATE '2024-01-01', DATE '2025-01-01')", [])
    clock(30)
    # One time for a transaction: a version replaced within it leaves no history.
    case("BEGIN", [])
    case("UPDATE account SET balance = 1 WHERE id = 1", [])
    clock(31)
    case("UPDATE account SET balance = 2 WHERE id = 1", [])
    case("INSERT INTO account (id, owner, balance, vf, vt) VALUES (6, 'fay', 6, DATE '2024-01-01', DATE '2025-01-01')", [])
    case("DELETE FROM account WHERE id = 6", [])
    case("SELECT id, balance, row_start FROM account WHERE id = 1", [(1, 2, stamp(30))])
    case("COMMIT", [])
    case("SELECT id, balance, row_start, row_end FROM account FOR SYSTEM_TIME ALL WHERE id IN (1, 6) "
         "ORDER BY row_start", [(1, 100, stamp(0), stamp(10)), (1, 75, stamp(10), stamp(30)), (1, 2, stamp(30), END)])
    case("BEGIN", [])
    case("UPDATE account SET balance = 9", [])
    case("ROLLBACK", [])
    case('SELECT COUNT(*) FROM "account$history"', [(4,)])
    case("SELECT COUNT(*) FROM account FOR SYSTEM_TIME ALL WHERE id = 7", [(0,)])
    # Referential actions version the referencing rows; triggers see the times.
    case("CREATE TABLE dept (id INTEGER PRIMARY KEY)", [])
    case("INSERT INTO dept VALUES (1), (2)", [])
    case("CREATE TABLE member (d INTEGER REFERENCES dept (id) ON DELETE SET NULL ON UPDATE CASCADE, who TEXT, "
         "s TIMESTAMP GENERATED ALWAYS AS ROW START, e TIMESTAMP GENERATED ALWAYS AS ROW END, "
         "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("CREATE TABLE seen (who TEXT, s TIMESTAMP)", [])
    case("CREATE TRIGGER noted AFTER UPDATE ON member FOR EACH ROW INSERT INTO seen VALUES (NEW.who, NEW.s)", [])
    clock(40)
    case("INSERT INTO member (d, who) VALUES (1, 'x'), (2, 'y')", [])
    clock(41)
    case("UPDATE dept SET id = 3 WHERE id = 1", [])
    clock(42)
    case("DELETE FROM dept WHERE id = 2", [])
    case("SELECT d, who, s, e FROM member FOR SYSTEM_TIME ALL ORDER BY s, who",
         [(1, "x", stamp(40), stamp(41)), (2, "y", stamp(40), stamp(42)), (3, "x", stamp(41), END),
          (None, "y", stamp(42), END)])
    case("SELECT who, s FROM seen ORDER BY s", [("x", stamp(41)), ("y", stamp(42))])
    # A versioned table's change sets off changes of others: only its own
    # rows become its history.
    case("CREATE TABLE vparent (id INTEGER PRIMARY KEY, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("CREATE TABLE kid (p INTEGER REFERENCES vparent (id) ON UPDATE CASCADE ON DELETE CASCADE, n TEXT)", [])
    clock(50)
    case("INSERT INTO vparent (id) VALUES (1), (2)", [])
    case("INSERT INTO kid VALUES (1, 'a'), (1, 'b'), (2, 'c')", [])
    clock(51)
    case("UPDATE vparent SET id = 3 WHERE id = 1", [])
    clock(52)
    case("DELETE FROM vparent WHERE id = 2", [])
    case("SELECT id, s, e FROM vparent FOR SYSTEM_TIME ALL ORDER BY s, id",
         [(1, stamp(50), stamp(51)), (2, stamp(50), stamp(52)), (3, stamp(51), END)])
    case("SELECT p, n FROM kid ORDER BY n", [(3, "a"), (3, "b")])
    # Times fit the columns' precision: a row's end is the type's highest
    # value, and a version shorter than the precision leaves no history.
    for precision, end in ((0, "9999-12-31 23:59:59"), (3, "9999-12-31 23:59:59.999")):
        case("CREATE TABLE p%d (a INTEGER, s TIMESTAMP(%d) GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP(%d) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING"
             % (precision, precision, precision), [])
        assert lib.db_set_clock(e.db, b"2024-01-01 00:00:00.1234") == 0
        case("INSERT INTO p%d (a) VALUES (1)" % precision, [])
        assert lib.db_set_clock(e.db, b"2024-01-01 00:00:00.12341") == 0
        case("UPDATE p%d SET a = 2" % precision, [])
        start = "2024-01-01 00:00:00" + (".123" if precision else "")
        case("SELECT a, s, e FROM p%d FOR SYSTEM_TIME ALL" % precision, [(2, start, end)])
        assert lib.db_set_clock(e.db, b"2024-01-01 00:00:01.0009") == 0
        case("UPDATE p%d SET a = 3" % precision, [])
        later = "2024-01-01 00:00:01" + (".001" if precision else "")
        case("SELECT a, s, e FROM p%d FOR SYSTEM_TIME ALL ORDER BY s" % precision, [(2, start, later), (3, later, end)])
    # Renamed and dropped with its history.
    case("ALTER TABLE member RENAME TO staff", [])
    case('SELECT COUNT(*) FROM "staff$history"', [(2,)])
    case('SELECT COUNT(*) FROM "member$history"', "unknown table")
    case("SELECT COUNT(*) FROM staff FOR SYSTEM_TIME ALL", [(4,)])
    case("BEGIN", [])
    case("DROP TABLE staff", [])
    case('SELECT COUNT(*) FROM "staff$history"', "unknown table")
    case("ROLLBACK", [])
    case('SELECT COUNT(*) FROM "staff$history"', [(2,)])
    case("DROP TABLE staff", [])
    case('SELECT COUNT(*) FROM "staff$history"', "unknown table")
    case("CREATE TABLE staff (a INTEGER)", [])
    # A dropped table's history goes for good, even when a later
    # transaction rolls back.
    case("CREATE TABLE gone (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("ALTER TABLE gone RENAME TO went", [])
    case("DROP TABLE went", [])
    case("BEGIN", [])
    case("INSERT INTO plain VALUES (1)", [])
    case("ROLLBACK", [])
    case('SELECT COUNT(*) FROM "went$history"', "unknown table")
    case('SELECT COUNT(*) FROM "gone$history"', "unknown table")
    # History columns keep the domain's type but not its rules.
    case("CREATE DOMAIN amount AS INTEGER", [])
    case("CREATE TABLE ledger (x amount, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    clock(60)
    case("INSERT INTO ledger (x) VALUES (0)", [])
    clock(61)
    case("UPDATE ledger SET x = 1", [])
    case("ALTER DOMAIN amount ADD CONSTRAINT positive CHECK (VALUE > 0)", [])
    case("SELECT x FROM ledger FOR SYSTEM_TIME ALL ORDER BY s", [(0,), (1,)])
    case("UPDATE ledger SET x = 0", "positive")
    # A parameter bound to another type is refused when the versions are read.
    stmt = C.c_void_p()
    assert lib.db_prepare(e.db, b"SELECT COUNT(*) FROM ledger FOR SYSTEM_TIME AS OF ?", C.byref(stmt)) == 0
    assert lib.db_bind_integer(stmt, 1, 5) == 0
    assert lib.db_execute(stmt) == -5
    assert "FOR SYSTEM_TIME bounds are timestamps" in e.error()[1]
    lib.db_finalize(stmt)
    # The clock: fixed, then the system's again.
    assert lib.db_set_clock(e.db, b"2000-01-01 00:00:00") == 0
    case("SELECT CURRENT_TIMESTAMP", [("2000-01-01 00:00:00+00:00",)])
    assert lib.db_set_clock(e.db, b"not a time") != 0
    case("SELECT CURRENT_TIMESTAMP", [("2000-01-01 00:00:00+00:00",)])
    assert lib.db_set_clock(e.db, None) == 0
    got = e.run("SELECT CURRENT_TIMESTAMP > TIMESTAMP '2000-01-01 00:00:00'")
    assert got == [(True,)], got
    return count[0] + 5


def live(library):
    """Versions survive the log, a checkpoint and reopening, and a snapshot."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    lib.db_set_clock.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_save_snapshot.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_open_snapshot.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-versioning-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        expect(e, TABLE, [])
        everything = "SELECT id, v, s, e FROM t FOR SYSTEM_TIME ALL ORDER BY id, s"
        expected = []
        for step in range(4):
            assert lib.db_set_clock(e.db, stamp(10 * step).encode()) == 0
            expect(e, "INSERT INTO t (id, v) VALUES (%d, 0)" % step, [])
            assert lib.db_set_clock(e.db, stamp(10 * step + 5).encode()) == 0
            expect(e, "UPDATE t SET v = v + 1", [])
            if step == 2:
                expect(e, "DELETE FROM t WHERE id = 0", [])
            got = e.run(everything)
            reopen()
            expect(e, everything, got)
            if step == 1:
                expect(e, "CHECKPOINT", [])
            if step == 3:
                expect(e, "ALTER TABLE t RENAME TO u", [])
                reopen()
                expect(e, everything.replace(" t ", " u "), got)
            expected = got
        snapshot = os.path.join(path, "copy.snap")
        assert lib.db_save_snapshot(e.db, snapshot.encode()) == 0
        db = C.c_void_p()
        assert lib.db_open_snapshot(None, snapshot.encode(), C.byref(db)) == 0
        copy = Engine(library)
        assert lib.db_close(copy.db) == 0
        copy.db = db
        expect(copy, everything.replace(" t ", " u "), expected)
        expect(copy, "SELECT COUNT(*) FROM u FOR SYSTEM_TIME AS OF %s" % lit(7), [(1,)])
        assert lib.db_close(db) == 0
        copy.db = None
        expect(e, "DROP TABLE u", [])
        reopen()
        expect(e, 'SELECT COUNT(*) FROM "u$history"', "unknown table")
        assert lib.db_close(e.db) == 0
        e.db = None
    finally:
        shutil.rmtree(path)
    return 6


def main():
    library = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "../build/libdsadb.so")
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 1200
    totals = {}
    for seed in (1, 2, 3):
        for name, n in random_rounds(library, rounds // 3, seed).items():
            totals[name] = totals.get(name, 0) + n
    count = fixed(library) + live(library)
    print("system versioning: %(statements)d statements, %(transactions)d transactions (%(rollbacks)d rolled back), "
          "%(refused)d refused, %(queries)d FOR SYSTEM_TIME queries, %(versions)d versions" % totals +
          "; %d fixed cases" % count)


if __name__ == "__main__":
    main()
