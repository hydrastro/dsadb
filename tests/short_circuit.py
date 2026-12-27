#!/usr/bin/env python3
"""AND and OR stop at a deciding operand, as in PostgreSQL.

Random expressions over a table of INTEGER, BIGINT and BOOLEAN columns
(zeros, NULLs and the ends of each range included) run in WHERE, in the
select list, under CASE and COALESCE, in an aggregate's FILTER, in HAVING
and in an UPDATE's WHERE, with literals and ? parameters, against a model
that evaluates left to right: FALSE AND x and TRUE OR x leave x unread,
so a guard such as x <> 0 AND 10 / x > 1 keeps the division from
failing, and every other operator reads all of its operands. A statement
fails when a row it evaluates raises an error (22012 or 22003), with the
SQLSTATE of one such row. The shapes reach each evaluator: the fast
filters, the INTEGER programs (as registers and as operand trees) and
the general interpreter. Each statement runs twice, the second time as
the prepared statement kept.

    python3 tests/short_circuit.py MODULE [SEEDS] [FIRST]
"""
import importlib.util
import random
import sys

INT = (-2 ** 31, 2 ** 31 - 1)
BIG = (-2 ** 63, 2 ** 63 - 1)
INTS = [None, 0, 0, 1, -1, 2, 3, 5, 10, 100, -7, 46341, 2 ** 31 - 1, -2 ** 31]
BIGS = [None, 0, 1, -1, 10, 3037000500, 2 ** 63 - 1, -2 ** 63]


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Fail(Exception):
    def __init__(self, state):
        Exception.__init__(self, state)
        self.state = state


def tdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b > 0) else -q


def ranged(v, kind):
    lo, hi = BIG if kind == "big" else INT
    if not lo <= v <= hi:
        raise Fail("22003")
    return v


# ---- expressions: (sql, kind, evaluate(row, params)) ----

def wider(a, b):
    return "big" if "big" in (a, b) else "int"


