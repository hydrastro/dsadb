#!/usr/bin/env python3
"""SQL-invoked functions (CREATE FUNCTION ... RETURN expression).

Random functions over INTEGER, BIGINT, DECIMAL, TEXT, BOOLEAN and DATE
parameters are created with bodies that use CASE, COALESCE, scalar and
EXISTS subqueries and calls of earlier functions. Every query that calls
them is compared with the same query after inline expansion: each call
becomes CAST((body) AS return type) with every parameter replaced by
CAST((argument) AS parameter type), and RETURNS NULL ON NULL INPUT adds a
NULL test of the arguments. Calls appear in select lists, WHERE, GROUP BY,
ORDER BY, correlated subqueries, nested calls and window arguments. Then
the functions are replaced, which later statements must see, and dropped.
Fixed cases cover scoping, typing, errors and information_schema."""
import decimal
import random
import sys

from windows import Engine

TYPES = {"int": "INTEGER", "big": "BIGINT", "dec": "DECIMAL(10,2)", "text": "TEXT", "bool": "BOOLEAN",
         "date": "DATE"}
NUMERIC = ("int", "big", "dec")


class Function:
    def __init__(self, name, params, returns, body, null_input):
        self.name, self.params, self.returns, self.body, self.null_input = name, params, returns, body, null_input


def render(node, env, functions):
    """env maps parameter names to SQL text; None keeps the names."""
    kind = node[0]
    if kind == "param":
        return node[1] if env is None else env[node[1]]
    if kind == "lit":
        return node[1]
    args = [render(c, env, functions) for c in node[2]]
    if kind == "op":
        return node[1].format(*args)
    # A call: keep it when defining, expand it when inlining.
    if env is None:
        return "%s(%s)" % (node[1], ", ".join(args))
    return expand(functions[node[1]], args, functions)


def expand(f, args, functions):
    env = {}
    for (name, t), a in zip(f.params, args):
        env[name] = "CAST((%s) AS %s)" % (a, TYPES[t])
    body = "CAST((%s) AS %s)" % (render(f.body, env, functions), TYPES[f.returns])
    if f.null_input and args:
        body = "CASE WHEN %s THEN CAST(NULL AS %s) ELSE %s END" % (
            " OR ".join("(%s) IS NULL" % a for a in args), TYPES[f.returns], body)
    return "(%s)" % body


def cost(node, functions):
    """Nested statements a call adds: its body plus every subquery and call."""
    if node[0] in ("param", "lit"):
        return 0
    own = functions[node[1]].cost if node[0] == "call" else int("SELECT" in node[1])
    return own + sum(cost(c, functions) for c in node[2])


