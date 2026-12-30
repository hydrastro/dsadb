#!/usr/bin/env python3
"""Updatable views (SQL:2023 simply updatable views) and WITH CHECK OPTION.

Random chains of views over one base table, with renamed, reordered,
duplicated and computed columns, conditions and LOCAL or CASCADED check
options. Random INSERT, UPDATE and DELETE statements through them, with
RETURNING, subqueries and correlated references, are compared with SQLite
running the equivalent statements on the base table: view columns expand
to base-table expressions, the views' conditions join each WHERE, and a
new row that a check option rejects makes the statement fail and leaves
the table unchanged. Fixed cases cover errors, the information schema,
triggers on the base table and transactions."""
import random
import sqlite3
import sys

from windows import Engine

INT, TEXT = "int", "text"
BASE = [("id", INT), ("a", INT), ("b", INT), ("c", TEXT)]
WORDS = ["p", "q", "r", "pq", "qr", ""]


class Rel:
    """The base table (parent None) or a view over a parent relation."""

    def __init__(self, name, columns, parent=None, items=None, where=None, kind=0):
        self.name = name
        self.columns = columns          # [(name, type)]
        self.parent = parent
        self.items = items              # name -> expression over the parent's columns
        self.where = where              # condition over the parent's columns
        self.kind = kind                # 0 none, 1 LOCAL, 2 CASCADED

    def types(self):
        return dict(self.columns)

    def base(self, name, q):
        """SQL over the base table, columns qualified by q, for a column."""
        if self.parent is None:
            return q + name
        return render(self.items[name], lambda n: self.parent.base(n, q))

    def updatable(self, name):
        """The base column a view column shows, or None when computed."""
        if self.parent is None:
            return name
        expr = self.items[name]
        return self.parent.updatable(expr[1]) if expr[0] == "col" else None

    def conds(self, q):
        """Every level's condition over the base table, innermost first."""
        if self.parent is None:
            return []
        own = [render(self.where, lambda n: self.parent.base(n, q))] if self.where else []
        return self.parent.conds(q) + own

    def checks(self, q):
        if self.parent is None:
            return []
        own = [render(self.where, lambda n: self.parent.base(n, q))] if self.where else []
        if self.kind == 2:
            return self.conds(q)
        return self.parent.checks(q) + (own if self.kind == 1 else [])


def render(e, col):
    op = e[0]
    if op == "col":
        return "(%s)" % col(e[1])
    if op == "int":
        return "(%d)" % e[1] if e[1] < 0 else str(e[1])
    if op == "text":
        return "'%s'" % e[1]
    if op == "null":
        return "CAST(NULL AS %s)" % ("INTEGER" if e[1] == INT else "TEXT")
    if op in ("+", "-", "*", "||"):
        return "(%s %s %s)" % (render(e[1], col), op, render(e[2], col))
    if op in ("coalesce", "abs", "upper"):
        return "%s(%s)" % (op.upper(), ", ".join(render(x, col) for x in e[1:]))
    if op == "case":
        return "(CASE WHEN %s THEN %s ELSE %s END)" % tuple(render(x, col) for x in e[1:])
    if op == "cmp":
        return "(%s %s %s)" % (render(e[2], col), e[1], render(e[3], col))
    if op in ("and", "or"):
        return "(%s %s %s)" % (render(e[1], col), op.upper(), render(e[2], col))
    if op == "not":
        return "(NOT %s)" % render(e[1], col)
    if op == "isnull":
        return "(%s IS NULL)" % render(e[1], col)
    if op == "notnull":
        return "(%s IS NOT NULL)" % render(e[1], col)
    if op == "between":
        return "(%s BETWEEN %s AND %s)" % tuple(render(x, col) for x in e[1:])
    if op == "in":
        return "(%s IN (%s))" % (render(e[1], col), ", ".join(render(x, col) for x in e[2]))
    raise ValueError(op)


def int_expr(rng, cols, depth):
    r = rng.random()
    if depth <= 0 or r < 0.4:
        if cols and rng.random() < 0.75:
            return ("col", rng.choice(cols))
        return ("int", rng.randint(-5, 20)) if rng.random() < 0.9 else ("null", INT)
    if r < 0.65:
        return (rng.choice("+-"), int_expr(rng, cols, depth - 1), int_expr(rng, cols, depth - 1))
    if r < 0.72:
        return ("*", int_expr(rng, cols, 0), ("int", rng.randint(-3, 3)))
    if r < 0.82:
        return ("coalesce", int_expr(rng, cols, depth - 1), int_expr(rng, cols, depth - 1))
    if r < 0.92:
        return ("case", pred(rng, cols, [], depth - 1), int_expr(rng, cols, depth - 1),
                int_expr(rng, cols, depth - 1))
    return ("abs", int_expr(rng, cols, depth - 1))


