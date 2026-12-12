"""UPDATE ... FROM and DELETE ... USING (PostgreSQL's joined forms, and
MySQL's UPDATE t JOIN u ON c SET ..., DELETE t FROM t [LEFT] JOIN u ...
and DELETE FROM t USING t JOIN u ...): a
target row changes when a row of the FROM (USING) items joins it under
WHERE, an UPDATE taking that row's values. Random tables and statements
(one or two FROM items, joins and derived tables among them, aliases,
parameters in SET, FROM and WHERE, RETURNING) are compared with SQLite,
whose UPDATE ... FROM has the same meaning (DELETE ... USING against
DELETE ... WHERE EXISTS); every row of the FROM items joins a target row
at most once, so the values are the same on both. Then the rules."""
import glob
import importlib.util
import os
import random
import sqlite3
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 150

checks = 0
statements = 0


def key(row):
    return tuple((v is None, v if v is not None else 0) for v in row)


def contents(engine, table):
    rows = engine.execute("SELECT * FROM %s" % table)
    if not isinstance(rows, list):
        rows = rows.fetchall()
    return sorted([tuple(r) for r in rows], key=key)


def statement(rng):
    """(dsadb SQL, SQLite SQL, parameters, kind)."""
    p = []
    shape = rng.randint(0, 9)
    alias = rng.choice(["t", "z"])
    target = "t" if alias == "t" else "t AS z"
    cond = []
    if rng.random() < 0.5:
        cond.append("u.x > ?")
        p_cond = [rng.randint(-5, 25)]
    else:
        p_cond = []
    if rng.random() < 0.3:
        cond.append("%s.a IS NOT NULL" % alias)
    if shape <= 3:
        # One FROM item keyed by u.k (unique): one row joins at most.
        if shape == 0:
            sets = "a = u.x"
            p_set = []
        elif shape == 1:
            sets = "a = u.x + ?, s = u.y"
            p_set = [rng.randint(-3, 3)]
        elif shape == 2:
            sets = "(a, s) = (u.x * 2, COALESCE(u.y, 'none'))"
            p_set = []
        else:
            sets = "s = ?, a = %s.a + 1" % alias
            p_set = [rng.choice(["p", "q"])]
        where = " AND ".join(["u.k = %s.b" % alias] + cond)
        sql = "UPDATE %s SET %s FROM u WHERE %s" % (target, sets, where)
        return sql, sql, p_set + p_cond, "update"
    if shape == 4:
        # Two FROM items, each joined on a unique key.
        where = " AND ".join(["u.k = %s.b" % alias, "w.k = u.x"] + cond)
        sql = "UPDATE %s SET a = w.z FROM u, w WHERE %s" % (target, where)
        return sql, sql, p_cond, "update"
    if shape == 5:
        # A join and a derived table in FROM.
        cond = [c.replace("u.x", "q.m") for c in cond]
        sql = ("UPDATE %s SET a = q.m FROM (SELECT k, MAX(z) AS m FROM w GROUP BY k) AS q "
               "WHERE q.k = %s.b%s" % (target, alias, "".join(" AND " + c for c in cond)))
        return sql, sql, p_cond, "update"
    if shape >= 7:
        # MySQL's DELETE t FROM t JOIN u ..., LEFT JOIN ... IS NULL, and
        # DELETE FROM t USING t JOIN u ...: SQLite deletes the rows whose
        # ids the join returns.
        kind = rng.choice(["JOIN", "LEFT JOIN"]) if shape != 9 else "JOIN"
        on = "u.k = %s.b" % alias
        if cond and rng.random() < 0.5:
            on += " AND " + cond.pop(0)
            p_on, p_cond = p_cond[:1] if "?" in on else [], p_cond[1:] if "?" in on else p_cond
        else:
            p_on = []
        if kind == "LEFT JOIN" and rng.random() < 0.6:
            cond = ["u.k IS NULL"] + cond
        where = (" WHERE " + " AND ".join(cond)) if cond else ""
        items = "%s %s u ON %s%s" % (target, kind, on, where)
        if shape == 9:
            sql = "DELETE FROM %s USING %s" % (alias, items)
        else:
            sql = "DELETE %s%s FROM %s" % (alias, rng.choice(["", ".*"]), items)
        lite = "DELETE FROM t WHERE id IN (SELECT %s.id FROM %s)" % (alias, items)
        return sql, lite, p_on + p_cond, "mysql_delete"
    # DELETE ... USING
    where = " AND ".join(["u.k = %s.b" % alias] + cond)
    sql = "DELETE FROM %s USING u WHERE %s" % (target, where)
    lite = "DELETE FROM %s WHERE EXISTS (SELECT 1 FROM u WHERE %s)" % (target, where)
    return sql, lite, p_cond, "delete"


