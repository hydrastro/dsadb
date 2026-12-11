#!/usr/bin/env python3
"""MATCH_RECOGNIZE (SQL:2016 row pattern recognition, R010).

Random patterns (concatenation, alternation, grouping, greedy and
reluctant quantifiers, anchors, PERMUTE and exclusion) with random DEFINE
conditions and MEASURES over random partitioned tables are compared with
an independent Python model: a backtracking matcher that tries
alternatives in preference order, with running and final semantics for
column references, FIRST, LAST, PREV, NEXT, CLASSIFIER, MATCH_NUMBER and
COUNT, SUM, MIN, MAX and AVG, every ROWS PER MATCH option and every AFTER
MATCH SKIP option. Fixed cases cover errors and the shapes of the output."""
import itertools
import random
import sys
from decimal import Decimal

from windows import Engine

VARS = ["a", "b", "c", "d"]


class Fail(Exception):
    pass


class TooSlow(Exception):
    """The model gave up: exponential backtracking, as the engine's step limit does."""


STEPS = [0]


# ---- Patterns: (kind, ...) trees ----

def nullable(node):
    kind = node[0]
    if kind == "var":
        return False
    if kind in ("start", "end"):
        return True
    if kind == "seq":
        return all(nullable(c) for c in node[1])
    if kind == "alt":
        return any(nullable(c) for c in node[1])
    if kind == "quant":
        return node[2] == 0 or nullable(node[1])
    if kind == "exclude":
        return nullable(node[1])
    if kind == "permute":
        return all(nullable(c) for c in node[1])
    raise ValueError(kind)


def random_pattern(rng, depth=0):
    r = rng.random()
    if depth > 2 or r < 0.35:
        return ("var", rng.choice(VARS))
    if r < 0.55:
        return ("seq", [random_pattern(rng, depth + 1) for _ in range(rng.randint(2, 3))])
    if r < 0.7:
        return ("alt", [random_pattern(rng, depth + 1) for _ in range(rng.randint(2, 3))])
    if r < 0.75 and depth == 0:
        return ("permute", [("var", v) for v in rng.sample(VARS, rng.randint(2, 3))])
    child = random_pattern(rng, depth + 1)
    if nullable(child):
        return child
    lo, hi = rng.choice([(0, None), (1, None), (0, 1), (2, 2), (1, 3), (0, 2), (2, None)])
    return ("quant", child, lo, hi, rng.random() < 0.75)


def render_pattern(node):
    kind = node[0]
    if kind == "var":
        return node[1]
    if kind == "start":
        return "^"
    if kind == "end":
        return "$"
    if kind == "seq":
        return "(" + " ".join(render_pattern(c) for c in node[1]) + ")"
    if kind == "alt":
        return "(" + " | ".join(render_pattern(c) for c in node[1]) + ")"
    if kind == "permute":
        return "PERMUTE(" + ", ".join(render_pattern(c) for c in node[1]) + ")"
    if kind == "exclude":
        return "{- " + render_pattern(node[1]) + " -}"
    child, lo, hi, greedy = node[1:]
    q = {(0, None): "*", (1, None): "+", (0, 1): "?"}.get((lo, hi))
    if q is None:
        q = "{%d}" % lo if lo == hi else "{%d,%s}" % (lo, "" if hi is None else hi)
    inner = render_pattern(child)
    if child[0] not in ("var", "seq", "alt"):
        inner = "(" + inner + ")"
    return inner + q + ("" if greedy else "?")


def pattern_vars(node, out):
    if node[0] == "var":
        if node[1] not in out:
            out.append(node[1])
    elif node[0] in ("seq", "alt", "permute"):
        for c in node[1]:
            pattern_vars(c, out)
    elif node[0] in ("quant", "exclude"):
        pattern_vars(node[1], out)
    return out


# ---- The model ----