def text_expr(rng, cols, depth):
    r = rng.random()
    if depth <= 0 or r < 0.5:
        if cols and rng.random() < 0.7:
            return ("col", rng.choice(cols))
        return ("text", rng.choice(WORDS)) if rng.random() < 0.9 else ("null", TEXT)
    if r < 0.75:
        return ("||", text_expr(rng, cols, depth - 1), text_expr(rng, cols, depth - 1))
    if r < 0.9:
        return ("coalesce", text_expr(rng, cols, depth - 1), text_expr(rng, cols, depth - 1))
    return ("upper", text_expr(rng, cols, depth - 1))


def pred(rng, icols, tcols, depth):
    r = rng.random()
    if depth > 0 and r < 0.25:
        return (rng.choice(["and", "or"]), pred(rng, icols, tcols, depth - 1), pred(rng, icols, tcols, depth - 1))
    if depth > 0 and r < 0.3:
        return ("not", pred(rng, icols, tcols, depth - 1))
    r = rng.random()
    if tcols and r < 0.2:
        return ("cmp", rng.choice(["=", "<>", "<", ">="]), text_expr(rng, tcols, 1), ("text", rng.choice(WORDS)))
    if r < 0.3:
        cols = icols + tcols
        return (rng.choice(["isnull", "notnull"]), ("col", rng.choice(cols)) if cols else ("int", 1))
    if r < 0.4:
        lo = rng.randint(-5, 10)
        return ("between", int_expr(rng, icols, 1), ("int", lo), ("int", lo + rng.randint(0, 15)))
    if r < 0.47:
        return ("in", int_expr(rng, icols, 1), [("int", rng.randint(-5, 20)) for _ in range(rng.randint(1, 4))])
    return ("cmp", rng.choice(["<", "<=", ">", ">=", "=", "<>"]), int_expr(rng, icols, 1),
            ("int", rng.randint(-5, 20)) if rng.random() < 0.7 else int_expr(rng, icols, 1))


def loose(rng, icols, tcols):
    """A condition most rows satisfy, so chains of views keep rows."""
    return ("or", pred(rng, icols, tcols, 1), pred(rng, icols, tcols, 1))


def columns_of(rel, kind):
    return [n for n, t in rel.columns if t == kind]


def make_view(rng, n, parent):
    """A random updatable view over parent and the SQL that creates it."""
    name = "v%d" % n
    alias = rng.choice([None, None, "x"])
    pick = lambda c: ("%s.%s" % (alias, c)) if alias and rng.random() < 0.5 else c
    icols, tcols = columns_of(parent, INT), columns_of(parent, TEXT)
    cond = loose(rng, icols, tcols) if rng.random() < 0.6 else None
    kind = rng.choice([0, 0, 1, 2])
    if rng.random() < 0.15:
        columns = list(parent.columns)
        items = dict((c, ("col", c)) for c, _ in columns)
        select = "%s*" % (alias + "." if alias and rng.random() < 0.5 else "")
        head = ""
    else:
        id_column = [c for c, _ in parent.columns if parent.updatable(c) == "id"][0]
        out = [("k%d" % n if rng.random() < 0.5 else id_column, ("col", id_column), INT)]
        for c, t in rng.sample(parent.columns, rng.randint(0, len(parent.columns))):
            if parent.updatable(c) == "id":
                continue
            out.append((c if rng.random() < 0.5 else "%s%d" % (c, n), ("col", c), t))
        for i in range(rng.randint(0, 2)):
            if rng.random() < 0.6:
                out.append(("e%d_%d" % (n, i), int_expr(rng, icols, 2), INT))
            else:
                out.append(("s%d_%d" % (n, i), text_expr(rng, tcols, 2), TEXT))
        if len(out) > 1 and rng.random() < 0.1:
            # The same base column twice.
            dup = rng.choice(out[1:])
            if dup[1][0] == "col":
                out.append(("d%d" % n, dup[1], dup[2]))
        rng.shuffle(out)
        names = set()
        out = [o for o in out if not (o[0] in names or names.add(o[0]))]
        columns = [(c, t) for c, _, t in out]
        items = dict((c, e) for c, e, _ in out)
        listed = rng.random() < 0.2
        head = " (%s)" % ", ".join(c for c, _, _ in out) if listed else ""
        select = ", ".join(render(e, pick) + ("" if listed else " AS %s" % c) for c, e, _ in out)
    sql = "CREATE VIEW %s%s AS SELECT %s FROM %s%s" % (name, head, select, parent.name,
                                                      " AS %s" % alias if alias else "")
    if cond:
        sql += " WHERE " + render(cond, pick)
    if kind:
        sql += " WITH %sCHECK OPTION" % rng.choice(["", "CASCADED "] if kind == 2 else ["LOCAL "])
    return Rel(name, columns, parent, items, cond, kind), sql