class Generator:
    def __init__(self, rng, functions):
        self.rng, self.functions = rng, functions

    def expr(self, t, params, depth):
        rng = self.rng
        choices = []
        mine = [p for p in params if p[1] == t]
        if mine:
            choices += [lambda: ("param", rng.choice(mine)[0])] * 3
        choices.append(lambda: self.literal(t))
        if depth > 0:
            choices += self.compound(t, params, depth - 1)
            callable_ = [f for f in self.functions.values() if f.returns == t and f.cost <= 4]
            if callable_:
                choices.append(lambda: self.call(rng.choice(callable_), params, depth - 1))
        return rng.choice(choices)()

    def call(self, f, params, depth):
        return ("call", f.name, [self.expr(pt, params, depth) for _, pt in f.params])

    def literal(self, t):
        rng = self.rng
        if rng.random() < 0.08:
            return ("lit", "CAST(NULL AS %s)" % TYPES[t])
        if t == "int":
            return ("lit", str(rng.randint(-20, 20)))
        if t == "big":
            return ("lit", "CAST(%d AS BIGINT)" % rng.randint(-5000, 5000))
        if t == "dec":
            return ("lit", "%d.%02d" % (rng.randint(-30, 30), rng.randint(0, 99)))
        if t == "text":
            return ("lit", "'%s'" % rng.choice(["a", "bc", "Def", "", "xyz", "q r"]))
        if t == "bool":
            return ("lit", rng.choice(["TRUE", "FALSE"]))
        return ("lit", "DATE '%s'" % rng.choice(["2020-01-31", "2024-02-29", "1999-12-31"]))

    def compound(self, t, params, depth):
        rng, e = self.rng, self.expr
        both = [
            lambda: ("op", "CASE WHEN {0} THEN {1} ELSE {2} END",
                     [e("bool", params, depth), e(t, params, depth), e(t, params, depth)]),
            lambda: ("op", "COALESCE({0}, {1})", [e(t, params, depth), e(t, params, depth)]),
        ]
        if t == "int":
            return both + [
                lambda: ("op", "({0} + {1})", [e("int", params, depth), e("int", params, depth)]),
                lambda: ("op", "({0} - 3 * {1})", [e("int", params, depth), e("int", params, depth)]),
                lambda: ("op", "ABS({0})", [e("int", params, depth)]),
                lambda: ("op", "CHAR_LENGTH({0})", [e("text", params, depth)]),
                lambda: ("op", "(SELECT w FROM lk WHERE k = {0})", [e("int", params, depth)]),
                lambda: ("op", "CAST((SELECT COUNT(*) FROM lk WHERE w > {0}) AS INTEGER)", [e("int", params, depth)]),
                lambda: ("op", "NULLIF({0}, {1})", [e("int", params, depth), e("int", params, depth)]),
            ]
        if t == "big":
            return both + [
                lambda: ("op", "CAST({0} AS BIGINT)", [e("int", params, depth)]),
                lambda: ("op", "({0} + {1})", [e("big", params, depth), e("big", params, depth)]),
                lambda: ("op", "(SELECT SUM(CAST(w AS BIGINT)) FROM lk WHERE k < {0})", [e("int", params, depth)]),
            ]
        if t == "dec":
            return both + [
                lambda: ("op", "({0} + {1})", [e("dec", params, depth), e("int", params, depth)]),
                lambda: ("op", "ROUND({0} * 1.5, 1)", [e("dec", params, depth)]),
                lambda: ("op", "CAST({0} AS DECIMAL(10,2))", [e("big", params, depth)]),
            ]
        if t == "text":
            return both + [
                lambda: ("op", "SUBSTRING({0} || {1} FROM 1 FOR 6)", [e("text", params, depth), e("text", params, depth)]),
                lambda: ("op", "UPPER({0})", [e("text", params, depth)]),
                lambda: ("op", "(SELECT name FROM lk WHERE k = {0})", [e("int", params, depth)]),
                lambda: ("op", "CAST({0} AS TEXT)", [e("int", params, depth)]),
            ]
        if t == "bool":
            return both + [
                lambda: ("op", "({0} < {1})", [e("int", params, depth), e("int", params, depth)]),
                lambda: ("op", "({0} = {1})", [e("text", params, depth), e("text", params, depth)]),
                lambda: ("op", "(NOT {0})", [e("bool", params, depth)]),
                lambda: ("op", "({0} IS NULL)", [e(rng.choice(list(TYPES)), params, depth)]),
                lambda: ("op", "EXISTS (SELECT 1 FROM lk WHERE w = {0})", [e("int", params, depth)]),
                lambda: ("op", "({0} > {1})", [e("dec", params, depth), e("dec", params, depth)]),
            ]
        return both + [
            lambda: ("op", "({0} + {1})", [e("date", params, depth), e("int", params, depth)]),
        ]


ARGS = {"int": ["base.i", "base.id", "(base.i + 1)", "NULL", "7"], "big": ["base.b", "CAST(base.i AS BIGINT)"],
        "dec": ["base.d", "base.i", "2.5"], "text": ["base.s", "'zz'", "base.s || 'x'"],
        "bool": ["base.f", "(base.i > 0)"], "date": ["base.dt", "DATE '2021-06-30'"]}


def outcome(result):
    if isinstance(result, tuple):
        return ("error", result[1])
    return result


def compare(engine, sql, inline, counter):
    actual, expected = outcome(engine.run(sql)), outcome(engine.run(inline))
    if actual != expected:
        raise AssertionError("\n".join([sql, inline, "call:   %r" % (actual,), "inline: %r" % (expected,)]))
    counter[0] += 1
    return isinstance(actual, list)