class Ctx:
    """Rows of a partition and the match being built or reported."""

    def __init__(self, rows):
        self.rows = rows
        self.start = 0
        self.mapping = []       # (variable, excluded) per row from start
        self.current = 0
        self.final = False
        self.match_number = 0

    def visible(self, final):
        end = self.start + len(self.mapping)
        if final or self.final:
            return end
        return min(end, self.current + 1)

    def locate(self, var, last=True, offset=0, physical=0, final=False):
        hi = self.visible(final)
        pos = None
        seen = 0
        order = range(hi - 1, self.start - 1, -1) if last else range(self.start, hi)
        for p in order:
            if var is None or self.mapping[p - self.start][0] in var:
                if seen == offset:
                    pos = p
                    break
                seen += 1
        if pos is None:
            return None
        pos += physical
        if pos < 0 or pos >= len(self.rows):
            return None
        return pos

    def column(self, var, column, **kw):
        pos = self.locate(var, **kw)
        return None if pos is None else self.rows[pos][column]

    def classifier(self, var=None, **kw):
        pos = self.locate(var, **kw)
        if pos is None or pos < self.start or pos >= self.start + len(self.mapping):
            return None
        return self.mapping[pos - self.start][0]

    def values(self, var, column, final=False):
        hi = self.visible(final)
        out = []
        for p in range(self.start, hi):
            if var is None or self.mapping[p - self.start][0] in var:
                out.append(self.rows[p][column] if column else 1)
        return out


def gt(a, b):
    return None if a is None or b is None else a > b


def lt(a, b):
    return None if a is None or b is None else a < b


def add(a, b):
    return None if a is None or b is None else a + b


# DEFINE templates: (sql, model); x is the variable being defined, other
# a variable or subset as (name, set of variables).
def define_templates(x, other_spec):
    other, other_set = other_spec
    k = random.randint(0, 12)
    return [
        ("v > %d" % k, lambda c: gt(c.column(None, "v"), k)),
        ("v < %d" % k, lambda c: lt(c.column(None, "v"), k)),
        ("v IS NULL", lambda c: c.column(None, "v") is None),
        ("%s.v > PREV(%s.v)" % (x, x), lambda c: gt(c.column({x}, "v"), c.column({x}, "v", physical=-1))),
        ("v < PREV(v)", lambda c: lt(c.column(None, "v"), c.column(None, "v", physical=-1))),
        ("v >= FIRST(v)", lambda c: (lambda a, b: None if a is None or b is None else a >= b)(
            c.column(None, "v"), c.column(None, "v", last=False))),
        ("COUNT(%s.*) <= %d" % (x, k % 4 + 1), lambda c: len(c.values({x}, None)) <= k % 4 + 1),
        ("SUM(v) < %d" % (k * 3), lambda c: (lambda s: None if s is None else s < k * 3)(
            sum(v for v in c.values(None, "v") if v is not None) if any(
                v is not None for v in c.values(None, "v")) else None)),
        ("v > LAST(%s.v)" % other, lambda c: gt(c.column(None, "v"), c.column(other_set, "v"))),
        ("COUNT(%s.*) < %d" % (other, k % 3 + 2), lambda c: len(c.values(other_set, None)) < k % 3 + 2),
        ("w = 'p' OR v > %d" % k, lambda c: True if c.column(None, "w") == "p" else gt(c.column(None, "v"), k)),
        ("CLASSIFIER() = '%s'" % x, lambda c: c.classifier() == x),
        ("PREV(v, 2) IS NULL OR v <> PREV(v, 2)", lambda c: c.column(None, "v", physical=-2) is None or (
            None if c.column(None, "v") is None else c.column(None, "v") != c.column(None, "v", physical=-2))),
    ]