class Gen:
    def __init__(self, rng, columns):
        self.rng = rng
        self.columns = columns          # name -> kind
        self.params = []
        self.frozen = 0                 # Inside text written twice: no ? there.

    def literal(self, kind):
        rng = self.rng
        if kind == "bool":
            v = rng.choice([True, False, None])
            sql = "CAST(NULL AS BOOLEAN)" if v is None else ("TRUE" if v else "FALSE")
            return sql, "bool", lambda r: v
        v = rng.choice([0, 1, 2, 3, 10, 100, -1, -5, None, 7])
        if v is None:
            return "CAST(NULL AS INTEGER)", "int", lambda r: None
        return ("(%d)" % v if v < 0 else "%d" % v), "int", lambda r: v

    def column(self, kind):
        names = [n for n, k in self.columns.items() if k == kind or (kind == "int" and k == "big")]
        name = self.rng.choice(names)
        return name, self.columns[name], lambda r: r[name]

    def integer(self, depth):
        rng = self.rng
        pick = rng.randrange(10) if depth > 0 else rng.randrange(2)
        if pick == 0:
            return self.literal("int")
        if pick == 1:
            return self.column("int")
        if pick <= 4:
            op = rng.choice(["+", "-", "*", "/", "%"])
            a, b = self.integer(depth - 1), self.integer(depth - 1)
            kind = wider(a[1], b[1])
            return "(%s %s %s)" % (a[0], op, b[0]), kind, arith(op, a[2], b[2], kind)
        if pick == 5:
            a = self.integer(depth - 1)
            name = rng.choice(["-", "ABS"])
            return ("(-%s)" % a[0] if name == "-" else "ABS(%s)" % a[0]), a[1], negate(name, a[2], a[1])
        if pick == 6:
            # A guarded division: the divisor tested first.
            d = self.divisor(depth)
            n = self.integer(depth - 1)
            other = self.integer(depth - 1)
            kind = wider(wider(d[1], n[1]), other[1])
            cond = "(%s <> 0)" % d[0], "bool", compare("<>", d[2], lambda r: 0)
            value = "(%s / %s)" % (n[0], d[0]), wider(n[1], d[1]), arith("/", n[2], d[2], wider(n[1], d[1]))
            return case([(cond, value)], other, kind)
        if pick == 7:
            arms = [(self.boolean(depth - 1), self.integer(depth - 1)) for _ in range(rng.randint(1, 2))]
            other = self.integer(depth - 1)
            kind = other[1]
            for _, v in arms:
                kind = wider(kind, v[1])
            return case(arms, other, kind)
        if pick == 8:
            items = [self.integer(depth - 1) for _ in range(rng.randint(2, 3))]
            kind = "int"
            for i in items:
                kind = wider(kind, i[1])
            return "COALESCE(%s)" % ", ".join(i[0] for i in items), kind, coalesce([i[2] for i in items])
        # NULLIF has its first argument's type, as in PostgreSQL.
        a, b = self.integer(depth - 1), self.integer(depth - 1)
        return "NULLIF(%s, %s)" % (a[0], b[0]), a[1], nullif(a[2], b[2])

    def divisor(self, depth):
        self.frozen += 1
        d = self.integer(min(depth - 1, 1))
        self.frozen -= 1
        return d

    def boolean(self, depth):
        rng = self.rng
        pick = rng.randrange(9) if depth > 0 else rng.randrange(3)
        if pick == 0:
            return self.literal("bool")
        if pick == 1 and "bool" in self.columns.values():
            return self.column("bool")
        if pick <= 2:
            op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
            a = self.integer(max(depth - 1, 0))
            if rng.random() < 0.25 and not self.frozen:
                v = rng.choice([0, 1, 5, -1, 100])
                self.params.append(v)
                return "(%s %s ?)" % (a[0], op), "bool", compare(op, a[2], lambda r: v)
            b = self.integer(max(depth - 1, 0))
            return "(%s %s %s)" % (a[0], op, b[0]), "bool", compare(op, a[2], b[2])
        if pick <= 4:
            op = rng.choice(["AND", "OR"])
            a, b = self.boolean(depth - 1), self.boolean(depth - 1)
            return "(%s %s %s)" % (a[0], op, b[0]), "bool", logic(op, a[2], b[2])
        if pick == 5:
            # A guard and what it guards: x <> 0 AND n / x > m, x = 0 OR n % x < m.
            d = self.divisor(depth)
            n, m = self.integer(depth - 1), self.integer(depth - 1)
            op = rng.choice(["/", "%"])
            kind = wider(n[1], d[1])
            q = "(%s %s %s)" % (n[0], op, d[0]), kind, arith(op, n[2], d[2], kind)
            cmp = rng.choice(["<", ">", "=", "<>"])
            test = "(%s %s %s)" % (q[0], cmp, m[0]), "bool", compare(cmp, q[2], m[2])
            if rng.random() < 0.5:
                guard = "(%s <> 0)" % d[0], "bool", compare("<>", d[2], lambda r: 0)
                return "(%s AND %s)" % (guard[0], test[0]), "bool", logic("AND", guard[2], test[2])
            guard = "(%s = 0)" % d[0], "bool", compare("=", d[2], lambda r: 0)
            return "(%s OR %s)" % (guard[0], test[0]), "bool", logic("OR", guard[2], test[2])
        if pick == 6:
            a = self.boolean(depth - 1)
            return "(NOT %s)" % a[0], "bool", lambda r, f=a[2]: None if f(r) is None else not f(r)
        if pick == 7:
            a = self.integer(depth - 1) if rng.random() < 0.7 else self.boolean(depth - 1)
            neg = rng.random() < 0.5
            return ("(%s IS %sNULL)" % (a[0], "NOT " if neg else "")), "bool", \
                lambda r, f=a[2]: (f(r) is not None) if neg else (f(r) is None)
        arms = [(self.boolean(depth - 1), self.boolean(depth - 1))]
        return case(arms, self.boolean(depth - 1), "bool")


def arith(op, fa, fb, kind):
    def f(r):
        a = fa(r)
        b = fb(r)
        if a is None or b is None:
            return None
        if op == "+":
            return ranged(a + b, kind)
        if op == "-":
            return ranged(a - b, kind)
        if op == "*":
            return ranged(a * b, kind)
        if b == 0:
            raise Fail("22012")
        if op == "/":
            return ranged(tdiv(a, b), kind)
        return a - b * tdiv(a, b)
    return f


def negate(name, fa, kind):
    def f(r):
        a = fa(r)
        if a is None:
            return None
        return ranged(-a if name == "-" else abs(a), kind)
    return f


def compare(op, fa, fb):
    def f(r):
        a = fa(r)
        b = fb(r)
        if a is None or b is None:
            return None
        return {"=": a == b, "<>": a != b, "<": a < b, "<=": a <= b, ">": a > b, ">=": a >= b}[op]
    return f


def logic(op, fa, fb):
    decide = op == "OR"

    def f(r):
        a = fa(r)
        if a is decide:
            return a
        b = fb(r)
        if b is decide:
            return b
        if a is None or b is None:
            return None
        return not decide
    return f