def literal(rng, kind):
    if rng.random() < 0.15:
        return "NULL"
    if kind == INT:
        return str(rng.randint(-5, 20))
    return "'%s'" % rng.choice(WORDS)


def all_hold(conds):
    return " AND ".join("COALESCE(%s, 0)" % c for c in conds) or "1"


def where_sql(conds, own):
    parts = ["(%s)" % c for c in conds] + (["(%s)" % own] if own else [])
    return " WHERE " + " AND ".join(parts) if parts else ""


def violates(oracle, view, fill):
    """Rows a check option would reject, given SQL that fills probe."""
    checks = view.checks("probe.")
    if not checks:
        return False
    oracle.execute("DELETE FROM probe")
    oracle.execute(fill)
    return oracle.execute("SELECT COUNT(*) FROM probe WHERE NOT (%s)" % all_hold(checks)).fetchone()[0] > 0


def returning(rng, view):
    """RETURNING through the view and the same list on the base table."""
    if rng.random() < 0.6:
        return "", ""
    if rng.random() < 0.4:
        return " RETURNING *", " RETURNING " + ", ".join(view.base(c, "") for c, _ in view.columns)
    exprs = [int_expr(rng, columns_of(view, INT), 1) for _ in range(rng.randint(1, 2))]
    return (" RETURNING " + ", ".join(render(e, lambda n: n) for e in exprs),
            " RETURNING " + ", ".join(render(e, lambda n: view.base(n, "")) for e in exprs))


def name_in(rng, view):
    return lambda n: ("%s.%s" % (view.name, n)) if rng.random() < 0.2 else n


def random_insert(rng, view, views):
    targets = [c for c, _ in view.columns if view.updatable(c) == "id"][:1]
    others = [c for c, _ in view.columns if c not in targets]
    targets += rng.sample(others, rng.randint(0, len(others)))
    if rng.random() < 0.7:
        targets = [c for c in targets if view.updatable(c)] or targets
    types = view.types()
    listed = not (targets == [c for c, _ in view.columns] and rng.random() < 0.5)
    head = "INSERT INTO %s%s" % (view.name, " (%s)" % ", ".join(targets) if listed else "")
    bases = [view.updatable(c) for c in targets]
    failure = None in bases or len(set(bases)) != len(bases)
    mine_ret, base_ret = returning(rng, view)
    base_head = "INSERT INTO t (%s)" % ", ".join(b or "?" for b in bases)
    if rng.random() < 0.2 and not failure:
        # INSERT ... SELECT from another view.
        source = rng.choice(views)
        id_source = [c for c, _ in source.columns if source.updatable(c) == "id"][0]
        offset = rng.randint(20, 60)
        src = []
        for c in targets:
            if types[c] == INT and view.updatable(c) == "id":
                src.append(("+", ("col", id_source), ("int", offset)))
            elif types[c] == INT:
                src.append(int_expr(rng, columns_of(source, INT), 1))
            else:
                src.append(text_expr(rng, columns_of(source, TEXT), 1))
        cond = pred(rng, columns_of(source, INT), columns_of(source, TEXT), 1) if rng.random() < 0.6 else None
        mine = "%s SELECT %s FROM %s%s%s" % (head, ", ".join(render(e, lambda n: n) for e in src), source.name,
                                             " WHERE " + render(cond, lambda n: n) if cond else "", mine_ret)
        body = "SELECT %s FROM t%s" % (
            ", ".join(render(e, lambda n: source.base(n, "t.")) for e in src),
            where_sql(source.conds("t."), render(cond, lambda n: source.base(n, "t.")) if cond else None))
        probe = "INSERT INTO probe (%s) %s" % (", ".join(bases), body)
        theirs = "%s %s%s" % (base_head, body, base_ret)
    else:
        rows = ["(%s)" % ", ".join(str(rng.randint(1, 300)) if view.updatable(c) == "id" else literal(rng, types[c])
                                   for c in targets) for _ in range(rng.randint(1, 3))]
        mine = "%s VALUES %s%s" % (head, ", ".join(rows), mine_ret)
        probe = "INSERT INTO probe (%s) VALUES %s" % (", ".join(b or "?" for b in bases), ", ".join(rows))
        theirs = "%s VALUES %s%s" % (base_head, ", ".join(rows), base_ret)
    return mine, None if failure else (probe, theirs)