def measure_templates(specs):
    x, xs = random.choice(specs)
    return [
        ("MATCH_NUMBER()", lambda c: c.match_number, "int"),
        ("CLASSIFIER()", lambda c: c.classifier(), "text"),
        ("FIRST(v)", lambda c: c.column(None, "v", last=False), "int"),
        ("LAST(v)", lambda c: c.column(None, "v"), "int"),
        ("v", lambda c: c.column(None, "v"), "int"),
        ("%s.v" % x, lambda c: c.column(xs, "v"), "int"),
        ("FIRST(%s.v, 1)" % x, lambda c: c.column(xs, "v", last=False, offset=1), "int"),
        ("LAST(%s.v, 1)" % x, lambda c: c.column(xs, "v", offset=1), "int"),
        ("PREV(v)", lambda c: c.column(None, "v", physical=-1), "int"),
        ("NEXT(LAST(v))", lambda c: c.column(None, "v", physical=1), "int"),
        ("PREV(FIRST(%s.v), 1)" % x, lambda c: c.column(xs, "v", last=False, physical=-1), "int"),
        ("COUNT(*)", lambda c: len(c.values(None, None)), "int"),
        ("COUNT(%s.*)" % x, lambda c: len(c.values(xs, None)), "int"),
        ("COUNT(%s.v)" % x, lambda c: len([v for v in c.values(xs, "v") if v is not None]), "int"),
        ("SUM(v)", lambda c: (lambda vs: sum(vs) if vs else None)([v for v in c.values(None, "v") if v is not None]),
         "int"),
        ("MIN(%s.v)" % x, lambda c: min([v for v in c.values(xs, "v") if v is not None], default=None), "int"),
        ("MAX(v)", lambda c: max([v for v in c.values(None, "v") if v is not None], default=None), "int"),
        ("AVG(v)", lambda c: (lambda vs: Decimal(sum(vs)) / len(vs) if vs else None)(
            [v for v in c.values(None, "v") if v is not None]), "avg"),
        ("FINAL COUNT(*)", lambda c: len(c.values(None, None, final=True)), "int"),
        ("FINAL LAST(v)", lambda c: c.column(None, "v", final=True), "int"),
        ("RUNNING LAST(w)", lambda c: c.column(None, "w"), "text"),
        ("LAST(v) - FIRST(v)", lambda c: (lambda a, b: None if a is None or b is None else a - b)(
            c.column(None, "v"), c.column(None, "v", last=False)), "int"),
        ("LAST(v + 1)", lambda c: add(c.column(None, "v"), 1), "int"),
        ("PREV(CLASSIFIER())", lambda c: c.classifier(physical=-1), "text"),
        ("NEXT(CLASSIFIER(), 2)", lambda c: c.classifier(physical=2), "text"),
        ("FIRST(CLASSIFIER(), 1)", lambda c: c.classifier(last=False, offset=1), "text"),
        ("FIRST(COALESCE(%s.v, 0))" % x, lambda c: None if c.locate(xs, last=False) is None else (
            c.column(xs, "v", last=False) if c.column(xs, "v", last=False) is not None else 0), "int"),
    ]


def generate(ctx, node, pos, defines, excluded):
    """Yield the end of every way node matches from pos, preferred first;
    ctx.mapping holds the rows mapped so far and is restored on return."""
    kind = node[0]
    n = len(ctx.rows)
    if kind == "var":
        STEPS[0] += 1
        if STEPS[0] > 300000:
            raise TooSlow()
        if pos < n:
            ctx.mapping.append((node[1], excluded))
            ctx.current = pos
            ok = defines.get(node[1], lambda c: True)(ctx)
            if ok:
                yield pos + 1
            ctx.mapping.pop()
        return
    if kind == "start":
        if pos == 0:
            yield pos
        return
    if kind == "end":
        if pos == n:
            yield pos
        return
    if kind == "seq":
        def chain(i, p):
            if i == len(node[1]):
                yield p
                return
            for q in generate(ctx, node[1][i], p, defines, excluded):
                for r in chain(i + 1, q):
                    yield r
        for r in chain(0, pos):
            yield r
        return
    if kind == "alt":
        for child in node[1]:
            for r in generate(ctx, child, pos, defines, excluded):
                yield r
        return
    if kind == "permute":
        for order in itertools.permutations(range(len(node[1]))):
            for r in generate(ctx, ("seq", [node[1][i] for i in order]), pos, defines, excluded):
                yield r
        return
    if kind == "exclude":
        for r in generate(ctx, node[1], pos, defines, True):
            yield r
        return
    child, lo, hi, greedy = node[1:]

    def rep(i, p):
        if not greedy and i >= lo:
            yield p
        if hi is None or i < hi:
            for q in generate(ctx, child, p, defines, excluded):
                for r in rep(i + 1, q):
                    yield r
        if greedy and i >= lo:
            yield p
    for r in rep(0, pos):
        yield r