def case(arms, other, kind):
    sql = "(CASE %s ELSE %s END)" % (" ".join("WHEN %s THEN %s" % (c[0], v[0]) for c, v in arms), other[0])

    def f(r):
        for c, v in arms:
            if c[2](r) is True:
                return v[2](r)
        return other[2](r)
    return sql, kind, f


def coalesce(fs):
    def f(r):
        for g in fs:
            v = g(r)
            if v is not None:
                return v
        return None
    return f


def nullif(fa, fb):
    def f(r):
        a = fa(r)
        b = fb(r)
        if a is None:
            return None
        return None if b is not None and a == b else a
    return f


def outcome(fn):
    """Evaluate: the value, or the Fail raised."""
    try:
        return fn(), None
    except Fail as e:
        return None, e.state


class Run:
    def __init__(self, dsadb, rng, checks):
        self.db = dsadb.connect()
        self.rng, self.checks = rng, checks
        self.rows = []
        cols = "id INTEGER PRIMARY KEY, k INTEGER, x INTEGER, y INTEGER, z INTEGER, w BIGINT, p BOOLEAN"
        self.db.execute("CREATE TABLE t (%s)" % cols)
        self.db.execute("CREATE TABLE u (%s, mark INTEGER)" % cols)
        for i in range(1, rng.randint(8, 40)):
            row = {"id": i, "k": rng.randint(1, 3), "x": rng.choice(INTS), "y": rng.choice(INTS),
                   "z": rng.choice(INTS), "w": rng.choice(BIGS), "p": rng.choice([None, True, False])}
            self.rows.append(row)
            values = (i, row["k"], row["x"], row["y"], row["z"], row["w"], row["p"])
            self.db.execute("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?)", values)
            self.db.execute("INSERT INTO u VALUES (?, ?, ?, ?, ?, ?, ?, 0)", values)
        self.columns = {"x": "int", "y": "int", "z": "int", "w": "big", "p": "bool"}

    def run(self, sql, params, want, states, what):
        """want: the rows when no row's evaluation fails; states: the
        SQLSTATEs rows raised (any of them may be the one reported)."""
        for attempt in range(2):
            try:
                got = self.db.execute(sql, tuple(params)) if params else self.db.execute(sql)
                state = None
            except Exception as exc:
                got, state = None, getattr(exc, "sqlstate", str(exc))
            if states:
                self.checks.eq(state in states, True, "%s (%s): got %r %r, want one of %r" %
                               (what, sql, state, got, sorted(states)))
            else:
                self.checks.eq((state, got), (None, want), "%s: %s %r" % (what, sql, params))

    def where(self, gen):
        b = gen.boolean(self.rng.randint(1, 4))
        want, states = [], set()
        for r in self.rows:
            v, state = outcome(lambda: b[2](r))
            if state:
                states.add(state)
            elif v is True:
                want.append((r["id"],))
        self.run("SELECT id FROM t WHERE %s ORDER BY id" % b[0], gen.params, want, states, "WHERE")

    def select(self, gen):
        i = gen.integer(self.rng.randint(1, 4))
        b = gen.boolean(self.rng.randint(1, 3))
        want, states = [], set()
        for r in self.rows:
            v, s1 = outcome(lambda: i[2](r))
            w, s2 = outcome(lambda: b[2](r))
            states |= {s for s in (s1, s2) if s}
            want.append((r["id"], v, w))
        params = list(gen.params)
        self.run("SELECT id, %s, %s FROM t ORDER BY id" % (i[0], b[0]), params, want, states, "select list")

    def aggregate(self, gen):
        b1 = gen.boolean(self.rng.randint(1, 3))
        b2 = gen.boolean(self.rng.randint(1, 3))
        n, total, states = 0, None, set()
        for r in self.rows:
            v, s1 = outcome(lambda: b1[2](r))
            w, s2 = outcome(lambda: b2[2](r))
            states |= {s for s in (s1, s2) if s}
            n += v is True
            total = (total or 0) + (1 if w is True else 0)
        sql = "SELECT count(*) FILTER (WHERE %s), sum(CASE WHEN %s THEN 1 ELSE 0 END) FROM t" % (b1[0], b2[0])
        self.run(sql, gen.params, [(n, total)], states, "aggregates")

    def having(self, gen):
        groups = {}
        for r in self.rows:
            groups.setdefault(r["k"], []).append(r)
        agg = Gen(self.rng, {"min(x)": "int", "max(y)": "int", "count(*)": "big"})
        b = agg.boolean(self.rng.randint(1, 3))
        want, states = [], set()
        for k in sorted(groups):
            rs = groups[k]
            xs = [r["x"] for r in rs if r["x"] is not None]
            ys = [r["y"] for r in rs if r["y"] is not None]
            g = {"min(x)": min(xs) if xs else None, "max(y)": max(ys) if ys else None, "count(*)": len(rs)}
            v, state = outcome(lambda: b[2](g))
            if state:
                states.add(state)
            elif v is True:
                want.append((k, len(rs)))
        sql = "SELECT k, count(*) FROM t GROUP BY k HAVING %s ORDER BY k" % b[0]
        self.run(sql, agg.params, want, states, "HAVING")

    def update(self, gen):
        b = gen.boolean(self.rng.randint(1, 3))
        marked, states = [], set()
        for r in self.rows:
            v, state = outcome(lambda: b[2](r))
            if state:
                states.add(state)
            elif v is True:
                marked.append((r["id"],))
        sql = "UPDATE u SET mark = 1 WHERE %s" % b[0]
        try:
            self.db.execute(sql, tuple(gen.params)) if gen.params else self.db.execute(sql)
            state = None
        except Exception as exc:
            state = getattr(exc, "sqlstate", str(exc))
        got = self.db.execute("SELECT id FROM u WHERE mark = 1 ORDER BY id")
        if states:
            self.checks.eq((state in states, got), (True, []), "UPDATE fails and changes nothing: " + sql)
        else:
            self.checks.eq((state, got), (None, marked), "UPDATE: " + sql)
        self.db.execute("UPDATE u SET mark = 0")

    def step(self):
        gen = Gen(self.rng, self.columns)
        self.rng.choice([self.where, self.where, self.select, self.aggregate, self.having, self.update])(gen)


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, got, want, what):
        self.count += 1
        if got != want:
            raise AssertionError("%s: got %r, want %r" % (what, got, want))