def setup(engine, rng):
    assert engine.run("CREATE TABLE base (id INTEGER PRIMARY KEY, i INTEGER, b BIGINT, d DECIMAL(10,2), "
                      "s TEXT, f BOOLEAN, dt DATE)") == []
    assert engine.run("CREATE TABLE lk (k INTEGER PRIMARY KEY, w INTEGER, name TEXT)") == []
    rows = []
    for n in range(1, 41):
        def maybe(v):
            return "NULL" if rng.random() < 0.15 else v
        rows.append("(%d, %s, %s, %s, %s, %s, %s)" % (
            n, maybe(str(rng.randint(-12, 12))), maybe(str(rng.randint(-9000, 9000))),
            maybe("%d.%02d" % (rng.randint(-50, 50), rng.randint(0, 99))),
            maybe("'%s'" % rng.choice(["a", "bc", "Def", "", "xyz"])), maybe(rng.choice(["TRUE", "FALSE"])),
            maybe("DATE '2020-0%d-1%d'" % (rng.randint(1, 9), rng.randint(0, 9)))))
    assert engine.run("INSERT INTO base VALUES " + ", ".join(rows)) == []
    lk = ["(%d, %d, '%s')" % (k, rng.randint(-15, 15), rng.choice(["one", "two", "", "Three"]))
          for k in range(-10, 11) if rng.random() < 0.8]
    assert engine.run("INSERT INTO lk VALUES " + ", ".join(lk)) == []


def create(engine, f, functions, replace=False):
    params = ", ".join("%s %s" % (name, TYPES[t]) for name, t in f.params)
    sql = "CREATE %sFUNCTION %s(%s) RETURNS %s%s RETURN %s" % (
        "OR REPLACE " if replace else "", f.name, params, TYPES[f.returns],
        " RETURNS NULL ON NULL INPUT" if f.null_input else rng_trait(f), render(f.body, None, functions))
    result = engine.run(sql)
    assert result == [], (sql, result)


def rng_trait(f):
    # Characteristics may come in any order before RETURN.
    return [" LANGUAGE SQL DETERMINISTIC", " CALLED ON NULL INPUT", " CONTAINS SQL", " READS SQL DATA", ""][
        len(f.name) % 5]


def random_body(gen, rng, params, returns, functions):
    """A body whose calls and subqueries stay within the nested query limit."""
    body_type = rng.choice(NUMERIC) if returns in NUMERIC else returns
    while True:
        body = gen.expr(body_type, params, rng.randint(1, 3))
        if cost(body, functions) <= 10:
            return body


def random_function(gen, rng, name, functions):
    count = rng.randint(0, 3)
    params = [("p_%s%d" % (name, j), rng.choice(list(TYPES))) for j in range(count)]
    returns = rng.choice(list(TYPES))
    f = Function(name, params, returns, random_body(gen, rng, params, returns, functions), rng.random() < 0.3)
    f.cost = 1 + cost(f.body, functions)
    return f


def queries(rng, f, functions):
    args = [rng.choice(ARGS[t]) for _, t in f.params]
    call = "%s(%s)" % (f.name, ", ".join(args))
    inline = expand(f, args, functions)
    shapes = [
        "SELECT id, {c} FROM base ORDER BY id",
        "SELECT id FROM base WHERE {c} IS NOT NULL ORDER BY id",
        # Inlined subqueries do not match structurally, so the oracle groups a derived table.
        ("SELECT {c} AS v, COUNT(*) FROM base GROUP BY {c} ORDER BY 1, 2",
         "SELECT v, COUNT(*) FROM (SELECT {c} AS v FROM base) AS q GROUP BY v ORDER BY 1, 2"),
        "SELECT id, {c} FROM base ORDER BY {c}, id",
        "SELECT id, (SELECT COUNT(*) FROM lk WHERE lk.k <= base.id AND {c} IS NULL) FROM base ORDER BY id",
        "SELECT COUNT({c}), COUNT(DISTINCT {c}) FROM base",
        "SELECT id, COUNT({c}) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) FROM base ORDER BY id",
        "SELECT id, {c} FROM base WHERE id IN (SELECT k FROM lk WHERE {c} IS NOT DISTINCT FROM {c}) ORDER BY id",
    ]
    for shape in rng.sample(shapes, 3):
        if isinstance(shape, tuple):
            yield shape[0].format(c=call), shape[1].format(c=inline)
        else:
            yield shape.format(c=call), shape.format(c=inline)


