#!/usr/bin/env python3
"""INSTEAD OF triggers on views.

Random INSTEAD OF INSERT, UPDATE and DELETE triggers, with
WHEN conditions and one or two actions, on a filtered view, a grouped view
and a self-join, are compared with SQLite: random INSERT, UPDATE and
DELETE statements on the views must leave the same base table and log, or
fail in both. Actions touch rows by key, so the order in which view rows
are processed cannot change the result. Fixed cases cover precedence over
automatic updating, RETURNING, errors, the information schema, DROP and
RENAME of a view and statements prepared before a trigger changes."""
import random
import sqlite3
import sys

from windows import Engine

WORDS = ["p", "q", "r", "pq", ""]

VIEWS = {
    # name: (definition, [(column, kind)], key column for actions or None)
    "vs": ("SELECT id, a, b, c FROM t WHERE a IS NULL OR a < 15",
           [("id", "int"), ("a", "int"), ("b", "int"), ("c", "text")]),
    "vg": ("SELECT a AS k, COUNT(*) AS n, SUM(b) AS s FROM t GROUP BY a",
           [("k", "int"), ("n", "int"), ("s", "int")]),
    "vj": ("SELECT x.id AS id, x.a AS a, y.c AS c FROM t AS x JOIN t AS y ON y.id = x.id + 1",
           [("id", "int"), ("a", "int"), ("c", "text")]),
}


def actions(rng, view, event):
    """Actions that touch base rows by key, so row order does not matter."""
    row = "new" if event != "DELETE" else "old"
    cols = [c for c, _ in VIEWS[view][1]]
    ints = [c for c, k in VIEWS[view][1] if k == "int"]
    log = "INSERT INTO log VALUES ('%s%s', %s.%s, %s.%s)" % (
        view, event[0].lower(), row, rng.choice(ints), row, rng.choice(ints))
    if view == "vs":
        own = {
            "INSERT": ["INSERT INTO t VALUES (new.id, new.a, new.b, new.c)",
                       "UPDATE t SET b = COALESCE(new.b, 0) + 100 WHERE id = new.id"],
            "UPDATE": ["UPDATE t SET a = new.a, b = new.b, c = new.c WHERE id = old.id",
                       "UPDATE t SET b = COALESCE(new.b, old.b, 0) - 1 WHERE id = old.id",
                       "UPDATE t SET c = COALESCE(new.c, '') || 'u' WHERE id = old.id"],
            "DELETE": ["DELETE FROM t WHERE id = old.id",
                       "UPDATE t SET a = NULL WHERE id = old.id"],
        }[event]
    elif view == "vg":
        own = {
            "INSERT": ["UPDATE t SET b = new.s WHERE a = new.k",
                       "UPDATE t SET c = 'g' WHERE a = new.k"],
            "UPDATE": ["UPDATE t SET b = b + (new.s - old.s) WHERE a = old.k",
                       "UPDATE t SET c = COALESCE(c, '') || 'g' WHERE a = old.k AND new.n <> old.n"],
            "DELETE": ["DELETE FROM t WHERE a = old.k",
                       "UPDATE t SET b = NULL WHERE a = old.k"],
        }[event]
    else:
        own = {
            "INSERT": ["UPDATE t SET a = new.a WHERE id = new.id",
                       "UPDATE t SET c = new.c WHERE id = new.id + 1"],
            "UPDATE": ["UPDATE t SET a = new.a WHERE id = old.id",
                       "UPDATE t SET c = new.c WHERE id = old.id + 1"],
            "DELETE": ["DELETE FROM t WHERE id = old.id",
                       "UPDATE t SET c = NULL WHERE id = old.id + 1"],
        }[event]
    chosen = rng.sample(own, rng.randint(1, min(2, len(own))))
    if rng.random() < 0.5:
        chosen.append(log)
    rng.shuffle(chosen)
    return chosen, cols, ints


