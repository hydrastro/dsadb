#!/usr/bin/env python3
"""Triggers (CREATE TRIGGER ... BEFORE | AFTER ...).

AFTER row triggers with WHEN conditions, UPDATE OF column lists and
actions that write log and counter tables are compared with SQLite, which
fires the same triggers, through random INSERT, UPDATE and DELETE
statements, some of which fail and must leave no trace of their triggers.
Statement triggers with OLD and NEW transition tables record aggregates
that are compared with the rows SQLite reports the statement changed.
Fixed cases cover BEFORE triggers that set NEW columns or SIGNAL, the
order triggers fire in, recursion, referential actions, MERGE and upserts,
transactions, DDL and information_schema.triggers."""
import random
import sqlite3
import sys

from windows import Engine

COLUMNS = ["a", "b", "c"]


def rows(engine, sql):
    result = engine.run(sql)
    assert isinstance(result, list), (sql, result)
    return result


def norm(rows_):
    return sorted(repr(tuple(int(v) if isinstance(v, (bool, float)) or hasattr(v, "as_tuple") else v for v in r))
                  for r in rows_)


def same_tables(engine, oracle, tables):
    import collections
    for t in tables:
        mine = norm(rows(engine, "SELECT * FROM %s" % t))
        theirs = norm(oracle.execute("SELECT * FROM %s" % t).fetchall())
        if mine != theirs:
            a, b = collections.Counter(mine), collections.Counter(theirs)
            raise AssertionError((t, "only here:", sorted((a - b).elements())[:20],
                                  "only in SQLite:", sorted((b - a).elements())[:20]))


def setup(engine, oracle):
    for db in (engine, oracle):
        run = db.run if db is engine else db.execute
        run("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT)")
        run("CREATE TABLE log1 (tag INTEGER, id INTEGER, a INTEGER, b INTEGER, c TEXT)")
        run("CREATE TABLE log2 (tag INTEGER, x INTEGER, y TEXT)")
        run("CREATE TABLE counters (k INTEGER PRIMARY KEY, v INTEGER)")
        run("CREATE TABLE stmt_log (tag INTEGER, kind TEXT, n INTEGER, total INTEGER)")
        run("INSERT INTO counters VALUES (1, 0), (2, 0), (3, 0)")


def ref(rng, side):
    return "%s.%s" % (side, rng.choice(["id", "a", "b", "c"]))


def condition(rng, sides):
    side = rng.choice(sides)
    column = rng.choice(["a", "b"])
    choice = rng.randrange(4)
    if choice == 0:
        return "%s.%s > %d" % (side, column, rng.randint(-5, 5))
    if choice == 1:
        return "%s.%s IS NULL" % (side, column)
    if choice == 2 and len(sides) == 2:
        return "old.%s <> new.%s" % (column, column)
    return "%s.c LIKE '%s%%'" % (side, rng.choice("xyz"))


def action(rng, tag, sides):
    """Actions commute, as SQLite interleaves row triggers by row and this
    engine runs each trigger for all rows in turn."""
    side = rng.choice(sides)
    kind = rng.randrange(3)
    if kind == 0:
        return "INSERT INTO log1 VALUES (%d, %s.id, %s.a, %s.b, %s.c)" % (tag, side, side, side, side)
    if kind == 1:
        other = rng.choice(sides)
        return "INSERT INTO log2 VALUES (%d, COALESCE(%s.a, 0) + COALESCE(%s.b, 0), %s.c)" % (
            tag, side, other, side)
    return "UPDATE counters SET v = v + COALESCE(%s.a, 1) WHERE k = %d" % (side, rng.randint(1, 3))


def random_trigger(rng, n):
    event = rng.choice(["INSERT", "UPDATE", "DELETE"])
    sides = {"INSERT": ["new"], "UPDATE": ["old", "new"], "DELETE": ["old"]}[event]
    of = ""
    if event == "UPDATE" and rng.random() < 0.4:
        of = " OF " + ", ".join(rng.sample(COLUMNS, rng.randint(1, 2)))
    when = "WHEN (%s) " % condition(rng, sides) if rng.random() < 0.5 else ""
    count = rng.randint(1, 3)
    steps = [action(rng, n * 10 + i, sides) for i in range(count)]
    name = "tr%d" % n
    head = "CREATE TRIGGER %s AFTER %s%s ON t FOR EACH ROW %s" % (name, event, of, when)
    theirs = head + "BEGIN " + "; ".join(steps) + "; END"
    if count == 1 and rng.random() < 0.5:
        return head + steps[0], theirs
    return head + "BEGIN ATOMIC " + "; ".join(steps) + "; END", theirs