def model(rows, pattern, defines, measures, rows_mode, skip):
    """Output rows for one partition, or Fail."""
    out = []
    ctx = Ctx(rows)
    n = len(rows)
    start = 0
    while start < n:
        ctx.start = start
        ctx.mapping = []
        ctx.final = False
        end = None
        for e in generate(ctx, pattern, start, defines, False):
            end = e
            mapping = list(ctx.mapping)
            break
        if end is None:
            if rows_mode == "unmatched":
                out.append(("row", start, [None] * len(measures)))
            start += 1
            continue
        ctx.mapping = mapping
        ctx.match_number += 1

        def evaluate(current, final=False):
            ctx.current = current
            ctx.final = final
            vals = [f(ctx) for _, f, _ in measures]
            ctx.final = False
            return vals
        if rows_mode == "one":
            out.append(("one", end - 1 if end > start else start, evaluate(end - 1 if end > start else start)))
        elif end == start:
            if rows_mode != "omit":
                out.append(("row", start, evaluate(start)))
        else:
            for p in range(start, end):
                if not mapping[p - start][1]:
                    out.append(("row", p, evaluate(p)))
        if skip[0] == "past":
            start = end if end > start else start + 1
        elif skip[0] == "next":
            start = start + 1
        else:
            hits = [p for p in range(start, end) if mapping[p - start][0] in skip[1]]
            if not hits:
                raise Fail("no row")
            target = hits[0] if skip[0] == "first" else hits[-1]
            if target == start:
                raise Fail("loop")
            start = target
    return out


def normalize(value, kind):
    if value is None:
        return None
    if kind == "avg":
        return round(float(value), 4)
    if isinstance(value, Decimal):
        return int(value)
    return value