def fixed(dsadb, checks):
    """The guard idioms, through each evaluator's usual shape."""
    db = dsadb.connect()
    db.execute("CREATE TABLE f (id INTEGER PRIMARY KEY, x INTEGER, d DOUBLE PRECISION, n DECIMAL(9,2), s TEXT)")
    db.execute("INSERT INTO f VALUES (1, 0, 0, 0, 'a'), (2, 5, 2, 2.5, '12'), (3, 20, 4, 4, 'x9')")
    for sql, want in (("SELECT id FROM f WHERE x <> 0 AND 10 / x >= 1", [(2,)]),
                      ("SELECT id FROM f WHERE x = 0 OR 10 / x >= 1 ORDER BY id", [(1,), (2,)]),
                      ("SELECT id FROM f WHERE d <> 0 AND 10 / d > 3", [(2,)]),
                      ("SELECT id FROM f WHERE n <> 0 AND 10 / n > 3", [(2,)]),
                      ("SELECT id FROM f WHERE s ~ '^[0-9]+$' AND CAST(s AS INTEGER) > 5", [(2,)]),
                      ("SELECT id, x <> 0 AND 10 / x >= 1 FROM f ORDER BY id", [(1, False), (2, True), (3, False)]),
                      ("SELECT id, CASE WHEN x <> 0 AND 100 / (x + 1) > 4 THEN 1 ELSE 0 END FROM f ORDER BY id",
                       [(1, 0), (2, 1), (3, 0)]),
                      ("SELECT count(*) FILTER (WHERE x <> 0 AND 10 / x > 1) FROM f", [(1,)]),
                      ("SELECT id FROM f WHERE NOT (x = 0 OR 10 / x < 1)", [(2,)]),
                      ("SELECT id FROM f WHERE x <> ? AND 10 / x > ?", [(2,)])):
        got = db.execute(sql, (0, 1)) if "?" in sql else db.execute(sql)
        checks.eq(got, want, sql)
    # The order is the written one: a guard after what it guards is late.
    try:
        db.execute("SELECT id FROM f WHERE 10 / x > 1 AND x <> 0")
        state = None
    except Exception as exc:
        state = getattr(exc, "sqlstate", None)
    checks.eq(state, "22012", "a guard written after the division")
    db.execute("CREATE TABLE c (x INTEGER CHECK (x = 0 OR 10 / x > 0))")
    db.execute("INSERT INTO c VALUES (0), (5)")
    checks.eq(db.execute("SELECT count(*) FROM c"), [(2,)], "a CHECK with a guard")
    db.close()


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks)
        try:
            for _ in range(150):
                run.step()
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    fixed(dsadb, checks)
    print("short circuit: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