def value(rng):
    return "NULL" if rng.random() < 0.15 else str(rng.randint(-6, 6))


def text(rng):
    return "NULL" if rng.random() < 0.15 else "'%s%d'" % (rng.choice("xyz"), rng.randint(0, 9))


def random_change(rng):
    kind = rng.randrange(3)
    if kind == 0:
        count = rng.randint(1, 4)
        ids = [rng.randint(1, 30) for _ in range(count)]
        values = ", ".join("(%d, %s, %s, %s)" % (i, value(rng), value(rng), text(rng)) for i in ids)
        return "INSERT", "INSERT INTO t VALUES " + values, None
    where = rng.choice(["id %% %d = %d" % (rng.randint(2, 4), rng.randint(0, 1)), "a > %d" % rng.randint(-3, 3),
                        "b IS NULL", "id < %d" % rng.randint(1, 30), "c LIKE 'x%'"])
    if kind == 1:
        target = rng.choice(COLUMNS[:2])
        assignments = ["%s = %s" % (target, rng.choice(["%s + 1" % target, value(rng), "b - a"]))]
        if rng.random() < 0.4:
            assignments.append("c = %s" % text(rng))
        return "UPDATE", "UPDATE t SET %s WHERE %s" % (", ".join(assignments), where), where
    return "DELETE", "DELETE FROM t WHERE %s" % where, where


def statement_triggers(engine):
    """Statement triggers whose effects are compared with transition rows taken from SQLite."""
    for event, table, alias in (("INSERT", "NEW", "nt"), ("DELETE", "OLD", "ot"), ("UPDATE", "NEW", "nt"),
                                ("UPDATE", "OLD", "ot")):
        name = "st_%s_%s" % (event.lower(), table.lower())
        tag = {"st_insert_new": 1, "st_delete_old": 2, "st_update_new": 3, "st_update_old": 4}[name]
        assert engine.run("CREATE TRIGGER %s AFTER %s ON t REFERENCING %s TABLE AS %s FOR EACH STATEMENT "
                          "INSERT INTO stmt_log SELECT %d, '%s', COUNT(*), SUM(COALESCE(a, 0)) FROM %s" % (
                              name, event, table, alias, tag, event, alias)) == []


def expected_statement_rows(oracle, kind, sql, where, inserted):
    """Transition rows of a statement, from SQLite before and after it runs."""
    if kind == "INSERT":
        return {1: [r[1] for r in inserted]}
    old = oracle.execute("SELECT id, a FROM t WHERE %s" % where).fetchall()
    if kind == "DELETE":
        return {2: [a for _, a in old]}
    oracle.execute(sql)
    new = [oracle.execute("SELECT a FROM t WHERE id = ?", (i,)).fetchone()[0] for i, _ in old]
    return {3: new, 4: [a for _, a in old]}