def random_functions(engine, rng, counter):
    functions = {}
    gen = Generator(rng, functions)
    rows = 0
    for n in range(140):
        name = "fn%d" % n
        f = random_function(gen, rng, name, functions)
        create(engine, f, functions)
        functions[name] = f
        for sql, inline in queries(rng, f, functions):
            rows += compare(engine, sql, inline, counter)
        # Nested calls at the call site.
        g = rng.choice(list(functions.values()))
        if g.params:
            inner = rng.choice([h for h in functions.values()])
            pt = g.params[0][1]
            if inner.returns == pt and all(t in ARGS for _, t in inner.params):
                iargs = [rng.choice(ARGS[t]) for _, t in inner.params]
                rest = [rng.choice(ARGS[t]) for _, t in g.params[1:]]
                outer_args = ["%s(%s)" % (inner.name, ", ".join(iargs))] + rest
                sql = "SELECT id, %s(%s) FROM base ORDER BY id" % (g.name, ", ".join(outer_args))
                inline_args = [expand(inner, iargs, functions)] + rest
                compare(engine, sql, "SELECT id, %s FROM base ORDER BY id" % expand(g, inline_args, functions),
                        counter)
    # Replacing a function changes later statements, including callers' bodies.
    for n in rng.sample(range(140), 40):
        name = "fn%d" % n
        old = functions[name]
        # Only earlier functions may be called, as at creation.
        earlier = {k: v for k, v in functions.items() if int(k[2:]) < n}
        body = random_body(Generator(rng, earlier), rng, old.params, old.returns, earlier)
        f = Function(name, old.params, old.returns, body, rng.random() < 0.3)
        # Callers' costs grow at most by the difference, which the limits allow.
        f.cost = max(old.cost, 1 + cost(body, earlier))
        create(engine, f, functions, replace=True)
        functions[name] = f
        for m in range(n, min(n + 30, 140)):
            caller = functions["fn%d" % m]
            for sql, inline in queries(rng, caller, functions):
                rows += compare(engine, sql, inline, counter)
    return functions, rows