def make_trigger(rng, n, view, event):
    steps, cols, ints = actions(rng, view, event)
    when = ""
    if rng.random() < 0.3:
        row = "new" if event != "DELETE" else "old"
        when = " WHEN (%s.%s IS NULL OR %s.%s > %d)" % (row, rng.choice(ints), row, rng.choice(ints),
                                                          rng.randint(0, 15))
    name = "tr%d" % n
    head = "CREATE TRIGGER %s INSTEAD OF %s ON %s FOR EACH ROW%s" % (name, event, view, when)
    if len(steps) == 1 and rng.random() < 0.5:
        mine = "%s %s" % (head, steps[0])
    else:
        mine = "%s BEGIN ATOMIC %s; END" % (head, "; ".join(steps))
    theirs = "%s BEGIN %s; END" % (head, "; ".join(steps))
    return mine, theirs


def literal(rng, kind):
    if rng.random() < 0.15:
        return "NULL"
    return str(rng.randint(-5, 20)) if kind == "int" else "'%s'" % rng.choice(WORDS)


def int_expr(rng, cols):
    r = rng.random()
    if r < 0.3:
        return str(rng.randint(-5, 20))
    if r < 0.6 and cols:
        return rng.choice(cols)
    if r < 0.8 and cols:
        return "(%s %s %d)" % (rng.choice(cols), rng.choice("+-"), rng.randint(1, 5))
    return "COALESCE(%s, %d)" % (rng.choice(cols) if cols else "NULL", rng.randint(0, 9))


def predicate(rng, view):
    cols = VIEWS[view][1]
    ints = [c for c, k in cols if k == "int"]
    texts = [c for c, k in cols if k == "text"]
    r = rng.random()
    if r < 0.15:
        return ""
    if r < 0.3 and texts:
        return " WHERE %s %s '%s'" % (rng.choice(texts), rng.choice(["=", "<>", "<"]), rng.choice(WORDS))
    if r < 0.4:
        return " WHERE %s IS NULL" % rng.choice(ints)
    return " WHERE %s %s %d" % (rng.choice(ints), rng.choice(["<", "<=", ">", ">=", "=", "<>"]), rng.randint(-2, 18))


def statement(rng, view, event):
    cols = VIEWS[view][1]
    if event == "INSERT":
        listed = rng.random() < 0.5
        chosen = rng.sample(cols, rng.randint(1, len(cols))) if listed else cols
        if listed and cols[0][0] == "id" and cols[0] not in chosen:
            # SQLite would number a NULL INTEGER PRIMARY KEY itself.
            chosen = [cols[0]] + chosen
        rows = ["(%s)" % ", ".join(literal(rng, k) if c not in ("id",) else str(rng.randint(1, 60))
                                   for c, k in chosen) for _ in range(rng.randint(1, 3))]
        head = "INSERT INTO %s%s" % (view, " (%s)" % ", ".join(c for c, _ in chosen) if listed else "")
        return "%s VALUES %s" % (head, ", ".join(rows))
    if event == "UPDATE":
        targets = rng.sample([c for c in cols if c[0] != "id"], rng.randint(1, 2))
        ints = [c for c, k in cols if k == "int"]
        sets = ", ".join("%s = %s" % (c, int_expr(rng, ints) if k == "int" else
                                       rng.choice(["'%s'" % rng.choice(WORDS), "%s || 'x'" % c, "NULL"]))
                         for c, k in targets)
        return "UPDATE %s SET %s%s" % (view, sets, predicate(rng, view))
    return "DELETE FROM %s%s" % (view, predicate(rng, view))


def snapshot(run):
    return (sorted(run("SELECT id, a, b, c FROM t"), key=repr),
            sorted(run("SELECT tag, x, y FROM log"), key=repr))