def random_case(rng, engine, checks):
    random.seed(rng.random())
    pattern = random_pattern(rng)
    if rng.random() < 0.1:
        pattern = ("seq", [("start",), pattern])
    if rng.random() < 0.1:
        pattern = ("seq", [pattern, ("end",)])
    if rng.random() < 0.15:
        pattern = ("seq", [pattern, ("exclude", ("var", rng.choice(VARS)))])
    names = pattern_vars(pattern, [])
    specs = [(x, {x}) for x in names]
    subset_sql = ""
    if len(names) >= 2 and rng.random() < 0.3:
        members = rng.sample(names, 2)
        specs.append(("u", set(members)))
        subset_sql = " SUBSET u = (%s)" % ", ".join(members)
    defines = {}
    define_sql = []
    for x in names:
        if rng.random() < 0.2:
            continue
        sql, f = rng.choice(define_templates(x, rng.choice(specs)))
        defines[x] = f
        define_sql.append("%s AS %s" % (x, sql))
    if not define_sql:
        defines[names[0]] = lambda c: True
        define_sql.append("%s AS TRUE" % names[0])
    measures = [rng.choice(measure_templates(specs)) for _ in range(rng.randint(1, 4))]
    rows_mode = rng.choice(["one", "one", "all", "all", "omit", "unmatched"])
    skip_spec = rng.choice(specs)
    skip = rng.choice([("past",), ("past",), ("next",), ("first", skip_spec), ("last", skip_spec)])
    excluding = "{-" in render_pattern(pattern)
    if rows_mode == "unmatched" and (skip[0] != "past" or excluding):
        rows_mode = "all"
    rows_sql = {"one": "ONE ROW PER MATCH", "all": "ALL ROWS PER MATCH",
                "omit": "ALL ROWS PER MATCH OMIT EMPTY MATCHES",
                "unmatched": "ALL ROWS PER MATCH WITH UNMATCHED ROWS"}[rows_mode]
    skip_sql = {"past": "PAST LAST ROW", "next": "TO NEXT ROW"}.get(skip[0])
    if skip_sql is None:
        skip_sql = "TO %s %s" % (skip[0].upper(), skip[1][0])
        skip = (skip[0], skip[1][1])
    measure_sql = ", ".join("%s AS m%d" % (sql, i) for i, (sql, _, _) in enumerate(measures))
    sql = ("SELECT * FROM t MATCH_RECOGNIZE (PARTITION BY g ORDER BY k MEASURES %s %s AFTER MATCH SKIP %s "
           "PATTERN (%s)%s DEFINE %s) AS mr" % (measure_sql, rows_sql, skip_sql, render_pattern(pattern),
                                                subset_sql, ", ".join(define_sql)))
    table = engine.run("SELECT g, k, v, w FROM t ORDER BY g, k")
    expected = []
    failed = False
    STEPS[0] = 0
    try:
        for g, part in itertools.groupby(table, key=lambda r: r[0]):
            rows = [dict(zip(("g", "k", "v", "w"), r)) for r in part]
            for kind, pos, vals in model(rows, pattern, defines, measures, rows_mode, skip):
                row = rows[pos]
                vals = [normalize(v, k) for v, (_, _, k) in zip(vals, measures)]
                if kind == "one":
                    expected.append(tuple([g] + vals))
                else:
                    expected.append(tuple([g, row["k"]] + vals + [row["v"], row["w"]]))
    except Fail:
        failed = True
    except TooSlow:
        return checks
    result = engine.run(sql)
    if isinstance(result, tuple) and result[2] == "row pattern matching exceeded its step limit":
        return checks
    if failed:
        assert isinstance(result, tuple) and result[1] == -10, (sql, result)
        return checks + 1
    assert isinstance(result, list), (sql, result)
    got = []
    for r in result:
        r = list(r)
        offset = 1 if rows_mode == "one" else 2
        for i, (_, _, kind) in enumerate(measures):
            r[offset + i] = normalize(r[offset + i], kind)
        got.append(tuple(r))
    assert got == expected, (sql, got, expected)
    return checks + 1