def random_update(rng, view):
    types = view.types()
    choices = [c for c, _ in view.columns if view.updatable(c) != "id"]
    if not choices:
        return None
    targets = rng.sample(choices, min(len(choices), rng.randint(1, 2)))
    if rng.random() < 0.85:
        targets = [c for c in targets if view.updatable(c)] or targets
    icols, tcols = columns_of(view, INT), columns_of(view, TEXT)
    values = [int_expr(rng, icols, 2) if types[c] == INT else text_expr(rng, tcols, 2) for c in targets]
    cond = (pred(rng, icols, tcols, 2) if rng.random() < 0.5 else loose(rng, icols, tcols)) \
        if rng.random() < 0.8 else None
    mine_ret, base_ret = returning(rng, view)
    names = name_in(rng, view)
    mine = "UPDATE %s SET %s%s%s" % (
        view.name, ", ".join("%s = %s" % (c, render(v, names)) for c, v in zip(targets, values)),
        " WHERE " + render(cond, names) if cond else "", mine_ret)
    bases = [view.updatable(c) for c in targets]
    if None in bases or len(set(bases)) != len(bases):
        return mine, None
    new = dict(zip(bases, [render(v, lambda n: view.base(n, "t.")) for v in values]))
    where = where_sql(view.conds("t."), render(cond, lambda n: view.base(n, "t.")) if cond else None)
    probe = "INSERT INTO probe SELECT %s FROM t%s" % (", ".join(new.get(c, "t." + c) for c, _ in BASE), where)
    theirs = "UPDATE t SET %s%s%s" % (", ".join("%s = %s" % (b, new[b]) for b in bases), where, base_ret)
    return mine, (probe, theirs)


def random_delete(rng, view, views):
    icols, tcols = columns_of(view, INT), columns_of(view, TEXT)
    names = name_in(rng, view)
    id_column = [c for c, _ in view.columns if view.updatable(c) == "id"][0]
    r = rng.random()
    if r < 0.15:
        # A subquery over another view.
        other = rng.choice(views)
        other_id = [c for c, _ in other.columns if other.updatable(c) == "id"][0]
        ocond = pred(rng, columns_of(other, INT), columns_of(other, TEXT), 1)
        mine_cond = "%s IN (SELECT %s FROM %s WHERE %s)" % (names(id_column), other_id, other.name,
                                                            render(ocond, lambda n: n))
        base_cond = "t.id IN (SELECT u.id FROM t AS u%s)" % where_sql(
            other.conds("u."), render(ocond, lambda n: other.base(n, "u.")))
    elif r < 0.3:
        # A correlated reference to the view's row.
        other = rng.choice(views)
        other_id = [c for c, _ in other.columns if other.updatable(c) == "id"][0]
        step = rng.randint(1, 3)
        mine_cond = "EXISTS (SELECT 1 FROM %s AS o WHERE o.%s = %s.%s + %d)" % (
            other.name, other_id, view.name, id_column, step)
        base_cond = "EXISTS (SELECT 1 FROM t AS u%s)" % where_sql(other.conds("u."), "u.id = t.id + %d" % step)
    else:
        cond = (pred(rng, icols, tcols, 2) if rng.random() < 0.5 else loose(rng, icols, tcols)) \
            if rng.random() < 0.9 else None
        mine_cond = render(cond, names) if cond else None
        base_cond = render(cond, lambda n: view.base(n, "t.")) if cond else None
    mine_ret, base_ret = returning(rng, view)
    mine = "DELETE FROM %s%s%s" % (view.name, " WHERE " + mine_cond if mine_cond else "", mine_ret)
    theirs = "DELETE FROM t%s%s" % (where_sql(view.conds("t."), base_cond), base_ret)
    return mine, theirs


def rows(result):
    return sorted((tuple(r) for r in result), key=repr)


def same_table(engine, oracle):
    mine = engine.run("SELECT id, a, b, c FROM t ORDER BY id")
    theirs = oracle.execute("SELECT id, a, b, c FROM t ORDER BY id").fetchall()
    assert mine == theirs, (mine, theirs)


def refill(rng, engine, oracle):
    for _ in range(12):
        values = "(%d, %s, %s, %s)" % (rng.randint(1, 300), literal(rng, INT), literal(rng, INT), literal(rng, TEXT))
        try:
            oracle.execute("INSERT INTO t VALUES " + values)
        except sqlite3.IntegrityError:
            assert engine.run("INSERT INTO t VALUES " + values)[1] == -8
            continue
        assert engine.run("INSERT INTO t VALUES " + values) == [], values