def random_compare(path, rng):
    checks = 0
    for round_ in range(25):
        engine = Engine(path)
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT)",
                 "CREATE TABLE log (tag TEXT, x INTEGER, y INTEGER)"]
        for i in range(1, 31):
            setup.append("INSERT INTO t VALUES (%d, %s, %s, %s)" % (
                i, literal(rng, "int"), literal(rng, "int"), literal(rng, "text")))
        for name, (body, _) in VIEWS.items():
            setup.append("CREATE VIEW %s AS %s" % (name, body))
        for sql in setup:
            assert engine.run(sql) == [], sql
            oracle.execute(sql)
        events = []
        n = 0
        for view in VIEWS:
            for event in ("INSERT", "UPDATE", "DELETE"):
                for _ in range(1 if rng.random() < 0.75 else 0):
                    mine, theirs = make_trigger(rng, n, view, event)
                    n += 1
                    result = engine.run(mine)
                    assert result == [], (mine, result)
                    oracle.execute(theirs)
                    events.append((view, event))
        if not events:
            continue
        fresh = 1000
        for step in range(80):
            view, event = rng.choice(events)
            sql = statement(rng, view, event)
            result = engine.run(sql)
            try:
                oracle.execute(sql)
                failed = False
            except sqlite3.IntegrityError:
                failed = True
            if failed:
                assert isinstance(result, tuple) and result[1] == -8, (sql, result)
            else:
                assert result == [], (sql, result)
            mine = snapshot(engine.run)
            theirs = snapshot(lambda q: oracle.execute(q).fetchall())
            assert mine == theirs, (sql, mine, theirs)
            checks += 1
            if len(mine[0]) < 20:
                # Keep rows to work on: ids above any a statement writes.
                for i in range(10):
                    fresh += 1
                    refill = "INSERT INTO t VALUES (%d, %s, %s, %s)" % (
                        fresh, literal(rng, "int"), literal(rng, "int"), literal(rng, "text"))
                    assert engine.run(refill) == []
                    oracle.execute(refill)
            if len(mine[1]) > 30:
                assert engine.run("DELETE FROM log") == []
                oracle.execute("DELETE FROM log")
    return checks