def random_compare(path, rng):
    checks = 0
    for round_ in range(40):
        engine = Engine(path)
        assert engine.run("CREATE TABLE t (g INTEGER, k INTEGER, v INTEGER, w TEXT)") == []
        values = []
        for g in range(rng.randint(1, 3)):
            v = rng.randint(0, 10)
            for k in range(rng.randint(0, 14)):
                v = max(0, min(12, v + rng.choice([-3, -2, -1, 0, 1, 1, 2, 3])))
                cell = "NULL" if rng.random() < 0.08 else str(v)
                values.append("(%d, %d, %s, %s)" % (g, k, cell, rng.choice(["'p'", "'q'", "NULL"])))
        if values:
            assert engine.run("INSERT INTO t VALUES " + ", ".join(values)) == []
        for _ in range(60):
            checks = random_case(rng, engine, checks)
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

    ok("CREATE TABLE ticker (symbol TEXT, day INTEGER, price INTEGER)")
    ok("INSERT INTO ticker VALUES ('a', 1, 12), ('a', 2, 11), ('a', 3, 10), ('a', 4, 11), ('a', 5, 12), "
       "('a', 6, 13), ('a', 7, 12), ('a', 8, 11), ('a', 9, 12), ('b', 1, 5), ('b', 2, 4), ('b', 3, 6)")
    # The classic V shape.
    ok("SELECT * FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day "
       "MEASURES strt.day AS start_day, LAST(down.day) AS bottom, LAST(up.day) AS end_day "
       "ONE ROW PER MATCH AFTER MATCH SKIP TO LAST up PATTERN (strt down+ up+) "
       "DEFINE down AS down.price < PREV(down.price), up AS up.price > PREV(up.price)) AS mr ORDER BY 1, 2",
       [("a", 1, 3, 6), ("a", 6, 8, 9), ("b", 1, 2, 3)])
    # Output columns: ONE ROW is partition and measures; ALL ROWS adds the
    # ORDER BY columns before the measures and the rest after them.
    ok("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day, symbol MEASURES COUNT(*) AS n "
       "ALL ROWS PER MATCH PATTERN (x) DEFINE x AS price > 12) AS mr", [(6, "a", 1, 13)])
    ok("SELECT column_name FROM (SELECT * FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day "
       "MEASURES 1 AS one ONE ROW PER MATCH PATTERN (x) DEFINE x AS TRUE) AS mr) AS q, "
       "information_schema.columns WHERE FALSE")
    ok("EXPLAIN SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES COUNT(*) AS n PATTERN (x+) "
       "DEFINE x AS TRUE) AS mr", [("SCAN TABLE | MATCH_RECOGNIZE mr [SCAN TABLE]",)])
    # The output joins, groups and filters like any table.
    ok("SELECT mr.symbol, SUM(mr.n) FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day "
       "MEASURES COUNT(*) AS n PATTERN (x+) DEFINE x AS price >= 11) mr GROUP BY mr.symbol ORDER BY 1",
       [("a", 8)])
    ok("SELECT COUNT(*) FROM (SELECT symbol, price FROM ticker WHERE day > 1) AS s "
       "MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY price MEASURES COUNT(*) AS n PATTERN (x y) "
       "DEFINE x AS TRUE) AS mr", [(5,)])
    ok("SELECT t.price FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day MEASURES LAST(day) AS d "
       "PATTERN (x) DEFINE x AS price = 13) AS mr JOIN ticker AS t ON t.day = mr.d + 1 AND t.symbol = mr.symbol",
       [(12,)])
    ok("CREATE VIEW peaks AS SELECT * FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day "
       "MEASURES LAST(up.day) AS top PATTERN (up+ down) DEFINE up AS price > PREV(price), "
       "down AS price < PREV(price)) AS mr")
    ok("SELECT * FROM peaks ORDER BY 1, 2", [("a", 6)])
    # Prepared statements run the pattern again over current rows.
    ok("INSERT INTO ticker VALUES ('a', 10, 13), ('a', 11, 10)")
    ok("SELECT * FROM peaks ORDER BY 1, 2", [("a", 6), ("a", 10)])
    # Errors.
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x) DEFINE y AS TRUE) AS mr", -7,
          "DEFINE names a variable the pattern does not use")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one PATTERN (x) "
          "DEFINE x AS TRUE, x AS FALSE) AS mr", -8, "a pattern variable is defined twice")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one PATTERN (x) SUBSET x = (x) "
          "DEFINE x AS TRUE) AS mr", -8, "duplicate pattern variable")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one PATTERN (x y) "
          "SUBSET u = (x, y), w = (u, x) DEFINE x AS TRUE) AS mr", -7, "a subset lists pattern variables")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one PATTERN (x y) "
          "SUBSET u = (x, z) DEFINE x AS TRUE) AS mr", -7, "a subset lists pattern variables")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES FINAL LAST(price) AS p PATTERN (x) "
          "DEFINE x AS FINAL LAST(price) > 1) AS mr", -4, "FINAL is only allowed in MEASURES")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x) DEFINE x AS MATCH_NUMBER() > 1) mr",
          -4, "MATCH_NUMBER is only allowed in MEASURES")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES z.price AS p PATTERN (x) "
          "DEFINE x AS TRUE) AS mr", -7, "unknown pattern variable")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES LAST(x.price + y.price) AS p "
          "PATTERN (x y) DEFINE x AS TRUE) AS mr", -5, "a navigation must read one pattern variable")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES SUM(PREV(price)) AS p PATTERN (x) "
          "DEFINE x AS TRUE) AS mr", -4)
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES price AS p PATTERN (x) "
          "DEFINE x AS price > (SELECT 1)) AS mr", -5, "subqueries are not supported in MATCH_RECOGNIZE")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES price PATTERN (x) DEFINE x AS TRUE) mr",
          -4, "a measure needs a name")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x) DEFINE x AS price) AS mr", -5,
          "DEFINE requires a BOOLEAN condition")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x | ) DEFINE x AS price > 100 "
          "AFTER) AS mr", -4)
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x{3,2}) DEFINE x AS TRUE) AS mr", -4,
          "invalid row pattern quantifier")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY nothing PATTERN (x) DEFINE x AS TRUE) AS mr", -7,
          "unknown ORDER BY column")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES COUNT(*) AS day ALL ROWS PER MATCH "
          "PATTERN (x) DEFINE x AS TRUE) AS mr", -8, "duplicate column name in MATCH_RECOGNIZE output")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day ALL ROWS PER MATCH WITH UNMATCHED ROWS "
          "AFTER MATCH SKIP TO NEXT ROW PATTERN (x) DEFINE x AS TRUE) AS mr", -4)
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day PATTERN (x) DEFINE x AS TRUE) AS mr", -4,
          "ONE ROW PER MATCH needs PARTITION BY or MEASURES")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one AFTER MATCH SKIP TO FIRST x "
          "PATTERN (x y) DEFINE x AS TRUE) AS mr", -10,
          "AFTER MATCH SKIP would start the next match where this one started")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day MEASURES 1 AS one AFTER MATCH SKIP TO LAST y "
          "PATTERN (x y?) DEFINE y AS FALSE) AS mr", -10, "AFTER MATCH SKIP names a variable the match did not use")
    error("SELECT * FROM ticker MATCH_RECOGNIZE (ORDER BY day AFTER MATCH SKIP TO z PATTERN (x) "
          "DEFINE x AS TRUE) AS mr", -7)
    error("SELECT * FROM ticker AS a, ticker AS b MATCH_RECOGNIZE (ORDER BY day PATTERN (x) "
          "DEFINE x AS TRUE) AS mr", -4)
    # NULLs: one partition; ORDER BY places them by NULLS FIRST or LAST.
    ok("CREATE TABLE n (g INTEGER, k INTEGER)")
    ok("INSERT INTO n VALUES (NULL, 1), (1, 2), (NULL, 3), (1, NULL), (NULL, NULL), (2, 5)")
    ok("SELECT * FROM n MATCH_RECOGNIZE (PARTITION BY g ORDER BY k MEASURES COUNT(*) AS c, "
       "FIRST(k) AS f, LAST(k) AS l PATTERN (x+) DEFINE x AS TRUE) AS mr ORDER BY g NULLS FIRST",
       [(None, 3, None, 3), (1, 2, None, 2), (2, 1, 5, 5)])
    ok("SELECT * FROM n MATCH_RECOGNIZE (PARTITION BY g ORDER BY k DESC NULLS LAST MEASURES "
       "FIRST(k) AS f, LAST(k) AS l PATTERN (x+) DEFINE x AS TRUE) AS mr ORDER BY g NULLS FIRST",
       [(None, 3, None), (1, 2, None), (2, 5, 5)])
    ok("SELECT * FROM n MATCH_RECOGNIZE (ORDER BY k DESC MEASURES FIRST(k) AS f, LAST(k) AS l "
       "PATTERN (x+) DEFINE x AS TRUE) AS mr", [(5, None)])
    ok("SELECT * FROM n MATCH_RECOGNIZE (ORDER BY k ASC NULLS LAST MEASURES FIRST(k) AS f, LAST(k) AS l "
       "PATTERN (x+) DEFINE x AS TRUE) AS mr", [(1, None)])
    # An empty repetition does not repeat.
    ok("SELECT * FROM ticker MATCH_RECOGNIZE (PARTITION BY symbol ORDER BY day MEASURES COUNT(*) AS n "
       "PATTERN ((x*)*) DEFINE x AS TRUE) AS mr ORDER BY 1", [("a", 11), ("b", 3)])
    return count[0]


def main(path):
    rng = random.Random(20261214)
    checks = random_compare(path, rng)
    fixed = fixed_cases(Engine(path))
    print("MATCH_RECOGNIZE checks passed: %d random queries, %d fixed cases" % (checks, fixed))


if __name__ == "__main__":
    main(sys.argv[1])