def check_round(seed):
    global checks, statements
    rng = random.Random(seed)
    db = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    ddl = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, s VARCHAR(12))",
           "CREATE TABLE u (k INTEGER PRIMARY KEY, x INTEGER, y VARCHAR(12))",
           "CREATE TABLE w (k INTEGER PRIMARY KEY, z INTEGER)"]
    for sql in ddl:
        db.execute(sql)
        lite.execute(sql)
    rows = {"t": [(i, rng.choice([None, 0, 1, 5, 9]), rng.choice([None] + list(range(12))),
                   rng.choice([None, "a", "b"])) for i in range(rng.randint(0, 40))],
            "u": [(k, rng.choice([None] + list(range(20))), rng.choice([None, "x", "yy"]))
                  for k in rng.sample(range(14), rng.randint(0, 12))],
            "w": [(k, rng.randint(-50, 50)) for k in rng.sample(range(20), rng.randint(0, 15))]}
    for table, data in rows.items():
        for row in data:
            marks = ", ".join("?" * len(row))
            db.execute("INSERT INTO %s VALUES (%s)" % (table, marks), row)
            lite.execute("INSERT INTO %s VALUES (%s)" % (table, marks), row)
    for _ in range(8):
        sql, lite_sql, params, kind = statement(rng)
        returning = rng.random() < 0.4 and kind != "mysql_delete"
        alias = "z" if "t AS z" in sql else "t"
        if returning:
            sql += " RETURNING %s.id, %s.a" % (alias, alias)
            lite_sql += " RETURNING id, a"
        got = db.execute(sql, tuple(params))
        changed = db.changes
        cursor = lite.execute(lite_sql, tuple(params))
        want = cursor.fetchall()
        if returning:
            assert sorted(got, key=key) == sorted([tuple(r) for r in want], key=key), (sql, params, got, want)
        assert changed == cursor.rowcount, (sql, params, changed, cursor.rowcount)
        for table in ("t", "u", "w"):
            a, b = contents(db, table), contents(lite, table)
            assert a == b, (sql, params, table, a[:8], b[:8])
        checks += 1
        statements += 1
    # The count of changed rows is the number of target rows joined.
    db.execute("UPDATE t SET a = 1 FROM u WHERE u.k = t.b")
    n = db.changes
    want = len(db.execute("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.b)"))
    assert n == want, (n, want)
    checks += 1