def fixed_cases(engine):
    count = [0]

    def ok(sql, expected=None):
        result = engine.run(sql)
        if expected is None:
            assert isinstance(result, list), (sql, result)
        else:
            assert result == expected, (sql, result, expected)
        count[0] += 1

    def error(sql, code, message=None):
        result = engine.run(sql)
        assert isinstance(result, tuple) and result[1] == code, (sql, result)
        if message is not None:
            assert result[2] == message, (sql, result)
        count[0] += 1

    ok("CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT, dept TEXT, salary INTEGER)")
    ok("CREATE TABLE log (what TEXT, n INTEGER)")
    ok("INSERT INTO emp VALUES (1, 'ann', 'dev', 10), (2, 'bob', 'ops', 20), (3, 'cy', 'dev', 30)")
    ok("CREATE VIEW totals AS SELECT dept, SUM(salary) AS total, COUNT(*) AS n FROM emp GROUP BY dept")
    ok("CREATE VIEW names AS SELECT id, name FROM emp")
    # Without a trigger a grouped view is read-only.
    error("DELETE FROM totals", -8, "view totals is not updatable")
    ok("CREATE TRIGGER totals_del INSTEAD OF DELETE ON totals DELETE FROM emp WHERE dept = old.dept")
    ok("DELETE FROM totals WHERE n = 1 RETURNING *", [("ops", 20, 1)])
    ok("SELECT id FROM emp ORDER BY id", [(1,), (3,)])
    error("UPDATE totals SET total = 0", -8, "view totals is not updatable")
    ok("CREATE TRIGGER totals_upd INSTEAD OF UPDATE ON totals FOR EACH ROW BEGIN ATOMIC "
       "UPDATE emp SET salary = salary + (new.total - old.total) / old.n WHERE dept = old.dept; "
       "INSERT INTO log VALUES ('upd ' || new.dept, new.total); END")
    ok("UPDATE totals SET total = total + 20, dept = 'DEV' RETURNING dept, total, n", [("DEV", 60, 2)])
    ok("SELECT id, dept, salary FROM emp ORDER BY id", [(1, "dev", 20), (3, "dev", 40)])
    ok("SELECT * FROM log", [("upd DEV", 60)])
    # INSTEAD OF INSERT: unlisted columns are NULL; the statement is atomic.
    ok("CREATE TRIGGER totals_ins INSTEAD OF INSERT ON totals "
       "INSERT INTO emp VALUES (100 + new.total, 'new', new.dept, new.total)")
    ok("INSERT INTO totals (dept, total) VALUES ('hr', 5), ('qa', 6) RETURNING *", [("hr", 5, None), ("qa", 6, None)])
    error("INSERT INTO totals (dept, total) VALUES ('x', 7), ('y', 7)", -8,
          'trigger totals_ins: duplicate key value violates unique constraint "emp_pkey"')
    ok("SELECT id, dept FROM emp ORDER BY id", [(1, "dev"), (3, "dev"), (105, "hr"), (106, "qa")])
    error("INSERT INTO totals VALUES ('x', 'y', 1)", -5)
    error("INSERT INTO totals (dept, total) SELECT name, id - 100 FROM emp ORDER BY id DESC", -8,
          'trigger totals_ins: duplicate key value violates unique constraint "emp_pkey"')
    error("INSERT INTO totals (dept, total) SELECT id, name FROM emp", -5, "SELECT type differs from INSERT target")
    ok("INSERT INTO totals (dept, total) SELECT name, id + 200 FROM emp WHERE id < 2")
    ok("SELECT COUNT(*) FROM emp WHERE id = 301", [(1,)])
    # A trigger takes precedence over automatic updating, per event.
    ok("CREATE TRIGGER names_ins INSTEAD OF INSERT ON names FOR EACH ROW "
       "INSERT INTO emp VALUES (new.id, UPPER(new.name), 'auto', 0)")
    ok("INSERT INTO names VALUES (7, 'gus')")
    ok("UPDATE names SET name = 'Gus' WHERE id = 7")
    ok("SELECT name, dept FROM emp WHERE id = 7", [("Gus", "auto")])
    # WHEN chooses rows; with a trigger for the event nothing else changes them.
    error("CREATE TRIGGER names_upd INSTEAD OF UPDATE OF name ON names FOR EACH ROW "
          "INSERT INTO log VALUES ('x', 1)", -4, "INSTEAD OF UPDATE triggers have no column list")
    ok("CREATE TRIGGER names_upd INSTEAD OF UPDATE ON names FOR EACH ROW WHEN (new.name <> old.name) "
       "INSERT INTO log VALUES ('rename ' || old.name, new.id)")
    ok("UPDATE names SET name = name WHERE id = 7")
    ok("UPDATE names SET id = id WHERE id = 7")
    ok("UPDATE names SET name = 'G' WHERE id = 7")
    ok("SELECT what, n FROM log WHERE what LIKE 'rename%'", [("rename Gus", 7)])
    ok("SELECT name FROM emp WHERE id = 7", [("Gus",)])
    # Rules for INSTEAD OF triggers.
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON emp FOR EACH ROW DELETE FROM log", -5,
          "an INSTEAD OF trigger's table must be a view")
    ok("CREATE FUNCTION f(x INTEGER) RETURNS INTEGER RETURN x")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON f FOR EACH ROW DELETE FROM log", -5,
          "a trigger's table must be a base table")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON totals_del FOR EACH ROW DELETE FROM log", -5,
          "a trigger's table must be a base table")
    error("CREATE TRIGGER bad AFTER INSERT ON names FOR EACH ROW DELETE FROM log", -5,
          "a trigger's table must be a base table")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON names FOR EACH STATEMENT DELETE FROM log", -4,
          "INSTEAD OF triggers are row triggers")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON names REFERENCING NEW TABLE AS x FOR EACH ROW DELETE FROM log",
          -4, "INSTEAD OF triggers have no transition tables")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON names FOR EACH ROW BEGIN ATOMIC SET new.name = 'x'; END", -4,
          "only BEFORE INSERT or UPDATE row triggers set NEW columns")
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON names FOR EACH ROW INSERT INTO log VALUES (new.nothing, 1)", -7)
    error("INSERT INTO totals VALUES ('z', 1, 1) ON CONFLICT DO NOTHING", -4)
    error("DELETE FROM totals WHERE ROW_ID() = 1", -5)
    # INSERT does not read the view.
    ok("CREATE TABLE zeros (x INTEGER)")
    ok("INSERT INTO zeros VALUES (0)")
    ok("CREATE VIEW boom AS SELECT 1 / x AS y FROM zeros")
    ok("CREATE TRIGGER boom_ins INSTEAD OF INSERT ON boom FOR EACH ROW INSERT INTO zeros VALUES (new.y)")
    error("SELECT * FROM boom", -6)
    ok("INSERT INTO boom VALUES (5)")
    ok("SELECT x FROM zeros ORDER BY x", [(0,), (5,)])
    # Recursion through a view stops at the nesting limit.
    ok("CREATE VIEW loop AS SELECT id FROM emp")
    ok("CREATE TRIGGER loop_ins INSTEAD OF INSERT ON loop FOR EACH ROW INSERT INTO loop VALUES (new.id + 1)")
    error("INSERT INTO loop VALUES (1)", -3, "trigger loop_ins: triggers nested too deeply")
    ok("SELECT COUNT(*) FROM emp WHERE id < 100", [(3,)])
    # The information schema.
    ok("SELECT table_name, is_updatable, is_trigger_updatable, is_trigger_deletable, is_trigger_insertable_into "
       "FROM information_schema.views WHERE table_name IN ('totals', 'names', 'boom') ORDER BY 1",
       [("boom", "YES", "NO", "NO", "YES"), ("names", "YES", "YES", "NO", "YES"), ("totals", "NO", "YES", "YES", "YES")])
    ok("SELECT trigger_name, event_manipulation, action_timing, action_orientation FROM information_schema.triggers "
       "WHERE event_object_table = 'names' ORDER BY 1, 2",
       [("names_ins", "INSERT", "INSTEAD OF", "ROW"), ("names_upd", "UPDATE", "INSTEAD OF", "ROW")])
    # Renaming a view keeps its triggers; dropping it drops them.
    ok("ALTER TABLE names RENAME TO people")
    ok("INSERT INTO people VALUES (8, 'hal')")
    ok("SELECT name FROM emp WHERE id = 8", [("HAL",)])
    ok("SELECT event_object_table FROM information_schema.triggers WHERE trigger_name = 'names_ins'", [("people",)])
    ok("DROP VIEW people")
    ok("SELECT COUNT(*) FROM information_schema.triggers WHERE trigger_name LIKE 'names%'", [(0,)])
    # Replacing a view keeps its triggers.
    ok("CREATE OR REPLACE VIEW totals AS SELECT dept, SUM(salary) AS total, COUNT(*) AS n FROM emp "
       "WHERE id < 100 GROUP BY dept")
    ok("DELETE FROM totals WHERE dept = 'auto'")
    ok("SELECT COUNT(*) FROM emp WHERE dept = 'auto'", [(0,)])
    # Transactions undo what triggers did.
    ok("BEGIN")
    ok("DELETE FROM totals")
    ok("SELECT COUNT(*) FROM emp WHERE id < 100", [(0,)])
    ok("ROLLBACK")
    ok("SELECT COUNT(*) FROM emp WHERE id < 100", [(2,)])
    return count[0]


def main(path):
    rng = random.Random(20261212)
    checks = random_compare(path, rng)
    fixed = fixed_cases(Engine(path))
    print("INSTEAD OF trigger checks passed: %d random statements, %d fixed cases" % (checks, fixed))


if __name__ == "__main__":
    main(sys.argv[1])