def fixed_cases(engine, counter):
    def ok(sql, expected):
        result = engine.run(sql)
        assert result == expected, (sql, result, expected)
        counter[0] += 1

    def error(sql, code, message=None):
        result = engine.run(sql)
        assert isinstance(result, tuple) and result[1] == code, (sql, result)
        if message:
            assert message in result[2], (sql, result)
        counter[0] += 1

    ok("CREATE TABLE sc (x INTEGER, y INTEGER)", [])
    ok("INSERT INTO sc VALUES (1, 10), (2, 20), (3, 30)", [])
    # A column of an inner query hides a parameter of the same name; the
    # function's name qualifies the parameter.
    ok("CREATE FUNCTION hide(x INTEGER) RETURNS BIGINT RETURN (SELECT COUNT(*) FROM sc WHERE x > 1)", [])
    ok("SELECT hide(100)", [(2,)])
    ok("CREATE FUNCTION seen(x INTEGER) RETURNS BIGINT RETURN (SELECT COUNT(*) FROM sc WHERE sc.x > seen.x)", [])
    ok("SELECT seen(1), seen(0), seen(NULL)", [(2, 3, 0)])
    ok("CREATE FUNCTION outerp(y INTEGER) RETURNS INTEGER RETURN (SELECT MAX(x) FROM sc WHERE y < 25)", [])
    ok("SELECT outerp(0)", [(2,)])
    error("CREATE FUNCTION bad(x INTEGER) RETURNS INTEGER RETURN other.x", -7)
    ok("CREATE FUNCTION twice(x INTEGER) RETURNS INTEGER RETURN twice.x * 2", [])
    ok("CREATE FUNCTION thrice(x INTEGER) RETURNS INTEGER RETURN x * 3", [])
    # Grouping matches calls of the same function with the same arguments.
    ok("SELECT twice(x), COUNT(*) FROM sc GROUP BY twice(x) ORDER BY 1", [(2, 1), (4, 1), (6, 1)])
    error("SELECT thrice(x) FROM sc GROUP BY twice(x)", -5)
    error("SELECT twice(y) FROM sc GROUP BY twice(x)", -5)
    # Assignment of arguments: numeric conversion, length limits, no text to number.
    ok("CREATE FUNCTION half(v DECIMAL(6,1)) RETURNS DECIMAL(6,2) RETURN v / 2", [])
    ok("SELECT CAST(half(3) AS TEXT), CAST(half(2.25) AS TEXT), CAST(half(7) AS TEXT)", [("1.50", "1.15", "3.50")])
    ok("CREATE FUNCTION short(v VARCHAR(3)) RETURNS VARCHAR(5) RETURN v || v", [])
    ok("SELECT short('ab'), short(NULL)", [("abab", None)])
    error("SELECT short('abcd')", -8, "function short: VARCHAR character limit exceeded")
    # An untyped string is read as the parameter's type, as in PostgreSQL.
    ok("SELECT half('1')", [(decimal.Decimal("0.50"),)])
    error("SELECT half(CAST('1' AS VARCHAR(5)))", -5, "function argument type")
    error("SELECT half('one')", -5)
    error("SELECT half(1, 2)", -4, "wrong number of function arguments")
    error("SELECT half()", -4, "wrong number of function arguments")
    ok("CREATE FUNCTION stamp(d DATE) RETURNS TIMESTAMP RETURN d", [])
    ok("SELECT stamp(DATE '2024-02-29')", [("2024-02-29 00:00:00",)])
    error("SELECT stamp(TIMESTAMP '2024-02-29 01:00:00')", -5)
    # Body checks at CREATE: names, return type, no aggregates or writes.
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN b", -7)
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN 'x'", -5, "return type")
    # Parameters have their declared types while the body is checked.
    error("CREATE FUNCTION bad(a INTEGER) RETURNS DATE RETURN a", -5)
    error("CREATE FUNCTION bad(a INTEGER) RETURNS TEXT RETURN UPPER(a)", -5)
    error("CREATE FUNCTION bad(a TEXT) RETURNS BOOLEAN RETURN a AND TRUE", -5)
    error("CREATE FUNCTION bad(a INTEGER) RETURNS TIME RETURN DATE '2020-01-01'", -5)
    # A timestamp is stored in a DATE as PostgreSQL's assignment cast does.
    ok("CREATE FUNCTION day_of(a INTEGER) RETURNS DATE RETURN TIMESTAMP '2020-01-01 10:00:00' + a * INTERVAL '1' DAY",
       [])
    ok("SELECT day_of(2)", [("2020-01-03",)])
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN SUM(a)", -5, "aggregate")
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN RANK() OVER ()", -5)
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN ?", -5)
    error("CREATE FUNCTION bad(a INTEGER, a TEXT) RETURNS INTEGER RETURN 1", -8)
    ok("CREATE SEQUENCE sq", [])
    error("CREATE FUNCTION bad(a INTEGER) RETURNS BIGINT RETURN NEXTVAL('sq')", -5, "modify SQL data")
    error("CREATE FUNCTION bad(a INTEGER) RETURNS BIGINT RETURN NEXT VALUE FOR sq", -5, "modify SQL data")
    # MODIFIES SQL DATA lets a function's statements change data; its RETURN value changes none.
    ok("CREATE FUNCTION modifies(a INTEGER) RETURNS INTEGER MODIFIES SQL DATA RETURN a + 1", [])
    ok("SELECT modifies(1)", [(2,)])
    ok("CREATE VIEW nv AS SELECT NEXTVAL('sq') AS n", [])
    error("CREATE FUNCTION bad(a INTEGER) RETURNS BIGINT RETURN (SELECT n FROM nv)", -5, "modify SQL data")
    error("CREATE FUNCTION abs(a INTEGER) RETURNS INTEGER RETURN a", -8, "built-in")
    error("CREATE FUNCTION count(a INTEGER) RETURNS INTEGER RETURN a", -8, "built-in")
    error("CREATE FUNCTION cast(a INTEGER) RETURNS INTEGER RETURN a", -8, "built-in")
    error("CREATE FUNCTION bad(a INTEGER) RETURNS INTEGER RETURN a + 1 junk", -4)
    error("SELECT bad(1)", -4, "unknown SQL function")
    # Errors inside a body point at the call and name the function.
    ok("CREATE FUNCTION inv(a INTEGER) RETURNS INTEGER RETURN 100 / a", [])
    error("SELECT 1 + inv(0)", -6, "function inv: division by zero")
    ok("SELECT inv(4), inv(NULL)", [(25, None)])
    # Recursion is impossible: a function sees only functions that exist.
    error("CREATE OR REPLACE FUNCTION inv(a INTEGER) RETURNS INTEGER RETURN inv(a)", -8, "call itself")
    ok("CREATE FUNCTION wrap(a INTEGER) RETURNS INTEGER RETURN inv(a) + 1", [])
    error("CREATE OR REPLACE FUNCTION inv(a INTEGER) RETURNS INTEGER RETURN wrap(a)", -8, "call itself")
    ok("SELECT wrap(50)", [(3,)])
    # Late binding, as for views: a dropped callee breaks its callers.
    ok("DROP FUNCTION inv", [])
    error("SELECT wrap(1)", -4, "function wrap: unknown SQL function")
    ok("CREATE FUNCTION inv(a INTEGER) RETURNS INTEGER RETURN a * 3", [])
    ok("SELECT wrap(2)", [(7,)])
    # Kinds stay apart.
    error("DROP TABLE wrap", -8, "DROP FUNCTION")
    error("DROP VIEW wrap", -8, "DROP FUNCTION")
    error("DROP FUNCTION sc", -8, "not a function")
    ok("DROP FUNCTION IF EXISTS nothing_here", [])
    error("SELECT * FROM wrap", -5, "not a table")
    error("INSERT INTO wrap VALUES (1)", -5)
    error("ALTER TABLE wrap ADD COLUMN z INTEGER", -5)
    error("ALTER TABLE wrap RENAME TO wrapped", -8, "not a table")
    error("ALTER TABLE wrap RENAME COLUMN result TO r", -8, "not a table")
    error("TRUNCATE TABLE wrap", -5, "not a table")
    error("CREATE FUNCTION sc(a INTEGER) RETURNS INTEGER RETURN 1", -8)
    error("CREATE OR REPLACE FUNCTION sc(a INTEGER) RETURNS INTEGER RETURN 1", -8, "not a function")
    error("CREATE OR REPLACE VIEW wrap AS SELECT 1 AS one", -8, "function")
    error("CREATE FUNCTION wrap(a INTEGER) RETURNS INTEGER RETURN 1", -8, "already exists")
    error("CREATE TABLE ck (a INTEGER CHECK (wrap(a) > 0))", -5, "SQL-invoked function")
    error("CREATE TABLE gc (a INTEGER, b INTEGER GENERATED ALWAYS AS (wrap(a)))", -5)
    # Quoted names keep their case; a call needs the same quoting.
    ok('CREATE FUNCTION "Mixed Case"(t TEXT) RETURNS TEXT RETURN t || \'!\'', [])
    ok('SELECT "Mixed Case"(\'hi\')', [("hi!",)])
    error("SELECT mixed_case('hi')", -4)
    # A body reads the caller's clock even when the caller does not.
    ok("CREATE FUNCTION soon(n INTEGER) RETURNS DATE RETURN CURRENT_DATE + n", [])
    ok("CREATE FUNCTION later() RETURNS DATE RETURN (SELECT soon(2))", [])
    ok("SELECT soon(1) > DATE '2020-01-01', later() > DATE '2020-01-01'", [(True, True)])
    ok("SELECT later() - soon(0) = 2", [(True,)])
    # Zero parameters, every clause, NULL input.
    ok("CREATE FUNCTION answer() RETURNS INTEGER RETURN 42", [])
    ok("SELECT answer() + answer()", [(84,)])
    ok("CREATE FUNCTION strict(a INTEGER, b INTEGER) RETURNS INTEGER RETURNS NULL ON NULL INPUT "
       "RETURN COALESCE(a, 0) + COALESCE(b, 0)", [])
    ok("CREATE FUNCTION lax(a INTEGER, b INTEGER) RETURNS INTEGER RETURN COALESCE(a, 0) + COALESCE(b, 0)", [])
    ok("SELECT strict(1, NULL), lax(1, NULL), strict(1, 2)", [(None, 1, 3)])
    ok("SELECT x, lax(x, y) FROM sc WHERE lax(x, 0) > 1 ORDER BY lax(0, y) DESC", [(3, 33), (2, 22)])
    ok("UPDATE sc SET y = lax(y, x) WHERE x = 1", [])
    ok("SELECT y FROM sc WHERE x = 1", [(11,)])
    ok("DELETE FROM sc WHERE lax(x, x) = 6 RETURNING lax(x, 100)", [(103,)])
    ok("INSERT INTO sc VALUES (answer(), lax(1, 1)) RETURNING x, y", [(42, 2)])
    # Views and function bodies may use each other.
    ok("CREATE VIEW sv AS SELECT x, lax(x, 1) AS z FROM sc", [])
    ok("CREATE FUNCTION fromview(k INTEGER) RETURNS INTEGER RETURN (SELECT z FROM sv WHERE x = k)", [])
    ok("SELECT fromview(42), fromview(7)", [(43, None)])
    # The result column is named after the function.
    ok("CREATE TABLE named AS SELECT answer(), lax(1, 2) AS renamed", [])
    ok("SELECT column_name FROM information_schema.columns WHERE table_name = 'named' ORDER BY 1",
       [("answer",), ("renamed",)])
    # information_schema describes routines and their parameters only.
    ok("SELECT routine_type, data_type, routine_body, routine_definition, is_deterministic, "
       "sql_data_access, is_null_call FROM information_schema.routines WHERE routine_name = 'strict'",
       [("FUNCTION", "integer", "SQL", "COALESCE(a, 0) + COALESCE(b, 0)", "NO", "CONTAINS SQL", "YES")])
    ok("CREATE FUNCTION meta(a VARCHAR(7), b DECIMAL(9,3)) RETURNS VARCHAR(20) DETERMINISTIC READS SQL DATA "
       "RETURN a", [])
    ok("SELECT data_type, character_maximum_length, is_deterministic, sql_data_access "
       "FROM information_schema.routines WHERE routine_name = 'meta'",
       [("character varying", 20, "YES", "READS SQL DATA")])
    ok("SELECT ordinal_position, parameter_mode, parameter_name, data_type, character_maximum_length, "
       "numeric_precision, numeric_scale FROM information_schema.parameters WHERE specific_name = 'meta' "
       "ORDER BY 1", [(1, "IN", "a", "character varying", 7, None, None),
                      (2, "IN", "b", "decimal", None, 9, 3)])
    ok("SELECT COUNT(*) FROM information_schema.tables WHERE table_name IN ('meta', 'lax', 'answer')", [(0,)])
    # A call's result column has the declared return type, modifiers included.
    ok("CREATE TABLE typed AS SELECT meta('a', 1) AS m, half(3) AS h", [])
    ok("SELECT column_name, data_type, character_maximum_length, numeric_precision, numeric_scale "
       "FROM information_schema.columns WHERE table_name = 'typed' ORDER BY 1",
       [("h", "decimal", None, 6, 2), ("m", "character varying", 20, None, None)])
    ok("SELECT COUNT(*) FROM information_schema.views WHERE table_name = 'meta'", [(0,)])
    ok("SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'meta'", [(0,)])
    # EXPLAIN shows each call site.
    plan = engine.run("EXPLAIN SELECT lax(x, 1) FROM sc")
    assert "CALL lax" in plan[0][0], plan
    counter[0] += 1


def main(path):
    rng = random.Random(20261211)
    engine = Engine(path)
    counter = [0]
    setup(engine, rng)
    functions, rows = random_functions(engine, rng, counter)
    assert rows > counter[0] // 2, (rows, counter[0])
    fixed_cases(engine, counter)
    print("SQL-invoked function checks passed: %d (%d random functions)" % (counter[0], len(functions)))


if __name__ == "__main__":
    main(sys.argv[1])