def random_compare(engine, oracle, rng):
    checks = 0
    tables = ["t", "log1", "log2", "counters"]
    triggers = []
    statement_triggers(engine)
    for n in range(60):
        mine, theirs = random_trigger(rng, n)
        assert engine.run(mine) == [], mine
        oracle.execute(theirs)
        triggers.append(n)
        for step in range(30):
            kind, sql, where = random_change(rng)
            inserted = []
            if kind == "INSERT":
                inserted = [tuple(int(x) if x not in ("NULL",) and not x.startswith("'") else None
                                  for x in part.strip("()").split(", ")[:2])
                            for part in sql[len("INSERT INTO t VALUES "):].split("), (")]
            result = engine.run(sql)
            try:
                oracle.execute("SAVEPOINT s")
                expected = expected_statement_rows(oracle, kind, sql, where, inserted)
                if kind != "UPDATE":
                    oracle.execute(sql)
                oracle.execute("RELEASE s")
                failed = False
            except sqlite3.IntegrityError:
                oracle.execute("ROLLBACK TO s")
                oracle.execute("RELEASE s")
                failed = True
            if failed:
                assert isinstance(result, tuple) and result[1] == -8, (sql, result)
            else:
                assert result == [], (sql, result)
                for tag, values in expected.items():
                    present = [v for v in values if v is not None]
                    oracle.execute("INSERT INTO stmt_log VALUES (?, ?, ?, ?)",
                                   (tag, kind, len(values), sum(present) if values else None))
            try:
                same_tables(engine, oracle, tables + ["stmt_log"])
            except AssertionError:
                print("after:", sql)
                raise
            checks += 1
        # Keep the logs short so comparisons stay cheap.
        for table in ("log1", "log2", "stmt_log"):
            assert engine.run("DELETE FROM %s" % table) == []
            oracle.execute("DELETE FROM %s" % table)
        if n % 10 == 9:
            # Drop a few: the survivors keep firing.
            victim = rng.choice(triggers)
            triggers.remove(victim)
            assert engine.run("DROP TRIGGER tr%d" % victim) == []
            oracle.execute("DROP TRIGGER tr%d" % victim)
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
        return result

    def error(sql, code, message=None):
        result = engine.run(sql)
        assert isinstance(result, tuple) and result[1] == code, (sql, result)
        if message:
            assert message in result[2], (sql, result)
        count[0] += 1

    ok("CREATE TABLE acct (id INTEGER PRIMARY KEY, owner TEXT, balance DECIMAL(10,2), "
       "doubled DECIMAL(12,2) GENERATED ALWAYS AS (balance * 2))")
    ok("CREATE TABLE audit (seq INTEGER, what TEXT, id INTEGER, old_balance DECIMAL(10,2), "
       "new_balance DECIMAL(10,2))")
    # BEFORE row triggers set NEW columns in order, before generated columns and CHECKs.
    ok("CREATE TRIGGER a1 BEFORE INSERT OR UPDATE ON acct FOR EACH ROW BEGIN ATOMIC "
       "SET new.owner = UPPER(new.owner); SET new.balance = COALESCE(new.balance, 0); "
       "SET new.owner = new.owner || CASE WHEN new.balance > 100 THEN '+' ELSE '' END; END")
    ok("CREATE TRIGGER a2 BEFORE UPDATE OF balance ON acct FOR EACH ROW WHEN (new.balance < 0) "
       "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'balance cannot go negative'")
    ok("INSERT INTO acct (id, owner, balance) VALUES (1, 'ada', 150), (2, 'bob', NULL)")
    ok("SELECT id, owner, balance, doubled FROM acct ORDER BY id",
       [(1, "ADA+", 150, 300), (2, "BOB", 0, 0)])
    error("UPDATE acct SET balance = -1 WHERE id = 2", -8,
          "trigger a2: balance cannot go negative (SQLSTATE 45000)")
    ok("UPDATE acct SET owner = 'x' WHERE balance < 0", [])
    # Only a SET list naming balance fires a2: owner alone does not.
    ok("CREATE TABLE fired (name TEXT)")
    ok("CREATE TRIGGER a3 AFTER UPDATE OF balance ON acct FOR EACH ROW INSERT INTO fired VALUES ('a3')")
    ok("UPDATE acct SET owner = 'carl' WHERE id = 2")
    ok("SELECT COUNT(*) FROM fired", [(0,)])
    ok("UPDATE acct SET balance = balance WHERE id = 2")
    ok("SELECT COUNT(*) FROM fired", [(1,)])
    # AFTER triggers of one event fire in the order they were created
    # (T218), whatever their names; each sees the others' work.
    ok("CREATE TABLE seq (n INTEGER)")
    ok("CREATE TRIGGER z_first AFTER DELETE ON acct FOR EACH ROW INSERT INTO seq VALUES (1)")
    ok("CREATE TRIGGER b_last AFTER DELETE ON acct FOR EACH ROW INSERT INTO seq SELECT COUNT(*) * 10 FROM seq")
    ok("DELETE FROM acct WHERE id = 2")
    ok("SELECT n FROM seq ORDER BY n", [(1,), (10,)])
    ok("SELECT trigger_name, action_order FROM information_schema.triggers "
       "WHERE event_object_table = 'acct' AND event_manipulation = 'DELETE' ORDER BY action_order",
       [("z_first", 1), ("b_last", 2)])
    # Transition rows default to NEW and OLD; REFERENCING renames them.
    ok("CREATE TRIGGER a4 AFTER UPDATE ON acct REFERENCING OLD ROW AS before_row NEW ROW AS after_row "
       "FOR EACH ROW INSERT INTO audit VALUES (4, 'update', after_row.id, before_row.balance, after_row.balance)")
    ok("UPDATE acct SET balance = balance + 1")
    ok("SELECT seq, what, id, old_balance, new_balance FROM audit", [(4, "update", 1, 150, 151)])
    error("CREATE TRIGGER bad AFTER UPDATE ON acct REFERENCING OLD ROW AS o FOR EACH ROW "
          "INSERT INTO audit VALUES (0, 'x', old.id, NULL, NULL)", -7)
    # Statement triggers fire once, with or without rows.
    ok("CREATE TABLE counts (n INTEGER)")
    ok("CREATE TRIGGER a5 AFTER DELETE ON acct FOR EACH STATEMENT INSERT INTO counts VALUES (1)")
    ok("DELETE FROM acct WHERE id = 99")
    ok("SELECT COUNT(*) FROM counts", [(1,)])
    ok("CREATE TRIGGER a6 BEFORE DELETE ON acct SIGNAL SQLSTATE '45001' SET MESSAGE_TEXT = 'read only'")
    error("DELETE FROM acct", -8, "trigger a6: read only (SQLSTATE 45001)")
    ok("SELECT COUNT(*) FROM counts", [(1,)])
    ok("DROP TRIGGER a6")
    # A failing trigger undoes the whole statement, in and out of transactions.
    ok("CREATE TABLE strict (v INTEGER CHECK (v > 0))")
    ok("CREATE TRIGGER a7 AFTER INSERT ON acct FOR EACH ROW INSERT INTO strict VALUES (new.balance)")
    error("INSERT INTO acct (id, owner, balance) VALUES (5, 'e', 5), (6, 'f', 0)", -8)
    ok("SELECT COUNT(*) FROM acct WHERE id IN (5, 6)", [(0,)])
    ok("SELECT COUNT(*) FROM strict", [(0,)])
    ok("BEGIN")
    ok("INSERT INTO acct (id, owner, balance) VALUES (5, 'e', 5)")
    error("INSERT INTO acct (id, owner, balance) VALUES (6, 'f', 0)", -8)
    ok("SAVEPOINT s")
    ok("INSERT INTO acct (id, owner, balance) VALUES (7, 'g', 7)")
    ok("ROLLBACK TO SAVEPOINT s")
    ok("COMMIT")
    ok("SELECT id FROM acct ORDER BY id", [(1,), (5,)])
    ok("SELECT v FROM strict", [(5,)])
    # Recursion stops at the nesting limit.
    ok("CREATE TABLE chain (n INTEGER)")
    ok("CREATE TRIGGER c1 AFTER INSERT ON chain FOR EACH ROW WHEN (new.n < 10) INSERT INTO chain VALUES (new.n + 1)")
    ok("INSERT INTO chain VALUES (1)")
    ok("SELECT COUNT(*), MAX(n) FROM chain", [(10, 10)])
    ok("CREATE TRIGGER c2 AFTER INSERT ON chain FOR EACH ROW INSERT INTO chain VALUES (new.n)")
    error("INSERT INTO chain VALUES (100)", -3, "nested too deeply")
    ok("SELECT COUNT(*) FROM chain", [(10,)])
    ok("DROP TRIGGER c2")
    # Referential actions fire the child's row triggers.
    ok("CREATE TABLE parent (id INTEGER PRIMARY KEY)")
    ok("CREATE TABLE child (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES parent(id) "
       "ON DELETE CASCADE ON UPDATE SET NULL)")
    ok("CREATE TABLE child_log (what TEXT, id INTEGER, pid INTEGER)")
    ok("CREATE TRIGGER k1 AFTER DELETE ON child FOR EACH ROW INSERT INTO child_log VALUES ('delete', old.id, old.pid)")
    ok("CREATE TRIGGER k2 AFTER UPDATE ON child FOR EACH ROW INSERT INTO child_log VALUES ('update', new.id, new.pid)")
    ok("CREATE TRIGGER k3 AFTER UPDATE OF pid ON child FOR EACH ROW INSERT INTO child_log VALUES ('pid', new.id, old.pid)")
    # Statement triggers fire for the statement's own table only, not for referential actions.
    ok("CREATE TRIGGER k4 AFTER DELETE ON child FOR EACH STATEMENT INSERT INTO child_log VALUES ('stmt', 0, 0)")
    ok("INSERT INTO parent VALUES (1), (2)")
    ok("INSERT INTO child VALUES (10, 1), (11, 1), (20, 2)")
    ok("DELETE FROM parent WHERE id = 1")
    ok("UPDATE parent SET id = 3 WHERE id = 2")
    ok("SELECT what, id, pid FROM child_log ORDER BY what, id",
       [("delete", 10, 1), ("delete", 11, 1), ("pid", 20, 2), ("update", 20, None)])
    # Statement triggers belong to their table: acct's did not fire.
    ok("SELECT COUNT(*) FROM counts", [(1,)])
    # MERGE and INSERT ... ON CONFLICT fire the events they cause.
    ok("CREATE TABLE inv (id INTEGER PRIMARY KEY, qty INTEGER)")
    ok("CREATE TABLE inv_log (what TEXT, id INTEGER, qty INTEGER)")
    for event, row in (("INSERT", "new"), ("UPDATE", "new"), ("DELETE", "old")):
        ok("CREATE TRIGGER inv_%s AFTER %s ON inv FOR EACH ROW INSERT INTO inv_log VALUES ('%s', %s.id, %s.qty)" % (
            event.lower(), event, event.lower(), row, row))
    ok("INSERT INTO inv VALUES (1, 1), (2, 2)")
    ok("MERGE INTO inv AS t USING (VALUES (1, 10), (3, 30), (2, 0)) AS s(id, qty) ON t.id = s.id "
       "WHEN MATCHED AND s.qty = 0 THEN DELETE WHEN MATCHED THEN UPDATE SET qty = s.qty "
       "WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.qty)")
    ok("INSERT INTO inv VALUES (3, 5), (4, 4) ON CONFLICT (id) DO UPDATE SET qty = excluded.qty * 2")
    ok("SELECT what, id, qty FROM inv_log ORDER BY what, id, qty",
       [("delete", 2, 2), ("insert", 1, 1), ("insert", 2, 2), ("insert", 3, 30), ("insert", 4, 4),
        ("update", 1, 10), ("update", 3, 10)])
    # MERGE runs BEFORE row triggers for each action and honours UPDATE OF.
    ok("CREATE TABLE m (id INTEGER PRIMARY KEY, qty INTEGER, note TEXT)")
    ok("CREATE TABLE m_log (id INTEGER, qty INTEGER)")
    ok("CREATE TRIGGER m1 BEFORE INSERT OR UPDATE ON m FOR EACH ROW SET new.note = COALESCE(new.note, '') || '*'")
    ok("CREATE TRIGGER m2 BEFORE DELETE ON m FOR EACH ROW WHEN (old.qty = 13) "
       "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'row 13 stays'")
    ok("CREATE TRIGGER m3 AFTER UPDATE OF qty ON m FOR EACH ROW INSERT INTO m_log VALUES (new.id, new.qty)")
    ok("INSERT INTO m VALUES (1, 1, 'a'), (2, 13, 'b'), (3, 3, 'c')")
    ok("MERGE INTO m USING (VALUES (1, 'x'), (4, 'y')) AS s(id, note) ON m.id = s.id "
       "WHEN MATCHED THEN UPDATE SET note = s.note WHEN NOT MATCHED THEN INSERT (id, qty, note) VALUES (s.id, 0, s.note)")
    ok("SELECT id, qty, note FROM m ORDER BY id",
       [(1, 1, "x*"), (2, 13, "b*"), (3, 3, "c*"), (4, 0, "y*")])
    ok("SELECT COUNT(*) FROM m_log", [(0,)])
    ok("MERGE INTO m USING (VALUES (3, 30)) AS s(id, qty) ON m.id = s.id WHEN MATCHED THEN UPDATE SET qty = s.qty")
    ok("SELECT id, qty FROM m_log", [(3, 30)])
    error("MERGE INTO m USING (VALUES (2)) AS s(id) ON m.id = s.id WHEN MATCHED THEN DELETE", -8, "row 13 stays")
    ok("SELECT COUNT(*) FROM m", [(4,)])
    error("DELETE FROM m WHERE qty > 10", -8, "row 13 stays")
    ok("DELETE FROM m WHERE id = 4")
    ok("SELECT COUNT(*) FROM m", [(3,)])
    # An upsert runs the BEFORE INSERT trigger on the proposed row, then BEFORE UPDATE.
    ok("INSERT INTO m VALUES (1, 5, NULL), (5, 5, 'n') ON CONFLICT (id) DO UPDATE SET qty = excluded.qty")
    ok("SELECT id, qty, note FROM m WHERE id IN (1, 5) ORDER BY id", [(1, 5, "x**"), (5, 5, "n*")])
    ok("SELECT id, qty FROM m_log ORDER BY id", [(1, 5), (3, 30)])
    ok("INSERT INTO m VALUES (1, 6, NULL) ON CONFLICT (id) DO UPDATE SET note = 'u'")
    ok("SELECT id, qty, note FROM m WHERE id = 1", [(1, 5, "u*")])
    ok("SELECT COUNT(*) FROM m_log", [(2,)])
    # Transition tables are read-only and visible in WHEN.
    ok("CREATE TABLE big_inserts (n INTEGER)")
    # A transition table hides a view of the same name.
    ok("CREATE VIEW added AS SELECT 999 AS id, 999 AS qty")
    ok("CREATE TRIGGER inv_big AFTER INSERT ON inv REFERENCING NEW TABLE AS added FOR EACH STATEMENT "
       "WHEN ((SELECT COUNT(*) FROM added) > 1) INSERT INTO big_inserts SELECT COUNT(*) FROM added")
    ok("INSERT INTO inv VALUES (5, 5)")
    ok("INSERT INTO inv VALUES (6, 6), (7, 7), (8, 8)")
    ok("SELECT n FROM big_inserts", [(3,)])
    error("CREATE TRIGGER bad AFTER INSERT ON inv REFERENCING NEW TABLE AS added FOR EACH STATEMENT "
          "DELETE FROM added", -5, "transition table")
    # Definitions are checked when created.
    error("CREATE TRIGGER bad AFTER INSERT ON nowhere FOR EACH ROW DELETE FROM inv", -7)
    error("CREATE TRIGGER bad BEFORE INSERT ON inv FOR EACH ROW DELETE FROM inv", -4, "cannot change data")
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW SET new.qty = 1", -4)
    error("CREATE TRIGGER bad BEFORE DELETE ON inv FOR EACH ROW SET new.qty = 1", -4)
    error("CREATE TRIGGER bad BEFORE INSERT ON inv FOR EACH ROW SET new.qty = 'x'", -5)
    error("CREATE TRIGGER bad BEFORE INSERT ON inv FOR EACH ROW SET new.nothing = 1", -7)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW WHEN (new.qty) DELETE FROM inv", -5)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW INSERT INTO inv_log VALUES ('x', old.id, 1)", -7)
    error("CREATE TRIGGER bad AFTER UPDATE OF nothing ON inv FOR EACH ROW DELETE FROM inv", -7)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW INSERT INTO inv_log VALUES ('x', new.nothing, 1)", -7)
    error("CREATE TRIGGER bad AFTER INSERT ON inv REFERENCING OLD ROW AS o FOR EACH ROW DELETE FROM inv", -4)
    error("CREATE TRIGGER bad AFTER DELETE ON inv REFERENCING NEW TABLE AS n DELETE FROM inv", -4)
    error("CREATE TRIGGER bad BEFORE INSERT ON inv REFERENCING NEW TABLE AS n SIGNAL SQLSTATE '45000'", -4)
    error("CREATE TRIGGER bad AFTER INSERT ON inv REFERENCING NEW ROW AS n DELETE FROM inv", -4)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW SELECT 1", -4)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW DELETE FROM inv RETURNING id", -4)
    error("CREATE TRIGGER bad INSTEAD OF INSERT ON inv FOR EACH ROW DELETE FROM inv", -5)
    error("CREATE TRIGGER bad AFTER INSERT OR INSERT ON inv DELETE FROM inv", -4)
    error("CREATE TRIGGER bad AFTER INSERT ON inv FOR EACH ROW SIGNAL SQLSTATE '123'", -4)
    error("CREATE TRIGGER inv_big AFTER INSERT ON inv DELETE FROM inv", -8, "already exists")
    # A trigger may have its table's name, as in PostgreSQL; ON tells them apart.
    ok("CREATE TRIGGER inv AFTER INSERT ON inv DELETE FROM inv")
    error("DROP TRIGGER inv", -8, "not a trigger")
    ok("DROP TRIGGER inv ON inv")
    ok("CREATE VIEW inv_view AS SELECT * FROM inv")
    error("CREATE TRIGGER bad AFTER INSERT ON inv_view FOR EACH ROW DELETE FROM inv", -5, "base table")
    # Kinds stay apart.
    error("DROP TABLE inv_big", -8, "DROP TRIGGER")
    error("DROP TRIGGER inv", -8, "not a trigger")
    error("SELECT * FROM inv_big", -5, "not a table")
    error("INSERT INTO inv_big VALUES (1)", -5)
    ok("DROP TRIGGER IF EXISTS nothing_here")
    # Renaming a table keeps its triggers; dropping it drops them.
    ok("ALTER TABLE inv RENAME TO stock")
    ok("SELECT DISTINCT event_object_table FROM information_schema.triggers WHERE trigger_name LIKE 'inv%'",
       [("stock",)])
    ok("INSERT INTO stock VALUES (9, 9)")
    ok("SELECT COUNT(*) FROM inv_log WHERE id = 9", [(1,)])
    ok("BEGIN")
    ok("DROP TABLE stock")
    ok("SELECT COUNT(*) FROM information_schema.triggers WHERE trigger_name LIKE 'inv%'", [(0,)])
    ok("ROLLBACK")
    ok("SELECT COUNT(*) FROM information_schema.triggers WHERE trigger_name LIKE 'inv%'", [(4,)])
    ok("DROP TABLE stock")
    ok("SELECT COUNT(*) FROM information_schema.triggers WHERE trigger_name LIKE 'inv%'", [(0,)])
    # information_schema.triggers: one row per event.
    ok("SELECT trigger_name, event_manipulation, event_object_table, action_condition, action_orientation, "
       "action_timing, action_reference_old_row, action_reference_new_row FROM information_schema.triggers "
       "WHERE trigger_name IN ('a1', 'a2', 'a4') ORDER BY 1, 2",
       [("a1", "INSERT", "acct", None, "ROW", "BEFORE", "old", "new"),
        ("a1", "UPDATE", "acct", None, "ROW", "BEFORE", "old", "new"),
        ("a2", "UPDATE", "acct", "new.balance < 0", "ROW", "BEFORE", "old", "new"),
        ("a4", "UPDATE", "acct", None, "ROW", "AFTER", "before_row", "after_row")])
    ok("SELECT action_statement FROM information_schema.triggers WHERE trigger_name = 'a5'",
       [("INSERT INTO counts VALUES (1)",)])
    ok("SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE 'a_'", [(0,)])
    # A referential action sets only the referencing columns.
    ok("CREATE TABLE boss (id INTEGER PRIMARY KEY)")
    ok("CREATE TABLE crew (id INTEGER PRIMARY KEY, boss INTEGER REFERENCES boss (id) ON DELETE SET NULL "
       "ON UPDATE CASCADE, pay INTEGER)")
    ok("CREATE TABLE crew_log (what TEXT)")
    ok("CREATE TRIGGER crew_pay AFTER UPDATE OF pay ON crew FOR EACH ROW INSERT INTO crew_log VALUES ('pay')")
    ok("CREATE TRIGGER crew_boss AFTER UPDATE OF boss ON crew FOR EACH ROW INSERT INTO crew_log VALUES ('boss')")
    ok("INSERT INTO boss VALUES (1), (2)")
    ok("INSERT INTO crew VALUES (1, 1, 10), (2, 2, 20)")
    ok("UPDATE boss SET id = 3 WHERE id = 1")
    ok("DELETE FROM boss WHERE id = 2")
    ok("UPDATE crew SET pay = 11 WHERE id = 1")
    ok("SELECT what FROM crew_log", [("boss",), ("boss",), ("pay",)])
    return count[0]


def main(path):
    rng = random.Random(20261213)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:", isolation_level=None)
    setup(engine, oracle)
    checks = random_compare(engine, oracle, rng)
    fixed = fixed_cases(Engine(path))
    print("trigger checks passed: %d random statements, %d fixed cases" % (checks, fixed))


if __name__ == "__main__":
    main(sys.argv[1])