def random_compare(path, rng):
    checks = 0
    for round_ in range(40):
        engine = Engine(path)
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        create = "CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT)"
        assert engine.run(create) == []
        oracle.execute(create)
        oracle.execute("CREATE TABLE probe (id INTEGER, a INTEGER, b INTEGER, c TEXT)")
        base = Rel("t", BASE)
        for _ in range(3):
            refill(rng, engine, oracle)
        views = []
        for n in range(8):
            parent = rng.choice([base] + views)
            view, sql = make_view(rng, n, parent)
            result = engine.run(sql)
            assert result == [], (sql, result)
            views.append(view)
        for step in range(100):
            view = rng.choice(views)
            r = rng.random()
            if r < 0.15:
                cond = pred(rng, columns_of(view, INT), columns_of(view, TEXT), 2)
                id_column = [c for c, _ in view.columns if view.updatable(c) == "id"][0]
                mine = engine.run("SELECT %s FROM %s WHERE %s ORDER BY %s" % (
                    ", ".join(c for c, _ in view.columns), view.name, render(cond, lambda n: n), id_column))
                theirs = oracle.execute("SELECT %s FROM t%s ORDER BY t.id" % (
                    ", ".join(view.base(c, "t.") for c, _ in view.columns),
                    where_sql(view.conds("t."), render(cond, lambda n: view.base(n, "t."))))).fetchall()
                assert mine == theirs, (view.name, cond, mine, theirs)
                checks += 1
                continue
            if r < 0.45:
                mine, plan = random_insert(rng, view, views)
            elif r < 0.8:
                made = random_update(rng, view)
                if not made:
                    continue
                mine, plan = made
            else:
                mine, theirs = random_delete(rng, view, views)
                plan = (None, theirs)
            result = engine.run(mine)
            expected = None
            if plan is None:
                expected = "error"
            else:
                probe, theirs = plan
                if probe and violates(oracle, view, probe):
                    expected = "error"
                else:
                    try:
                        oracle.execute("SAVEPOINT s")
                        expected = oracle.execute(theirs).fetchall()
                        oracle.execute("RELEASE s")
                    except sqlite3.IntegrityError:
                        oracle.execute("ROLLBACK TO s")
                        oracle.execute("RELEASE s")
                        expected = "error"
            if expected == "error":
                assert isinstance(result, tuple) and result[1] == -8, (mine, result)
            else:
                assert isinstance(result, list), (mine, result, plan)
                assert rows(result) == rows(expected), (mine, result, expected)
            try:
                same_table(engine, oracle)
            except AssertionError:
                print("after:", mine, plan)
                raise
            checks += 1
            if engine.run("SELECT COUNT(*) FROM t")[0][0] < 20:
                refill(rng, engine, oracle)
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
        if message is not None:
            assert result[2] == message, (sql, result)
        count[0] += 1

    ok("CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT NOT NULL, dept TEXT, salary INTEGER DEFAULT 100, "
       "secret TEXT DEFAULT 'x', CHECK (salary >= 0))")
    ok("INSERT INTO emp (id, name, dept, salary) VALUES (1, 'ann', 'ops', 10), (2, 'bob', 'dev', 20), "
       "(3, 'cy', 'dev', 30)")
    ok("CREATE VIEW dev AS SELECT id, name, salary FROM emp WHERE dept = 'dev'")
    ok("CREATE VIEW dev_checked AS SELECT id, name, dept, salary FROM emp WHERE dept = 'dev' WITH CHECK OPTION")
    ok("CREATE VIEW pay (who, monthly, yearly) AS SELECT name, salary, salary * 12 FROM emp")
    ok("CREATE VIEW crowd AS SELECT dept, COUNT(*) AS n FROM emp GROUP BY dept")
    ok("CREATE VIEW pairs AS SELECT e.id FROM emp AS e, emp AS f")
    ok("CREATE VIEW unique_depts AS SELECT DISTINCT dept FROM emp")
    ok("CREATE VIEW top AS SELECT id FROM emp ORDER BY salary FETCH FIRST 1 ROW ONLY")
    # Writes reach the base table; omitted columns take their defaults.
    ok("INSERT INTO dev (id, name) VALUES (4, 'dee') RETURNING *", [(4, "dee", 100)])
    ok("SELECT dept, secret FROM emp WHERE id = 4", [(None, "x")])
    ok("UPDATE dev SET salary = salary + 1 RETURNING id, salary", [(2, 21), (3, 31)])
    ok("DELETE FROM dev WHERE salary > 30 RETURNING name", [("cy",)])
    ok("SELECT id FROM emp ORDER BY id", [(1,), (2,), (4,)])
    # Names resolve to the view's columns only.
    error("UPDATE dev SET salary = 1 WHERE dept = 'dev'", -7, "unknown column")
    error("UPDATE dev SET dept = 'ops'", -7, "unknown target column")
    error("UPDATE dev SET salary = emp.salary", -7, "unknown column")
    error("DELETE FROM dev WHERE ROW_ID() = 2", -5, "a view has no stored ROW_ID")
    error("UPDATE dev SET salary = 1 RETURNING ROW_ID(dev)", -5, "a view has no stored ROW_ID")
    ok("CREATE VIEW dev_rows AS SELECT ROW_ID() AS rid, name FROM emp WHERE dept = 'dev'")
    ok("UPDATE dev_rows SET name = name || '!' WHERE rid = 2 RETURNING *", [(2, "bob!")])
    ok("UPDATE dev_rows SET name = 'bob' WHERE rid = 2")
    ok("UPDATE dev SET salary = dev.salary * 2 WHERE dev.id = 2 RETURNING dev.salary", [(42,)])
    # Computed columns are read-only; base rules still apply.
    error("UPDATE pay SET yearly = 1", -8, "column yearly of view pay is not updatable")
    error("INSERT INTO pay VALUES ('x', 1, 12)", -8, "column yearly of view pay is not updatable")
    ok("UPDATE pay SET monthly = 5 WHERE who = 'ann' RETURNING *", [("ann", 5, 60)])
    error("UPDATE pay SET monthly = -1", -8, 'new row for relation "emp" violates check constraint "emp_salary_check"')
    error("INSERT INTO pay (monthly) VALUES (1)", -8)
    for view in ("crowd", "pairs", "unique_depts", "top"):
        error("DELETE FROM %s" % view, -8, "view %s is not updatable" % view)
    error("INSERT INTO crowd VALUES ('x', 1)", -8)
    error("INSERT INTO dev VALUES (9, 'z', 1) ON CONFLICT DO NOTHING", -4)
    error("MERGE INTO dev USING emp ON dev.id = emp.id WHEN MATCHED THEN DELETE", -8)
    # WITH CHECK OPTION: new rows must stay visible.
    ok("INSERT INTO dev_checked VALUES (5, 'eve', 'dev', 50)")
    error("INSERT INTO dev_checked VALUES (6, 'fay', 'ops', 60)", -8,
          "new row violates WITH CHECK OPTION of view dev_checked")
    error("INSERT INTO dev_checked (id, name) VALUES (6, 'fay')", -8)
    error("UPDATE dev_checked SET dept = 'ops' WHERE id = 5", -8)
    ok("UPDATE dev_checked SET salary = 55 WHERE id = 5")
    ok("UPDATE dev_checked SET dept = 'ops' WHERE id = 1")   # not visible, untouched
    ok("SELECT dept, salary FROM emp WHERE id IN (1, 5) ORDER BY id", [("ops", 5), ("dev", 55)])
    # Without the option, rows may leave the view.
    ok("UPDATE dev SET name = 'bo' WHERE id = 2")
    ok("INSERT INTO dev (id, name) VALUES (7, 'gus')")
    ok("SELECT COUNT(*) FROM dev WHERE id = 7", [(0,)])
    # Options and nesting: CASCADED checks every condition below.
    ok("CREATE TABLE n (a INTEGER)")
    ok("CREATE VIEW n1 AS SELECT a FROM n WHERE a > 0")
    ok("CREATE VIEW n2 AS SELECT a FROM n1 WHERE a < 10 WITH LOCAL CHECK OPTION")
    ok("CREATE VIEW n3 AS SELECT a FROM n1 WHERE a < 10 WITH CASCADED CHECK OPTION")
    ok("CREATE VIEW n4 AS SELECT a AS x, a * 2 AS y FROM n3")
    ok("CREATE VIEW n5 AS SELECT * FROM n4 WHERE x <> 3 WITH LOCAL CHECK OPTION")
    ok("INSERT INTO n2 VALUES (-1)")
    error("INSERT INTO n2 VALUES (11)", -8, "new row violates WITH CHECK OPTION of view n2")
    error("INSERT INTO n3 VALUES (-1)", -8, "new row violates WITH CHECK OPTION of view n1")
    error("INSERT INTO n3 VALUES (11)", -8, "new row violates WITH CHECK OPTION of view n3")
    error("INSERT INTO n4 (x) VALUES (-1)", -8, "new row violates WITH CHECK OPTION of view n1")
    error("INSERT INTO n5 (x) VALUES (3)", -8, "new row violates WITH CHECK OPTION of view n5")
    error("INSERT INTO n5 (x) VALUES (-3)", -8, "new row violates WITH CHECK OPTION of view n1")
    ok("INSERT INTO n5 (x) VALUES (4) RETURNING *", [(4, 8)])
    ok("UPDATE n5 SET x = x + 1 RETURNING *", [(5, 10)])
    error("UPDATE n5 SET x = 3", -8, "new row violates WITH CHECK OPTION of view n5")
    ok("SELECT a FROM n ORDER BY a", [(-1,), (5,)])
    ok("DELETE FROM n4 WHERE y > 0")
    ok("SELECT a FROM n", [(-1,)])
    # A NULL condition fails the option, as WHERE would hide the row.
    ok("CREATE VIEW n6 AS SELECT a FROM n WHERE a <> 0 WITH CHECK OPTION")
    error("INSERT INTO n6 VALUES (NULL)", -8)
    error("CREATE VIEW n7 AS SELECT a, COUNT(*) AS c FROM n GROUP BY a WITH CHECK OPTION", -8,
          "WITH CHECK OPTION needs an updatable view")
    error("CREATE VIEW n7 AS SELECT a FROM n WITH CHECK", -4)
    # The information schema.
    ok("SELECT table_name, check_option, is_updatable, is_insertable_into FROM information_schema.views "
       "WHERE table_name LIKE 'n_' ORDER BY table_name",
       [("n1", "NONE", "YES", "YES"), ("n2", "LOCAL", "YES", "YES"), ("n3", "CASCADED", "YES", "YES"),
        ("n4", "NONE", "YES", "YES"), ("n5", "LOCAL", "YES", "YES"), ("n6", "CASCADED", "YES", "YES")])
    ok("SELECT view_definition FROM information_schema.views WHERE table_name = 'n3'",
       [("SELECT a FROM n1 WHERE a < 10",)])
    ok("SELECT table_name, is_updatable FROM information_schema.views WHERE table_name IN "
       "('crowd', 'pairs', 'unique_depts', 'top', 'pay') ORDER BY 1",
       [("crowd", "NO"), ("pairs", "NO"), ("pay", "YES"), ("top", "NO"), ("unique_depts", "NO")])
    ok("SELECT table_type, is_insertable_into FROM information_schema.tables WHERE table_name IN ('n', 'crowd') "
       "ORDER BY table_name", [("VIEW", "NO"), ("BASE TABLE", "YES")])
    # Base-table triggers fire for changes made through a view.
    ok("CREATE TABLE audit (what TEXT, a INTEGER)")
    ok("CREATE TRIGGER n_ins AFTER INSERT ON n REFERENCING NEW ROW AS r FOR EACH ROW "
       "INSERT INTO audit VALUES ('ins', r.a)")
    ok("CREATE TRIGGER n_del AFTER DELETE ON n REFERENCING OLD TABLE AS gone FOR EACH STATEMENT "
       "INSERT INTO audit SELECT 'del', COUNT(*) FROM gone")
    ok("INSERT INTO n2 VALUES (7), (8)")
    ok("DELETE FROM n1 WHERE a > 7")
    ok("SELECT what, a FROM audit ORDER BY what, a", [("del", 1), ("ins", 7), ("ins", 8)])
    # A trigger may itself write through a view.
    ok("CREATE TRIGGER n_copy AFTER INSERT ON audit REFERENCING NEW ROW AS r FOR EACH ROW "
       "WHEN (r.what = 'copy') INSERT INTO n2 VALUES (r.a)")
    error("INSERT INTO audit VALUES ('copy', 50)", -8, "trigger n_copy: new row violates WITH CHECK OPTION of view n2")
    ok("INSERT INTO audit VALUES ('copy', 2)")
    ok("SELECT a FROM n ORDER BY a", [(-1,), (2,), (7,)])
    # Transactions undo writes through views.
    ok("BEGIN")
    ok("DELETE FROM n1")
    ok("INSERT INTO n3 VALUES (9)")
    ok("SELECT a FROM n ORDER BY a", [(-1,), (9,)])
    ok("ROLLBACK")
    ok("SELECT a FROM n ORDER BY a", [(-1,), (2,), (7,)])
    # Replacing a view changes what later statements write through.
    ok("CREATE OR REPLACE VIEW n1 AS SELECT a FROM n WHERE a > 5")
    error("INSERT INTO n3 VALUES (3)", -8, "new row violates WITH CHECK OPTION of view n1")
    ok("INSERT INTO n3 VALUES (6)")
    ok("CREATE OR REPLACE VIEW n1 AS SELECT a FROM n GROUP BY a")
    error("INSERT INTO n3 VALUES (6)", -8, "view n3 is not updatable")
    ok("SELECT table_name, is_updatable FROM information_schema.views WHERE table_name IN ('n1', 'n3', 'n5') "
       "ORDER BY 1", [("n1", "NO"), ("n3", "NO"), ("n5", "NO")])
    # A star view over a table that gained a column no longer matches.
    ok("CREATE TABLE w (a INTEGER, b INTEGER)")
    ok("CREATE VIEW ws AS SELECT * FROM w")
    ok("INSERT INTO ws VALUES (1, 2)")
    ok("CREATE VIEW wq AS SELECT w.* FROM w WHERE b > 0 WITH CHECK OPTION")
    error("INSERT INTO wq VALUES (1, 0)", -8)
    ok("INSERT INTO wq VALUES (1, 3)")
    error("CREATE VIEW wbad AS SELECT x.* FROM w", -7)
    # Subqueries, sequences and functions in a view.
    ok("CREATE VIEW wsub AS SELECT a FROM w WHERE a IN (SELECT a FROM w)")
    # A subquery in a view's WHERE leaves it updatable (E153): the change
    # goes to its table, the subquery read as of the statement's start.
    ok("INSERT INTO wsub VALUES (1)")
    ok("SELECT COUNT(*) FROM w WHERE a = 1", [(3,)])
    ok("DELETE FROM wsub WHERE a = 1 AND a NOT IN (SELECT a FROM w WHERE b IS NOT NULL)")
    ok("DELETE FROM w WHERE b IS NULL")
    ok("CREATE TABLE ww (a INTEGER, b INTEGER)")
    ok("INSERT INTO ww VALUES (1, 1), (2, 5), (3, 9)")
    ok("CREATE VIEW wsub3 AS SELECT a, b FROM ww WHERE b < (SELECT MAX(b) FROM ww) WITH CHECK OPTION")
    ok("UPDATE wsub3 SET b = b + 1")
    ok("SELECT a, b FROM ww ORDER BY a", [(1, 2), (2, 6), (3, 9)])
    error("UPDATE wsub3 SET b = 50 WHERE a = 1", -8, "new row violates WITH CHECK OPTION of view wsub3")
    ok("CREATE VIEW wsub5 AS SELECT a, b FROM ww WHERE EXISTS (SELECT 1 FROM w WHERE w.a = ww.a)")
    ok("DELETE FROM wsub5")
    ok("SELECT a, b FROM ww ORDER BY a", [(2, 6), (3, 9)])
    # Over another view the subquery's columns are that view's: refused.
    ok("CREATE VIEW wsub4 AS SELECT a FROM wsub3 WHERE a IN (SELECT a FROM w)")
    error("DELETE FROM wsub4", -8, "view wsub4 is not updatable")
    ok("CREATE VIEW wsub2 AS SELECT a, (SELECT MAX(b) FROM w) AS m FROM w")
    error("DELETE FROM wsub2", -8, "view wsub2 is not updatable")
    ok("CREATE FUNCTION twice(x INTEGER) RETURNS INTEGER RETURN x * 2")
    ok("CREATE VIEW wf AS SELECT a, twice(b) AS b2 FROM w WHERE twice(a) < 10 WITH CHECK OPTION")
    ok("INSERT INTO wf (a) VALUES (4)")
    error("INSERT INTO wf (a) VALUES (5)", -8, "new row violates WITH CHECK OPTION of view wf")
    ok("UPDATE wf SET a = a + 1 WHERE b2 = 6 RETURNING *", [(2, 6)])
    ok("SELECT a, b FROM w ORDER BY a, b", [(1, 2), (2, 3), (4, None)])
    # Aggregates, windows and constant views are read-only; so is a view
    # whose definition no longer matches what it reads.
    ok("CREATE VIEW total AS SELECT COUNT(*) AS n FROM w")
    error("DELETE FROM total", -8, "view total is not updatable")
    ok("CREATE VIEW rn AS SELECT a, ROW_NUMBER() OVER () AS r FROM w")
    error("DELETE FROM rn", -8, "view rn is not updatable")
    ok("CREATE VIEW one AS SELECT 1 AS x")
    error("INSERT INTO one VALUES (1)", -8, "view one is not updatable")
    ok("CREATE VIEW stale AS SELECT * FROM w")
    ok("CREATE VIEW over_stale (p, q) AS SELECT b, a FROM stale")
    ok("CREATE VIEW top_stale AS SELECT q AS r, p FROM over_stale")
    ok("CREATE OR REPLACE VIEW over_stale (p2, q2) AS SELECT b, a FROM stale")
    error("DELETE FROM top_stale", -8, "view top_stale is not updatable")
    ok("ALTER TABLE w ADD COLUMN z INTEGER")
    error("INSERT INTO stale VALUES (1, 2)", -8, "view stale is not updatable")
    ok("ALTER TABLE w DROP COLUMN z")
    # Views over views over a view keep their own names at each level.
    ok("CREATE VIEW l1 (p, q) AS SELECT b, a FROM w")
    ok("CREATE VIEW l2 AS SELECT q AS r, p FROM l1 AS z WHERE z.p > 2")
    ok("CREATE VIEW l3 AS SELECT r + 0 AS s, p FROM l2 WITH CHECK OPTION")
    ok("UPDATE l3 SET p = p + 10 WHERE s = 2 RETURNING p, s", [(13, 2)])
    error("UPDATE l3 SET p = 0", -8, "new row violates WITH CHECK OPTION of view l2")
    error("UPDATE l3 SET s = 0", -8, "column s of view l3 is not updatable")
    ok("SELECT * FROM l2 ORDER BY r, p", [(2, 13)])
    return count[0]


def main(path):
    rng = random.Random(20261211)
    checks = random_compare(path, rng)
    fixed = fixed_cases(Engine(path))
    print("updatable view checks passed: %d random statements, %d fixed cases" % (checks, fixed))


if __name__ == "__main__":
    main(sys.argv[1])