def rules():
    global checks
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, s VARCHAR(10))")
    db.execute("CREATE TABLE u (k INTEGER, x INTEGER, y VARCHAR(10))")
    db.execute("INSERT INTO t VALUES (1, 0, 'p'), (2, 0, 'q'), (3, 0, 'r')")
    db.execute("INSERT INTO u VALUES (1, 10, 'one'), (2, 20, 'two'), (2, 20, 'two'), (9, 90, 'nine')")

    def same(sql, want, args=()):
        global checks
        got = db.execute(sql, args)
        assert got == want, (sql, got, want)
        checks += 1

    def fails(sql, state, args=()):
        global checks
        try:
            db.execute(sql, args)
        except dsadb.Error as error:
            assert error.sqlstate == state, (sql, error.sqlstate, str(error))
            checks += 1
            return
        raise AssertionError("no error: " + sql)

    # Two rows join t.id = 2: the row changes once.
    same("UPDATE t SET a = u.x FROM u WHERE u.k = t.id RETURNING id, a", [(1, 10), (2, 20)])
    assert db.changes == 2
    same("SELECT * FROM t ORDER BY id", [(1, 10, 'p'), (2, 20, 'q'), (3, 0, 'r')])
    # Parameters keep their places: SET's, then FROM's and WHERE's.
    same("UPDATE t SET a = u.x + ?, s = ? FROM u WHERE u.k = t.id AND u.x > ? RETURNING id, a, s",
         [(2, 120, 'big')], (100, 'big', 15))
    same("UPDATE t SET a = ? FROM (SELECT k FROM u WHERE x < ?) AS q WHERE q.k = t.id RETURNING id, a",
         [(1, 7)], (7, 15))
    same("UPDATE t AS z SET (a, s) = (u.x, u.y) FROM u WHERE u.k = z.id AND z.id = 1 RETURNING z.s", [('one',)])
    same("UPDATE t SET a = 5 FROM u WHERE FALSE", [])
    assert db.changes == 0
    checks += 2
    # SET reads the target's own columns too.
    same("UPDATE t SET a = a + u.x FROM u WHERE u.k = t.id AND t.id = 1 RETURNING a", [(20,)])
    # A FROM item joined to another.
    same("UPDATE t SET s = v.y FROM u JOIN u AS v ON v.k = u.k AND v.x = u.x WHERE u.k = t.id AND t.id = 1 "
         "RETURNING s", [('one',)])
    same("DELETE FROM t USING u WHERE u.k = t.id AND u.y = ? RETURNING id", [(2,)], ('two',))
    same("DELETE FROM t AS q USING u, u AS v WHERE u.k = q.id AND v.k = 9", [])
    same("SELECT id FROM t ORDER BY id", [(3,)])
    # Without WHERE every target row joins every FROM row.
    db.execute("INSERT INTO t VALUES (4, 0, 'x')")
    same("UPDATE t SET a = 9 FROM u RETURNING id", [(3,), (4,)])
    same("DELETE FROM t USING (SELECT 1 AS one) AS d WHERE t.id = 4 RETURNING id", [(4,)])
    # Through an updatable view.
    db.execute("CREATE VIEW tv AS SELECT id, a FROM t WHERE id > 0")
    same("UPDATE tv SET a = u.x FROM u WHERE u.k = 9 AND tv.id = 3 RETURNING id, a", [(3, 90)])
    # Inside a transaction, undone.
    db.execute("BEGIN")
    db.execute("DELETE FROM t USING u WHERE u.k = 9")
    same("SELECT COUNT(*) FROM t", [(0,)])
    db.execute("ROLLBACK")
    same("SELECT COUNT(*) FROM t", [(1,)])
    # Triggers see the joined rows only.
    db.execute("CREATE TABLE log (id INTEGER)")
    db.execute("CREATE TRIGGER tr AFTER UPDATE ON t FOR EACH ROW INSERT INTO log VALUES (NEW.id)")
    db.execute("INSERT INTO t VALUES (9, 0, 'n')")
    db.execute("UPDATE t SET a = 1 FROM u WHERE u.k = t.id")
    same("SELECT id FROM log ORDER BY id", [(9,)])
    fails("UPDATE t SET a = DEFAULT FROM u WHERE u.k = t.id", "0A000")
    fails("UPDATE t SET a = 1 FROM u WHERE CURRENT OF c", "0A000")
    fails("UPDATE t SET (a, s) = (SELECT 1, 'x') FROM u", "0A000")
    fails("UPDATE t SET a = 1 FROM", "42601")
    fails("DELETE FROM t USING WHERE TRUE", "42601")
    fails("UPDATE t SET a = 1 FROM nothing WHERE nothing.k = t.id", "42P01")
    fails("UPDATE t SET a = nothing.k FROM u WHERE u.k = t.id", "42703")
    # MySQL's joined targets: UPDATE t JOIN u ON c SET ..., UPDATE t, u SET ...
    db.execute("CREATE TABLE m (id INTEGER PRIMARY KEY, a INTEGER)")
    db.execute("CREATE TABLE n (k INTEGER, x INTEGER)")
    db.execute("CREATE TABLE o (k INTEGER, z INTEGER)")
    db.execute("INSERT INTO m VALUES (1, 0), (2, 0), (3, 0)")
    db.execute("INSERT INTO n VALUES (1, 10), (2, 20)")
    db.execute("INSERT INTO o VALUES (10, 100), (20, 200)")
    same("UPDATE m JOIN n ON n.k = m.id SET m.a = n.x WHERE n.x > ? RETURNING id, a", [(2, 20)], (15,))
    same("UPDATE m INNER JOIN n ON n.k = m.id SET m.a = n.x + ? RETURNING id, a", [(1, 11), (2, 21)], (1,))
    same("UPDATE m AS z JOIN n ON n.k = z.id JOIN o ON o.k = n.x SET z.a = o.z RETURNING id, a",
         [(1, 100), (2, 200)])
    same("UPDATE m, n SET m.a = n.x * 3 WHERE n.k = m.id AND m.id = ? RETURNING id, a", [(1, 30)], (1,))
    same("UPDATE m CROSS JOIN o SET a = o.z WHERE o.k = 20 AND m.id = 3 RETURNING id, a", [(3, 200)])
    fails("UPDATE m LEFT JOIN n ON n.k = m.id SET m.a = 0", "0A000")
    fails("UPDATE m JOIN n ON n.k = m.id AND n.x > ? SET m.a = 0", "0A000", (1,))
    # A SET target may name its table (MySQL, SQL Server, MERGE).
    same("UPDATE m SET m.a = 7 WHERE id = 1 RETURNING a", [(7,)])
    same("UPDATE m AS q SET q.a = 8 WHERE id = 1 RETURNING a", [(8,)])
    fails("UPDATE m AS q SET m.a = 8", "42703")
    fails("UPDATE m SET n.a = 8", "42703")
    db.execute("MERGE INTO m USING n ON m.id = n.k WHEN MATCHED THEN UPDATE SET m.a = n.x + 1")
    same("SELECT a FROM m ORDER BY id", [(11,), (21,), (200,)])
    # Unchanged meaning without FROM: IS DISTINCT FROM is no FROM list.
    same("UPDATE t SET s = 'd' WHERE a IS DISTINCT FROM 1 RETURNING id", [(3,)])
    same("UPDATE t SET a = CASE WHEN a IS NOT DISTINCT FROM 1 THEN 2 ELSE 3 END WHERE id = 9 RETURNING a", [(2,)])


def main():
    rules()
    for seed in range(ROUNDS):
        check_round(seed)
    print("UPDATE ... FROM and DELETE ... USING: %d statements compared with SQLite, %d checks" % (statements, checks))


main()
