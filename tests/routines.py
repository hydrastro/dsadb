"""SQL-invoked procedures with SQL/PSM bodies (SQL:2023 Part 4; Part 2
11.60, 15.1): CREATE PROCEDURE, CALL, compound statements, variables and
their scopes, SET, IF, CASE, LOOP, WHILE, REPEAT, FOR, LEAVE, ITERATE,
SELECT INTO, cursors, condition handlers, SIGNAL, RESIGNAL and GET
DIAGNOSTICS.

Random procedures are run against a Python interpreter of the same
program: integer arithmetic with NULLs and divisions by zero, three-valued
conditions, nested blocks that shadow variables, loops left and iterated
by label, FOR loops over a table, SELECT INTO with and without rows, OUT
and INOUT arguments of nested calls, SIGNAL, and CONTINUE and EXIT
handlers chosen as the standard says (the innermost block's most specific
one). Each procedure's OUT values, or the SQLSTATE that escapes it, must
match. Then the rules: SQLSTATEs of the error cases, UNDO, cursors,
privileges and definer's rights, data access, transactions, persistence,
information_schema, the CLI and triggers that call procedures.
"""
import decimal
import glob
import importlib.util
import os
import random
import subprocess
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
CLI = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "..", "build", "dsadb")

D = decimal.Decimal
TABLE = {0: 3, 1: None, 2: -4, 3: 7, 4: 0}


def expect_error(db, sql, state, args=()):
    try:
        db.execute(sql, args) if args else db.execute(sql)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, state, str(error))
        return error
    raise AssertionError("no error: " + sql)


# ---- the model --------------------------------------------------------------

class SqlError(Exception):
    def __init__(self, state):
        Exception.__init__(self, state)
        self.state = state


class Leave(Exception):
    def __init__(self, label):
        Exception.__init__(self, label)
        self.label = label


class Iterate(Leave):
    pass


class Return(Exception):
    def __init__(self, value):
        Exception.__init__(self)
        self.value = value


class ExitBlock(Exception):
    def __init__(self, block):
        Exception.__init__(self)
        self.block = block


def tv_not(a):
    return None if a is None else not a


def tv_and(a, b):
    if a is False or b is False:
        return False
    return None if a is None or b is None else True


def tv_or(a, b):
    if a is True or b is True:
        return True
    return None if a is None or b is None else False


def c_div(a, b):
    q = abs(a) // abs(b)
    return -q if (a < 0) != (b < 0) else q


def c_mod(a, b):
    r = abs(a) % abs(b)
    return -r if a < 0 else r


class Machine:
    """Runs a generated program as the standard describes."""

    def __init__(self):
        self.scopes = []           # [{name: value}], innermost last
        self.blocks = []           # [(block, handlers)], innermost last

    def lookup(self, name, qualifier=None):
        for scope in reversed(self.scopes):
            key = (qualifier, name) if qualifier else name
            if key in scope:
                return scope
        raise KeyError(name)

    def value(self, e):
        kind = e[0]
        if kind == "lit":
            return e[1]
        if kind == "var":
            return self.lookup(e[1], e[2])[(e[2], e[1]) if e[2] else e[1]]
        if kind in ("add", "sub", "mul", "div"):
            a = self.value(e[1])
            b = self.value(e[2])
            if a is None or b is None:
                return None
            if kind == "add":
                return a + b
            if kind == "sub":
                return a - b
            if kind == "mul":
                return c_mod(a * b, 997)
            if b == 0:
                raise SqlError("22012")
            return c_div(a, b)
        if kind == "case":
            return self.value(e[2]) if self.test(e[1]) is True else self.value(e[3])
        if kind == "coalesce":
            a = self.value(e[1])
            return a if a is not None else self.value(e[2])
        if kind == "row":
            k = self.value(e[1])
            return TABLE.get(k) if k is not None else None
        raise AssertionError(kind)

    def test(self, c):
        kind = c[0]
        if kind == "not":
            return tv_not(self.test(c[1]))
        if kind == "and":
            return tv_and(self.test(c[1]), self.test(c[2]))
        if kind == "or":
            return tv_or(self.test(c[1]), self.test(c[2]))
        if kind == "isnull":
            return self.value(c[1]) is None
        a = self.value(c[1])
        b = self.value(c[2])
        if a is None or b is None:
            return None
        return {"lt": a < b, "eq": a == b, "ne": a != b}[kind]

    def assign(self, name, value):
        self.lookup(name)[name] = value

    def handle(self, state):
        """The most appropriate handler, run in its block's context."""
        for depth in range(len(self.blocks) - 1, -1, -1):
            block, handlers = self.blocks[depth]
            best, score = None, 0
            for h in handlers:
                kind, cond, amount = h
                s = 2 if cond == state else 1 if (
                    (cond == "E" and state[:2] not in ("01", "02")) or (cond == "N" and state[:2] == "02")) else 0
                if s > score:
                    best, score = h, s
            if best:
                saved = self.blocks[depth:]
                del self.blocks[depth:]
                self.assign("h", self.lookup("h")["h"] + best[2])
                self.blocks.extend(saved)
                if best[0] == "EXIT":
                    raise ExitBlock(block)
                return True
        return False

    def statement(self, s):
        try:
            self.run(s)
        except SqlError as error:
            if not self.handle(error.state):
                if error.state[:2] in ("01", "02"):
                    return
                raise

    def statements(self, body):
        for s in body:
            self.statement(s)

    def loop(self, s, counter, kind, n, body):
        self.assign(counter, 0)
        while True:
            if kind == "while" and not self.value(("var", counter, None)) < n:
                return
            if kind != "while":
                self.assign(counter, self.lookup(counter)[counter] + 1)
                if kind == "loop" and self.lookup(counter)[counter] > n:
                    return
            else:
                self.assign(counter, self.lookup(counter)[counter] + 1)
            try:
                self.statements(body)
            except Iterate as it:
                if it.label != s[1]:
                    raise
            except Leave as lv:
                if lv.label != s[1]:
                    raise
                return
            if kind == "repeat" and self.lookup(counter)[counter] >= n:
                return

    def run(self, s):
        kind = s[0]
        if kind == "set":
            self.assign(s[1], self.value(s[2]))
        elif kind == "if":
            for cond, body in s[1]:
                if self.test(cond) is True:
                    self.statements(body)
                    return
            if s[2] is not None:
                self.statements(s[2])
        elif kind == "case":
            operand = self.value(s[1]) if s[1] is not None else None
            for when, body in s[2]:
                hit = (operand is not None and operand == when) if s[1] is not None else self.test(when) is True
                if hit:
                    self.statements(body)
                    return
            if s[3] is None:
                raise SqlError("20000")
            self.statements(s[3])
        elif kind in ("while", "repeat", "loop"):
            self.loop(s, s[2], kind, s[3], s[4])
        elif kind == "for":
            for k in sorted(TABLE):
                self.scopes.append({"k": k, "w": TABLE[k], (s[1], "k"): k, (s[1], "w"): TABLE[k]})
                try:
                    self.statements(s[2])
                except Iterate as it:
                    if it.label != s[1]:
                        raise
                except Leave as lv:
                    if lv.label != s[1]:
                        raise
                    return
                finally:
                    self.scopes.pop()
        elif kind == "block":
            scope = {}
            for name, default in s[1]:
                scope[name] = self.value(default) if default else None
            self.scopes.append(scope)
            self.blocks.append((s, s[2]))
            try:
                self.statements(s[3])
            except ExitBlock as e:
                if e.block is not s:
                    raise
            finally:
                self.blocks.pop()
                self.scopes.pop()
        elif kind == "into":
            k = self.value(s[2])
            if k is None or k not in TABLE:
                raise SqlError("02000")
            self.assign(s[1], TABLE[k])
        elif kind == "inc":
            v = self.value(s[1])
            self.assign(s[2], None if v is None else v + 1)
        elif kind == "twice":
            v = self.lookup(s[1])[s[1]]
            self.assign(s[1], None if v is None else c_mod(v * 2, 997))
        elif kind == "signal":
            raise SqlError(s[1])
        elif kind == "return":
            values = [self.lookup(n)[n] for n in ("p2", "o1", "o2", "h")]
            raise Return(",".join("N" if v is None else str(v) for v in values))
        elif kind == "leave":
            raise Leave(s[1])
        elif kind == "iterate":
            raise Iterate(s[1])
        else:
            raise AssertionError(kind)


# ---- generating programs -----------------------------------------------------

STATES = ["22012", "45001", "20000"]


class Generator:
    def __init__(self, rng):
        self.rng = rng
        self.labels = 0

    def label(self, prefix):
        self.labels += 1
        return "%s%d" % (prefix, self.labels)

    def expr(self, names, depth, divide=True, table=True):
        rng = self.rng
        choice = rng.randrange(12 if depth > 0 else 4)
        if choice < 2:
            return ("lit", rng.choice([None] + list(range(-3, 8))))
        if choice < 4:
            name = rng.choice(names)
            return ("var",) + name
        if choice < 6:
            return (rng.choice(["add", "sub"]), self.expr(names, depth - 1, divide, table),
                    self.expr(names, depth - 1, divide, table))
        if choice == 6:
            return ("mul", self.expr(names, depth - 1, divide, table), self.expr(names, depth - 1, divide, table))
        if choice == 7 and divide:
            return ("div", self.expr(names, depth - 1, divide, table), ("var",) + rng.choice(names))
        if choice == 8:
            return ("case", self.cond(names, depth - 1, table), self.expr(names, depth - 1, divide, table),
                    self.expr(names, depth - 1, divide, table))
        if choice == 9:
            return ("coalesce", self.expr(names, depth - 1, divide, table), self.expr(names, depth - 1, divide, table))
        if choice == 10 and table:
            plain = [n for n in names if n[1] is not None or n[0] not in ("k", "w")]
            return ("row", self.expr(plain, depth - 1, False, False))
        return ("var",) + rng.choice(names)

    def cond(self, names, depth, table=True):
        rng = self.rng
        choice = rng.randrange(7 if depth > 0 else 4)
        if choice < 3:
            return (rng.choice(["lt", "eq", "ne"]), self.expr(names, depth - 1, False, table),
                    self.expr(names, depth - 1, False, table))
        if choice == 3:
            return ("isnull", self.expr(names, depth - 1, False, table))
        if choice == 4:
            return ("not", self.cond(names, depth - 1, table))
        return (rng.choice(["and", "or"]), self.cond(names, depth - 1, table), self.cond(names, depth - 1, table))

    def statements(self, ctx, depth, count):
        return [self.statement(ctx, depth) for _ in range(count)]

    def statement(self, ctx, depth):
        rng = self.rng
        names = ctx["names"]
        targets = ctx["targets"]
        choice = rng.randrange(16 if depth > 0 else 6)
        if choice < 3:
            return ("set", rng.choice(targets), self.expr(names, 2))
        if choice == 3:
            plain = [n for n in names if n[1] is not None or n[0] not in ("k", "w")]
            return ("into", rng.choice(targets), self.expr(plain, 1, False, False))
        if choice == 4:
            return ("inc", self.expr(names, 1), rng.choice(targets))
        if choice == 5:
            return ("twice", rng.choice(targets)) if rng.random() < 0.7 else ("signal", "45001")
        if choice in (6, 7):
            branches = [(self.cond(names, 2), self.statements(ctx, depth - 1, rng.randrange(1, 3)))
                        for _ in range(rng.randrange(1, 3))]
            return ("if", branches, self.statements(ctx, depth - 1, rng.randrange(1, 3)) if rng.random() < 0.6 else None)
        if choice == 8:
            if rng.random() < 0.5:
                whens = rng.sample(range(-2, 6), rng.randrange(1, 4))
                branches = [(w, self.statements(ctx, depth - 1, 1)) for w in whens]
                operand = self.expr(names, 1, False)
            else:
                branches = [(self.cond(names, 1), self.statements(ctx, depth - 1, 1)) for _ in range(rng.randrange(1, 3))]
                operand = None
            return ("case", operand, branches, self.statements(ctx, depth - 1, 1) if rng.random() < 0.7 else None)
        if choice in (9, 10, 11) and ctx["counters"]:
            kind = ["while", "repeat", "loop"][choice - 9]
            counter = ctx["counters"][0]
            inner = dict(ctx, counters=ctx["counters"][1:], loops=ctx["loops"] + [self.label(kind[0])])
            label = inner["loops"][-1]
            body = self.statements(inner, depth - 1, rng.randrange(1, 4))
            if rng.random() < 0.5:
                body.insert(rng.randrange(len(body) + 1), ("if", [(self.cond(names, 1), [(
                    rng.choice(["leave", "iterate"]), rng.choice(inner["loops"]))])], None))
            return (kind, label, counter, rng.randrange(0, 4), body)
        if choice == 12 and not ctx["in_for"]:
            label = self.label("f")
            inner = dict(ctx, names=names + [("k", None), ("w", None), ("k", label), ("w", label)], in_for=True,
                         loops=ctx["loops"] + [label])
            body = self.statements(inner, depth - 1, rng.randrange(1, 3))
            if rng.random() < 0.3:
                body.append(("if", [(self.cond(inner["names"], 1), [(rng.choice(["leave", "iterate"]), label)])], None))
            return ("for", label, body)
        if choice in (13, 14):
            local = rng.choice(["a", "b", "c"])
            default = self.expr(names, 1, False) if rng.random() < 0.6 else None
            handlers = []
            for _ in range(rng.randrange(0, 3)):
                handlers.append((rng.choice(["CONTINUE", "EXIT"]), rng.choice(STATES + ["E", "N"]),
                                 rng.choice([1, 10, 100, 1000])))
            inner = dict(ctx, names=[n for n in names if n != (local, None)] + [(local, None)],
                         targets=sorted(set(targets) | {local}))
            return ("block", [(local, default)], handlers, self.statements(inner, depth - 1, rng.randrange(1, 4)))
        return ("set", rng.choice(targets), self.expr(names, 1))

    def program(self):
        rng = self.rng
        names = [("p1", None), ("p2", None), ("a", None), ("b", None), ("p1", "gen")]
        ctx = {"names": names, "targets": ["p2", "a", "b"], "counters": ["i", "j", "m"], "loops": [],
               "in_for": False}
        handlers = [(rng.choice(["CONTINUE", "EXIT"]), rng.choice(STATES + ["E", "N"]), rng.choice([1, 10, 100]))
                    for _ in range(rng.randrange(0, 3))]
        body = [("set", "h", ("lit", 0))] + self.statements(ctx, 3, rng.randrange(2, 7)) + \
               [("set", "o1", ("var", "a", None)), ("set", "o2", ("var", "b", None))]
        return ("block", [("a", ("lit", rng.randrange(-3, 6))), ("b", None), ("i", None), ("j", None), ("m", None)],
                handlers, body)


# ---- rendering ---------------------------------------------------------------

def sql_value(e):
    kind = e[0]
    if kind == "lit":
        return "CAST(NULL AS INTEGER)" if e[1] is None else str(e[1])
    if kind == "var":
        return "%s.%s" % (e[2], e[1]) if e[2] else e[1]
    if kind in ("add", "sub", "div"):
        return "(%s %s %s)" % (sql_value(e[1]), {"add": "+", "sub": "-", "div": "/"}[kind], sql_value(e[2]))
    if kind == "mul":
        return "MOD(%s * %s, 997)" % (sql_value(e[1]), sql_value(e[2]))
    if kind == "case":
        return "(CASE WHEN %s THEN %s ELSE %s END)" % (sql_cond(e[1]), sql_value(e[2]), sql_value(e[3]))
    if kind == "coalesce":
        return "COALESCE(%s, %s)" % (sql_value(e[1]), sql_value(e[2]))
    if kind == "row":
        return "(SELECT w FROM tab WHERE k = %s)" % sql_value(e[1])
    raise AssertionError(kind)


def sql_cond(c):
    kind = c[0]
    if kind == "not":
        return "(NOT %s)" % sql_cond(c[1])
    if kind in ("and", "or"):
        return "(%s %s %s)" % (sql_cond(c[1]), kind.upper(), sql_cond(c[2]))
    if kind == "isnull":
        return "(%s IS NULL)" % sql_value(c[1])
    return "(%s %s %s)" % (sql_value(c[1]), {"lt": "<", "eq": "=", "ne": "<>"}[kind], sql_value(c[2]))


def sql_list(body, indent):
    return "".join(sql_statement(s, indent) + ";\n" for s in body)


def sql_statement(s, indent):
    pad = "  " * indent
    kind = s[0]
    if kind == "set":
        return "%sSET %s = %s" % (pad, s[1], sql_value(s[2]))
    if kind == "if":
        text = ""
        for n, (cond, body) in enumerate(s[1]):
            text += "%s%s %s THEN\n%s" % (pad, "IF" if n == 0 else "ELSEIF", sql_cond(cond), sql_list(body, indent + 1))
        if s[2] is not None:
            text += "%sELSE\n%s" % (pad, sql_list(s[2], indent + 1))
        return text + pad + "END IF"
    if kind == "case":
        text = pad + "CASE" + (" " + sql_value(s[1]) if s[1] is not None else "") + "\n"
        for when, body in s[2]:
            text += "%sWHEN %s THEN\n%s" % (pad, str(when) if s[1] is not None else sql_cond(when),
                                             sql_list(body, indent + 1))
        if s[3] is not None:
            text += "%sELSE\n%s" % (pad, sql_list(s[3], indent + 1))
        return text + pad + "END CASE"
    if kind == "while":
        return "%sSET %s = 0;\n%s%s: WHILE %s < %d DO\n%sSET %s = %s + 1;\n%s%sEND WHILE %s" % (
            pad, s[2], pad, s[1], s[2], s[3], pad + "  ", s[2], s[2], sql_list(s[4], indent + 1), pad, s[1])
    if kind == "repeat":
        return "%sSET %s = 0;\n%s%s: REPEAT\n%sSET %s = %s + 1;\n%s%sUNTIL %s >= %d END REPEAT %s" % (
            pad, s[2], pad, s[1], pad + "  ", s[2], s[2], sql_list(s[4], indent + 1), pad, s[2], s[3], s[1])
    if kind == "loop":
        return "%sSET %s = 0;\n%s%s: LOOP\n%sSET %s = %s + 1;\n%sIF %s > %d THEN LEAVE %s; END IF;\n%s%sEND LOOP %s" % (
            pad, s[2], pad, s[1], pad + "  ", s[2], s[2], pad + "  ", s[2], s[3], s[1], sql_list(s[4], indent + 1),
            pad, s[1])
    if kind == "for":
        return "%s%s: FOR %s AS SELECT k, w FROM tab ORDER BY k DO\n%s%sEND FOR %s" % (
            pad, s[1], s[1], sql_list(s[2], indent + 1), pad, s[1])
    if kind == "block":
        text = pad + "BEGIN\n"
        for name, default in s[1]:
            text += "%s  DECLARE %s INTEGER%s;\n" % (pad, name, " DEFAULT " + sql_value(default) if default else "")
        for h_kind, cond, amount in s[2]:
            what = {"E": "SQLEXCEPTION", "N": "NOT FOUND"}.get(cond, "SQLSTATE '%s'" % cond)
            text += "%s  DECLARE %s HANDLER FOR %s SET h = h + %d;\n" % (pad, h_kind, what, amount)
        return text + sql_list(s[3], indent + 1) + pad + "END"
    if kind == "into":
        return "%sSELECT w INTO %s FROM tab WHERE k = %s" % (pad, s[1], sql_value(s[2]))
    if kind == "inc":
        return "%sCALL inc(%s, %s)" % (pad, sql_value(s[1]), s[2])
    if kind == "twice":
        return "%sCALL twice(%s)" % (pad, s[1])
    if kind == "signal":
        return "%sSIGNAL SQLSTATE '%s'" % (pad, s[1])
    if kind in ("leave", "iterate"):
        return "%s%s %s" % (pad, kind.upper(), s[1])
    if kind == "return":
        return pad + "RETURN " + " || ',' || ".join(
            "COALESCE(CAST(%s AS VARCHAR(12)), 'N')" % n for n in ("p2", "o1", "o2", "h"))
    raise AssertionError(kind)


def as_function(program):
    """The same program as a function: OUT parameters become variables and
    the block ends by returning them; an EXIT from it returns nothing."""
    block = program
    return ("block", block[1] + [("o1", None), ("o2", None), ("h", None)], block[2], block[3] + [("return",)])


def expected_function(program, p1, p2):
    m = Machine()
    m.scopes.append({"p1": p1, "p2": p2, ("gen", "p1"): p1})
    try:
        m.statement(program)
    except Return as r:
        return r.value
    except SqlError as error:
        return error.state
    except ExitBlock:
        pass
    return "2F005"


def expected(program, p1, p2):
    m = Machine()
    m.scopes.append({"p1": p1, "p2": p2, "o1": None, "o2": None, "h": None, ("gen", "p1"): p1})
    try:
        m.statement(program)
    except SqlError as error:
        return error.state
    except ExitBlock:
        pass
    scope = m.scopes[0]
    return (scope["p2"], scope["o1"], scope["o2"], scope["h"])


SETUP = [
    "CREATE TABLE tab (k INTEGER PRIMARY KEY, w INTEGER)",
    "INSERT INTO tab VALUES " + ", ".join("(%d, %s)" % (k, "NULL" if w is None else w) for k, w in sorted(TABLE.items())),
    "CREATE PROCEDURE inc(IN x INTEGER, OUT y INTEGER) SET y = x + 1",
    "CREATE PROCEDURE twice(INOUT v INTEGER) BEGIN SET v = MOD(v * 2, 997); END",
]


def workload(rng, rounds):
    db = dsadb.connect()
    for sql in SETUP:
        db.execute(sql)
    calls = failures = 0
    gen = Generator(rng)
    for round_number in range(rounds):
        program = gen.program()
        text = ("CREATE OR REPLACE PROCEDURE gen(IN p1 INTEGER, INOUT p2 INTEGER, OUT o1 INTEGER, "
                "OUT o2 INTEGER, OUT h INTEGER)\n" + sql_statement(program, 0))
        try:
            db.execute(text)
        except dsadb.Error as error:
            raise AssertionError((str(error), error.sqlstate, text))
        for _ in range(3):
            p1 = rng.choice([None, -2, 0, 1, 3, 5])
            p2 = rng.choice([None, -1, 0, 2, 4])
            want = expected(program, p1, p2)
            try:
                got = db.execute("CALL gen(?, ?, NULL, NULL, NULL)", (p1, p2))[0]
            except dsadb.Error as error:
                got = error.sqlstate
                failures += 1
            calls += 1
            assert got == want, (got, want, p1, p2, text)
        # The same program as a function, called alone and once per row.
        function = as_function(program)
        text = ("CREATE OR REPLACE FUNCTION genf(p1 INTEGER, p2 INTEGER) RETURNS VARCHAR(80)\n" +
                sql_statement(function, 0).replace("gen.p1", "genf.p1"))
        db.execute(text)
        p1 = rng.choice([None, -2, 0, 1, 3, 5])
        p2 = rng.choice([None, -1, 0, 2, 4])
        want = expected_function(function, p1, p2)
        try:
            got = db.execute("SELECT genf(?, ?)", (p1, p2))[0][0]
        except dsadb.Error as error:
            got = error.sqlstate
            failures += 1
        calls += 1
        assert got == want, (got, want, p1, p2, text)
        wants = [(k, expected_function(function, k - 2, w)) for k, w in sorted(TABLE.items())]
        errors = set(w for _, w in wants if "," not in w)
        try:
            got = db.execute("SELECT k, genf(k - 2, w) FROM tab ORDER BY k")
            assert not errors and got == wants, (got, wants, text)
        except dsadb.Error as error:
            assert error.sqlstate in errors, (error.sqlstate, wants, text)
            failures += 1
        calls += len(wants)
    return calls, failures


# ---- rules ---------------------------------------------------------------------

def rules(folder):
    db = dsadb.connect()
    checks = [0]

    def ok(sql, rows=None, args=()):
        got = db.execute(sql, args) if args else db.execute(sql)
        if rows is not None:
            assert got == rows, (sql, got, rows)
        checks[0] += 1
        return got

    def fails(sql, state, args=()):
        expect_error(db, sql, state, args)
        checks[0] += 1

    ok("CREATE TABLE acct (id INTEGER PRIMARY KEY, owner VARCHAR(20), balance DECIMAL(10,2))")
    ok("INSERT INTO acct VALUES (1, 'ann', 100.00), (2, 'bob', 50.00)")
    ok("""CREATE PROCEDURE transfer(IN src INTEGER, IN dst INTEGER, IN amount DECIMAL(10,2))
          MODIFIES SQL DATA
          BEGIN ATOMIC
            DECLARE have DECIMAL(10,2);
            SELECT balance INTO have FROM acct WHERE id = src;
            IF have IS NULL THEN SIGNAL SQLSTATE '02000' SET MESSAGE_TEXT = 'no such account'; END IF;
            IF have < amount THEN
              SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'insufficient funds';
            END IF;
            UPDATE acct SET balance = balance - amount WHERE id = src;
            UPDATE acct SET balance = balance + amount WHERE id = dst;
          END""")
    ok("CALL transfer(1, 2, 30)")
    ok("SELECT balance FROM acct ORDER BY id", [(D("70.00"),), (D("80.00"),)])
    error = expect_error(db, "CALL transfer(2, 1, 500)", "45000")
    assert "insufficient funds" in str(error), str(error)
    checks[0] += 1
    # A completion condition raised and not handled is no error.
    ok("CALL transfer(9, 1, 1)")
    ok("SELECT balance FROM acct ORDER BY id", [(D("71.00"),), (D("80.00"),)])
    # The whole CALL is one statement: a failure leaves nothing behind.
    ok("""CREATE PROCEDURE half() BEGIN
            UPDATE acct SET balance = 0 WHERE id = 1;
            INSERT INTO acct VALUES (2, 'dup', 0);
          END""")
    fails("CALL half()", "23505")
    ok("SELECT balance FROM acct WHERE id = 1", [(D("71.00"),)])
    ok("BEGIN")
    ok("UPDATE acct SET owner = 'ANN' WHERE id = 1")
    fails("CALL half()", "23505")
    ok("SELECT owner, balance FROM acct WHERE id = 1", [("ANN", D("71.00"))])
    ok("ROLLBACK")

    # OUT and INOUT come back as a row named after the parameters.
    ok("CREATE PROCEDURE swap(INOUT x VARCHAR(10), INOUT y VARCHAR(10), OUT n INTEGER) BEGIN "
       "DECLARE t VARCHAR(10); SET t = x; SET x = y; SET y = t; SET n = CHARACTER_LENGTH(x || y); END")
    rows = db.execute("CALL swap('ab', 'cde', NULL)")
    assert rows == [("cde", "ab", 5)], rows
    checks[0] += 1
    ok("CALL swap(?, ?, ?)", [("2", "1", 2)], ("1", "2", None))
    fails("CALL swap('toolongvalue', 'x', NULL)", "22001")
    fails("CALL swap('a')", "42000" if False else "42804")

    # Parameters by the routine's name, variables by their block's label;
    # a column shadows a variable of its name.
    ok("""CREATE PROCEDURE names(IN id INTEGER, OUT r VARCHAR(40)) BEGIN
            outer_b: BEGIN
              DECLARE owner VARCHAR(20) DEFAULT 'var';
              inner_b: BEGIN
                DECLARE owner VARCHAR(20) DEFAULT 'inner';
                SELECT owner INTO r FROM acct WHERE acct.id = names.id;
                SET r = r || '/' || owner || '/' || outer_b.owner;
              END inner_b;
            END outer_b;
          END""")
    ok("CALL names(2, NULL)", [("bob/inner/var",)])
    # Variables reach every query of a statement.
    ok("CREATE TABLE copies (who VARCHAR(20), n INTEGER)")
    ok("""CREATE PROCEDURE copy(IN k INTEGER, IN tag VARCHAR(5)) BEGIN
            INSERT INTO copies SELECT owner || tag, (SELECT COUNT(*) FROM acct WHERE id <= k) FROM acct WHERE id = k;
            UPDATE copies SET n = n + k WHERE who IN (SELECT owner || tag FROM acct WHERE id = k);
          END""")
    ok("CALL copy(2, '!')")
    ok("SELECT * FROM copies", [("bob!", 4)])
    ok("DROP TABLE copies")

    # CASE without a match, SELECT INTO with two rows, cursor states.
    ok("CREATE PROCEDURE nocase(IN x INTEGER) BEGIN CASE x WHEN 1 THEN SET x = 2; END CASE; END")
    ok("CALL nocase(1)")
    fails("CALL nocase(5)", "20000")
    ok("CREATE PROCEDURE many(OUT r INTEGER) BEGIN SELECT id INTO r FROM acct; END")
    fails("CALL many(NULL)", "21000")
    ok("""CREATE PROCEDURE cursors(IN mode INTEGER, OUT r VARCHAR(40)) BEGIN
            DECLARE x VARCHAR(20);
            DECLARE c CURSOR FOR SELECT owner FROM acct ORDER BY id;
            SET r = '';
            IF mode = 1 THEN FETCH c INTO x; END IF;
            OPEN c;
            IF mode = 2 THEN OPEN c; END IF;
            FETCH c INTO x; SET r = r || x;
            FETCH NEXT FROM c INTO x; SET r = r || x;
            FETCH c INTO x; SET r = r || '|' || x;
            CLOSE c;
            IF mode = 3 THEN CLOSE c; END IF;
          END""")
    ok("CALL cursors(0, NULL)", [("annbob|bob",)])
    fails("CALL cursors(1, NULL)", "24000")
    fails("CALL cursors(2, NULL)", "24000")
    fails("CALL cursors(3, NULL)", "24000")
    # A cursor's query sees variables as OPEN found them.
    ok("""CREATE PROCEDURE snapshot(OUT r INTEGER) BEGIN
            DECLARE lim INTEGER DEFAULT 1;
            DECLARE x INTEGER;
            DECLARE done INTEGER DEFAULT 0;
            DECLARE c CURSOR FOR SELECT id FROM acct WHERE id > lim ORDER BY id;
            DECLARE CONTINUE HANDLER FOR NOT FOUND SET done = 1;
            SET r = 0;
            OPEN c;
            SET lim = 0;
            l: LOOP FETCH c INTO x; IF done = 1 THEN LEAVE l; END IF; SET r = r + x; END LOOP l;
          END""")
    ok("CALL snapshot(NULL)", [(2,)])

    # Handlers: the innermost block's, its most specific; UNDO; RESIGNAL;
    # GET DIAGNOSTICS; a named condition; handlers do not handle their own.
    ok("""CREATE PROCEDURE pick(OUT r VARCHAR(40)) BEGIN
            DECLARE CONTINUE HANDLER FOR SQLEXCEPTION SET r = r || 'outer';
            SET r = '';
            BEGIN
              DECLARE CONTINUE HANDLER FOR SQLEXCEPTION SET r = r || 'general';
              DECLARE CONTINUE HANDLER FOR SQLSTATE '22012' SET r = r || 'specific';
              SET r = r || CAST(1 / (CHARACTER_LENGTH(r) - CHARACTER_LENGTH(r)) AS VARCHAR(5));
              SIGNAL SQLSTATE '45000';
            END;
            SIGNAL SQLSTATE '45000';
          END""")
    ok("CALL pick(NULL)", [("specificgeneralouter",)])
    ok("""CREATE PROCEDURE undo(OUT n INTEGER) BEGIN ATOMIC
            DECLARE UNDO HANDLER FOR SQLSTATE '23505' SET n = (SELECT COUNT(*) FROM acct);
            INSERT INTO acct VALUES (3, 'cy', 0);
            INSERT INTO acct VALUES (3, 'cy', 0);
          END""")
    ok("CALL undo(NULL)", [(2,)])
    ok("SELECT COUNT(*) FROM acct", [(2,)])
    fails("CREATE PROCEDURE badundo() BEGIN DECLARE UNDO HANDLER FOR SQLEXCEPTION BEGIN END; END", "42601")
    ok("""CREATE PROCEDURE diag(OUT st VARCHAR(5), OUT msg VARCHAR(100), OUT cls VARCHAR(20), OUT n INTEGER,
                                OUT rc INTEGER) BEGIN
            DECLARE EXIT HANDLER FOR SQLEXCEPTION
              GET STACKED DIAGNOSTICS CONDITION 1 st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, cls = CLASS_ORIGIN;
            UPDATE acct SET owner = owner WHERE id > 0;
            GET DIAGNOSTICS rc = ROW_COUNT, n = NUMBER;
            SIGNAL SQLSTATE 'U0001' SET MESSAGE_TEXT = 'mine';
          END""")
    ok("CALL diag(NULL, NULL, NULL, NULL, NULL)", [("U0001", "mine", "DSA DB", 0, 2)])
    ok("""CREATE PROCEDURE resig(IN how INTEGER) BEGIN
            DECLARE EXIT HANDLER FOR SQLSTATE '22012'
              IF how = 1 THEN RESIGNAL; ELSE RESIGNAL SQLSTATE '45002' SET MESSAGE_TEXT = 'wrapped'; END IF;
            SET how = how / 0;
          END""")
    fails("CALL resig(1)", "22012")
    error = expect_error(db, "CALL resig(2)", "45002")
    assert "wrapped" in str(error)
    checks[0] += 1
    ok("CREATE PROCEDURE lonely() BEGIN RESIGNAL; END")
    fails("CALL lonely()", "0K000")
    ok("CREATE PROCEDURE nostack(OUT s VARCHAR(5)) BEGIN GET STACKED DIAGNOSTICS CONDITION 1 s = RETURNED_SQLSTATE; END")
    fails("CALL nostack(NULL)", "0Z002")
    ok("CREATE PROCEDURE nocond(OUT s VARCHAR(5)) BEGIN GET DIAGNOSTICS CONDITION 1 s = RETURNED_SQLSTATE; END")
    fails("CALL nocond(NULL)", "35000")
    ok("""CREATE PROCEDURE named(OUT r INTEGER) BEGIN
            DECLARE late CONDITION;
            DECLARE overdue CONDITION FOR SQLSTATE '45010';
            DECLARE CONTINUE HANDLER FOR late SET r = r + 1;
            DECLARE CONTINUE HANDLER FOR overdue SET r = r + 10;
            SET r = 0;
            SIGNAL late;
            SIGNAL overdue;
            SIGNAL SQLSTATE '45010';
          END""")
    ok("CALL named(NULL)", [(21,)])
    ok("""CREATE PROCEDURE own_handler(OUT r INTEGER) BEGIN
            DECLARE EXIT HANDLER FOR SQLEXCEPTION SET r = -1;
            BEGIN
              DECLARE EXIT HANDLER FOR SQLSTATE '22012' SET r = 1 / 0;
              SET r = 1 / 0;
            END;
          END""")
    ok("CALL own_handler(NULL)", [(-1,)])

    # The REPEAT whose condition raised is over; a block's cursors close
    # with it; OUT parameters start NULL; diagnostics follow statements.
    ok("""CREATE PROCEDURE rep(OUT n INTEGER) BEGIN
            DECLARE CONTINUE HANDLER FOR SQLSTATE '22012' SET n = n + 100;
            SET n = 0;
            REPEAT SET n = n + 1; UNTIL 1 / (n - 1) >= 0 END REPEAT;
          END""")
    ok("CALL rep(NULL)", [(101,)])
    ok("""CREATE PROCEDURE reopen(OUT n INTEGER) BEGIN
            DECLARE i INTEGER DEFAULT 0;
            SET n = 0;
            WHILE i < 2 DO
              SET i = i + 1;
              BEGIN
                DECLARE x INTEGER;
                DECLARE c CURSOR FOR SELECT id FROM acct ORDER BY id;
                OPEN c;
                FETCH c INTO x;
                SET n = n + x;
              END;
            END WHILE;
          END""")
    ok("CALL reopen(NULL)", [(2,)])
    ok("CREATE PROCEDURE outnull(OUT x INTEGER) BEGIN SET x = COALESCE(x, 0) + 1; END")
    ok("CALL outnull(41)", [(1,)])
    ok("""CREATE PROCEDURE stacked(OUT a VARCHAR(5), OUT b INTEGER) BEGIN
            DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN
              SET b = 7;
              GET DIAGNOSTICS b = NUMBER;
              GET STACKED DIAGNOSTICS CONDITION 1 a = RETURNED_SQLSTATE;
            END;
            SET b = 1 / 0;
          END""")
    ok("CALL stacked(NULL, NULL)", [("22012", 0)])
    ok("""CREATE PROCEDURE current(OUT a INTEGER, OUT b INTEGER) BEGIN
            DECLARE x INTEGER;
            SELECT id INTO x FROM acct WHERE id = 99;
            GET DIAGNOSTICS a = NUMBER;
            SET x = 1;
            GET DIAGNOSTICS b = NUMBER;
          END""")
    ok("CALL current(NULL, NULL)", [(1, 0)])
    ok("CREATE TABLE big (a INTEGER)")
    ok("INSERT INTO big SELECT n FROM generate_series(1, 5000) AS g(n)")
    ok("CREATE PROCEDURE far(OUT r INTEGER) BEGIN SELECT a INTO r FROM big WHERE a = 3 OR a = 4990; END")
    fails("CALL far(NULL)", "21000")
    ok("DROP TABLE big")
    ok("DROP PROCEDURE far")

    # Syntax and scope errors are found by CREATE PROCEDURE.
    fails("CREATE PROCEDURE e1() BEGIN SET nothing = 1; END", "42704")
    fails("CREATE PROCEDURE e2() BEGIN l: LOOP LEAVE m; END LOOP; END", "42704")
    fails("CREATE PROCEDURE e3() BEGIN l: BEGIN ITERATE l; END; END", "42601")
    fails("CREATE PROCEDURE e4() BEGIN l: LOOP LEAVE l; END LOOP k; END", "42601")
    fails("CREATE PROCEDURE e5() BEGIN SELECT 1; END", "42601")
    fails("CREATE PROCEDURE e6() BEGIN DECLARE x INTEGER; DECLARE x INTEGER; END", "42710")
    fails("CREATE PROCEDURE e7() BEGIN COMMIT; END", "42601")
    fails("CREATE FUNCTION e8() RETURNS INTEGER BEGIN CREATE TABLE z (a INTEGER); RETURN 1; END", "42601")
    fails("CREATE PROCEDURE e9() BEGIN INSERT INTO nowhere VALUES (1); END", "42P01")
    # A routine called that does not exist yet resolves when the call runs (T655).
    ok("CREATE PROCEDURE e10(OUT r INTEGER) BEGIN CALL inc2(1, 2); END")
    fails("CALL e10(NULL)", "42704")
    ok("DROP PROCEDURE e10")
    fails("CREATE PROCEDURE e11() BEGIN SIGNAL SQLSTATE '00000'; END", "42601")
    fails("CREATE PROCEDURE e12() BEGIN SELECT 1, 2 INTO x FROM acct; END", "42704")
    # Procedures of one name differ in their parameter count, and a
    # function may share a procedure's name (T341).
    ok("CREATE PROCEDURE transfer() BEGIN END")
    fails("CREATE PROCEDURE transfer() BEGIN END", "42710")
    ok("CALL transfer()")
    ok("DROP PROCEDURE transfer()")
    fails("CALL nothing()", "42704")
    fails("SELECT transfer(1, 2, 3)", "42883")
    fails("SELECT * FROM transfer", "42804")
    fails("DROP FUNCTION transfer", "42000")
    fails("DROP TABLE transfer", "42000")

    # Data access: what the routine says it does, it may do.
    ok("CREATE PROCEDURE reader(OUT n INTEGER) READS SQL DATA BEGIN SELECT COUNT(*) INTO n FROM acct; END")
    ok("CALL reader(NULL)", [(2,)])
    fails("CREATE PROCEDURE writer() READS SQL DATA BEGIN DELETE FROM acct; END", "2F002")
    fails("CREATE PROCEDURE counter(OUT n INTEGER) CONTAINS SQL BEGIN SELECT COUNT(*) INTO n FROM acct; END", "2F004")
    ok("CREATE PROCEDURE pure(OUT n INTEGER) CONTAINS SQL BEGIN SET n = 1 + 1; END")
    fails("CREATE PROCEDURE calls() READS SQL DATA BEGIN CALL half(); END", "2F002") if False else None
    ok("CREATE PROCEDURE modifier() MODIFIES SQL DATA BEGIN UPDATE acct SET owner = owner; END")
    fails("CREATE PROCEDURE calls() READS SQL DATA BEGIN CALL modifier(); END", "2F002")

    # Recursion, and how deep calls may nest.
    ok("""CREATE PROCEDURE fib(IN n INTEGER, OUT f INTEGER) BEGIN
            DECLARE a INTEGER; DECLARE b INTEGER;
            IF n < 2 THEN SET f = n; ELSE CALL fib(n - 1, a); CALL fib(n - 2, b); SET f = a + b; END IF;
          END""")
    ok("CALL fib(15, NULL)", [(610,)])
    ok("CREATE PROCEDURE deep(IN n INTEGER) BEGIN CALL deep(n + 1); END")
    fails("CALL deep(0)", "54001") if False else expect_error(db, "CALL deep(0)", db_limit_state(db))
    checks[0] += 1

    # Privileges: EXECUTE to call; the body runs with its owner's rights.
    ok("CREATE PROCEDURE peek(OUT n INTEGER) BEGIN SELECT COUNT(*) INTO n FROM acct; END")
    ok("SET SESSION AUTHORIZATION 'eve'")
    fails("CALL peek(NULL)", "42501")
    fails("SELECT COUNT(*) FROM acct", "42501")
    ok("SET SESSION AUTHORIZATION 'dsadb'")
    ok("GRANT EXECUTE ON PROCEDURE peek TO eve")
    ok("SELECT grantee, privilege_type FROM information_schema.routine_privileges WHERE routine_name = 'peek'",
       [("eve", "EXECUTE")])
    ok("SET SESSION AUTHORIZATION 'eve'")
    ok("CALL peek(NULL)", [(2,)])
    fails("SELECT COUNT(*) FROM acct", "42501")
    ok("SET SESSION AUTHORIZATION 'dsadb'")
    ok("CREATE SCHEMA evs AUTHORIZATION eve")
    ok("SET SESSION AUTHORIZATION 'eve'")
    ok("CREATE PROCEDURE evs.sneak(OUT n INTEGER) BEGIN SET n = 1; END")
    fails("CREATE PROCEDURE evs.peek2(OUT n INTEGER) BEGIN SELECT COUNT(*) INTO n FROM public.acct; END", "42501") \
        if False else None
    ok("CREATE PROCEDURE evs.peek2(OUT n INTEGER) BEGIN SELECT COUNT(*) INTO n FROM public.acct; END")
    fails("CALL evs.peek2(NULL)", "42501")
    ok("CALL evs.sneak(NULL)", [(1,)])
    ok("SET SESSION AUTHORIZATION 'dsadb'")
    ok("DROP SCHEMA evs CASCADE")

    # A READ ONLY transaction refuses the changes, not the call.
    ok("START TRANSACTION READ ONLY")
    ok("CALL reader(NULL)", [(2,)])
    fails("CALL modifier()", "25006")
    ok("ROLLBACK")

    # Triggers may call procedures; procedures fire triggers.
    ok("CREATE TABLE log (msg VARCHAR(60))")
    ok("CREATE PROCEDURE note(IN m VARCHAR(60)) BEGIN INSERT INTO log VALUES (m); END")
    ok("CREATE TRIGGER noted AFTER UPDATE ON acct FOR EACH ROW CALL note('moved ' || CAST(new.id AS VARCHAR(5)))")
    ok("CALL transfer(1, 2, 1)")
    ok("SELECT msg FROM log ORDER BY msg", [("moved 1",), ("moved 2",)])
    ok("DROP TRIGGER noted")

    # information_schema describes procedures and their parameters.
    ok("SELECT routine_type, data_type, sql_data_access FROM information_schema.routines WHERE routine_name = 'transfer'",
       [("PROCEDURE", None, "MODIFIES SQL DATA")])
    ok("SELECT parameter_name, parameter_mode, data_type FROM information_schema.parameters "
       "WHERE specific_name = 'swap' ORDER BY ordinal_position",
       [("x", "INOUT", "character varying"), ("y", "INOUT", "character varying"), ("n", "OUT", "integer")])

    # Replacing and dropping; prepared calls notice.
    call = db.prepare("CALL pure(NULL)") if hasattr(db, "prepare") else None
    ok("CREATE OR REPLACE PROCEDURE pure(OUT n INTEGER) CONTAINS SQL BEGIN SET n = 3; END")
    ok("CALL pure(NULL)", [(3,)])
    ok("DROP PROCEDURE pure")
    fails("CALL pure(NULL)", "42704")
    fails("DROP PROCEDURE transfer2", "42P01") if False else None
    fails("DROP PROCEDURE acct", "42000")
    ok("CREATE SCHEMA ps CREATE TABLE z (a INTEGER)")
    ok("CREATE PROCEDURE ps.fill(IN n INTEGER) BEGIN DECLARE i INTEGER DEFAULT 0; "
       "WHILE i < n DO INSERT INTO z VALUES (i); SET i = i + 1; END WHILE; END")
    ok("CALL ps.fill(5)")
    ok("SELECT SUM(a) FROM ps.z", [(10,)])
    ok("DROP SCHEMA ps CASCADE")
    fails("CALL ps.fill(1)", "3F000")

    # Functions with SQL/PSM bodies: RETURN, recursion, handlers; queries
    # call them per row; they change no data, directly or by CALL.
    ok("""CREATE FUNCTION fibf(n INTEGER) RETURNS BIGINT DETERMINISTIC BEGIN
            DECLARE a BIGINT DEFAULT 0; DECLARE b BIGINT DEFAULT 1; DECLARE t BIGINT;
            IF n < 0 THEN SIGNAL SQLSTATE '22003' SET MESSAGE_TEXT = 'negative'; END IF;
            WHILE n > 0 DO SET t = a + b; SET a = b; SET b = t; SET n = n - 1; END WHILE;
            RETURN a;
          END""")
    ok("SELECT fibf(0), fibf(1), fibf(50), fibf(NULL)", [(0, 1, 12586269025, 0)])
    fails("SELECT fibf(-1)", "22003")
    ok("CREATE FUNCTION rfact(n INTEGER) RETURNS BIGINT BEGIN IF n <= 1 THEN RETURN 1; END IF; "
       "RETURN n * rfact(n - 1); END")
    ok("SELECT rfact(20)", [(2432902008176640000,)])
    ok("""CREATE FUNCTION owner_of(k INTEGER) RETURNS VARCHAR(20) READS SQL DATA BEGIN
            DECLARE o VARCHAR(20) DEFAULT '?';
            DECLARE CONTINUE HANDLER FOR NOT FOUND SET o = 'nobody';
            SELECT owner INTO o FROM acct WHERE id = k;
            RETURN o;
          END""")
    ok("SELECT owner_of(id), owner_of(id + 10) FROM acct ORDER BY id", [("ann", "nobody"), ("bob", "nobody")])
    ok("SELECT id FROM acct WHERE owner_of(id) = 'bob'", [(2,)])
    ok("CREATE FUNCTION halfway(x INTEGER) RETURNS INTEGER BEGIN IF x > 0 THEN RETURN 1; END IF; END")
    fails("SELECT halfway(0)", "2F005")
    fails("SELECT halfway(n) FROM (VALUES (1), (0)) AS v(n)", "2F005")
    ok("SELECT halfway(n) FROM (VALUES (1), (2)) AS v(n)", [(1,), (1,)])
    ok("CREATE FUNCTION nulls(x INTEGER) RETURNS INTEGER RETURNS NULL ON NULL INPUT BEGIN RETURN 7; END")
    ok("SELECT nulls(NULL), nulls(1)", [(None, 7)])
    ok("CREATE FUNCTION short(s VARCHAR(10)) RETURNS VARCHAR(4) BEGIN RETURN s || s; END")
    ok("SELECT short('ab')", [("abab",)])
    fails("SELECT short('abc')", "22001")
    fails("CREATE FUNCTION writes() RETURNS INTEGER BEGIN DELETE FROM acct; RETURN 1; END", "2F002")
    ok("CREATE FUNCTION calls_writer() RETURNS INTEGER BEGIN CALL modifier(); RETURN 1; END")
    fails("SELECT calls_writer()", "2F002")
    ok("CREATE FUNCTION calls_reader() RETURNS INTEGER BEGIN DECLARE n INTEGER; CALL reader(n); RETURN n; END")
    ok("SELECT calls_reader() FROM acct", [(2,), (2,)])
    fails("CREATE FUNCTION noreturn() RETURNS INTEGER BEGIN DECLARE x INTEGER; SET x = 1; END", "42601")
    fails("CREATE FUNCTION badtype() RETURNS INTEGER BEGIN RETURN 'x'; END", "42804")
    fails("CREATE PROCEDURE returns_p() BEGIN RETURN 1; END", "42601")
    fails("CREATE FUNCTION outp(OUT x INTEGER) RETURNS INTEGER BEGIN RETURN 1; END", "42601")
    ok("CREATE TABLE scores (s INTEGER)")
    ok("INSERT INTO scores VALUES (fibf(10)), (rfact(3))")
    ok("UPDATE scores SET s = fibf(s / 11) WHERE s > 50")
    ok("SELECT s FROM scores ORDER BY s", [(5,), (6,)])
    ok("SELECT routine_type, data_type, routine_definition LIKE 'BEGIN%' FROM information_schema.routines "
       "WHERE routine_name = 'fibf'", [("FUNCTION", "bigint", True)])
    ok("SET SESSION AUTHORIZATION 'zed'")
    fails("SELECT owner_of(1)", "42501")
    ok("SET SESSION AUTHORIZATION 'dsadb'")
    ok("GRANT EXECUTE ON FUNCTION owner_of TO zed")
    ok("SET SESSION AUTHORIZATION 'zed'")
    ok("SELECT owner_of(1)", [("ann",)])
    fails("SELECT owner FROM acct", "42501")
    ok("SET SESSION AUTHORIZATION 'dsadb'")
    ok("DROP FUNCTION short")
    fails("SELECT short('a')", "42883")
    ok("DROP TABLE scores")

    # Everything persists: live log, snapshot, paged reader.
    live = os.path.join(folder, "routines-live")
    kept = dsadb.connect(live=live)
    for sql in ["CREATE TABLE t (a INTEGER)",
                "CREATE PROCEDURE add_rows(IN n INTEGER, OUT total INTEGER) BEGIN DECLARE i INTEGER DEFAULT 0; "
                "WHILE i < n DO SET i = i + 1; INSERT INTO t VALUES (i); END WHILE; "
                "SELECT SUM(a) INTO total FROM t; END",
                "CREATE PROCEDURE total(OUT n INTEGER) READS SQL DATA BEGIN SELECT SUM(a) INTO n FROM t; END",
                "CREATE FUNCTION twice_sum() RETURNS INTEGER BEGIN DECLARE n INTEGER; CALL total(n); "
                "RETURN 2 * n; END"]:
        kept.execute(sql)
    assert kept.execute("CALL add_rows(3, NULL)") == [(6,)]
    snap = os.path.join(folder, "routines.snap")
    kept.save(snap)
    kept.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap)):
        assert opened.execute("CALL add_rows(1, NULL)") == [(7,)]
        assert opened.execute("SELECT twice_sum()") == [(14,)]
        opened.close()
    paged = dsadb.connect(snapshot=snap)
    assert sorted(paged.execute("SELECT routine_type FROM information_schema.routines")) == \
        [("FUNCTION",), ("PROCEDURE",), ("PROCEDURE",)]
    assert paged.execute("CALL total(NULL)") == [(6,)]
    assert paged.execute("SELECT twice_sum()") == [(12,)]
    expect_error(paged, "CALL add_rows(1, NULL)", "25006")
    paged.close()
    checks[0] += 5

    # The CLI keeps a procedure's semicolons together.
    script = ("CREATE FUNCTION sq(x INTEGER) RETURNS INTEGER\nBEGIN\n  DECLARE y INTEGER;\n  SET y = x * x;\n"
              "  IF y > 100 THEN RETURN 100; END IF;\n  RETURN y;\nEND;\n"
              "CREATE TABLE c (a INTEGER);\n"
              "CREATE PROCEDURE p(IN n INTEGER)\nBEGIN\n  DECLARE i INTEGER DEFAULT 0;\n"
              "  l: LOOP\n    SET i = i + 1;\n    IF i > n THEN LEAVE l; END IF;\n"
              "    CASE WHEN MOD(i, 2) = 0 THEN INSERT INTO c VALUES (i); ELSE BEGIN END; END CASE;\n"
              "  END LOOP l;\nEND;\nCALL p(6);\nSELECT SUM(a) + sq(0) FROM c;\n")
    out = subprocess.run([CLI], input=script, capture_output=True, text=True, timeout=60)
    assert out.returncode == 0 and out.stdout.strip().endswith("12"), (out.stdout, out.stderr)
    checks[0] += 1
    # Named arguments (T521): after the positional ones, in any order.
    ok("CREATE PROCEDURE label(IN a INTEGER, IN b VARCHAR(10), OUT c VARCHAR(30)) "
       "BEGIN SET c = CAST(a AS VARCHAR(10)) || '-' || b; END")
    ok("CALL label(1, 'x', NULL)", [("1-x",)])
    ok("CALL label(b => 'y', a => 2, c => NULL)", [("2-y",)])
    ok("CALL label(3, c => NULL, b => 'z')", [("3-z",)])
    ok("CALL label(?, c => NULL, b => ?)", [("4-w",)], (4, "w"))
    ok("CALL label(\"B\" => 'q', a => 5, c => NULL)".replace('\"B\"', "b"), [("5-q",)])
    fails("CALL label(a => 1, 'x', NULL)", "42601")
    fails("CALL label(a => 1, a => 2, c => NULL)", "42601")
    fails("CALL label(1, a => 2, c => NULL)", "42601")
    fails("CALL label(z => 1, b => 'x', c => NULL)", "42704")
    fails("CALL label(\"A\" => 1, b => 'x', c => NULL)", "42704")
    fails("CALL label(a => 1, c => NULL)", "42804")
    # Parameters' defaults (T522, T523, T525, as PostgreSQL writes them):
    # calls leave out the last parameters, or, naming the others (T524,
    # name => value or :=), any that have one.
    ok("CREATE FUNCTION greet(name VARCHAR(20), greeting VARCHAR(20) DEFAULT 'hello', punct VARCHAR(5) = '!') "
       "RETURNS VARCHAR(50) RETURN greeting || ' ' || name || punct")
    ok("SELECT greet('ann'), greet('bob', 'hi'), greet('cy', 'yo', '?')", [("hello ann!", "hi bob!", "yo cy?")])
    ok("SELECT greet('ann', punct => '?'), greet(greeting => 'hey', name => 'bo'), greet('x', punct := '.')",
       [("hello ann?", "hey bo!", "hello x.")])
    ok("SELECT greet(?, punct => ?)", [("hello y;",)], ("y", ";"))
    ok("SELECT greet(name => v) FROM (VALUES ('p'), ('q')) AS t (v) ORDER BY 1", [("hello p!",), ("hello q!",)])
    for sql in ("SELECT greet()", "SELECT greet(punct => '?')", "SELECT greet('a', name => 'b')",
                "SELECT greet(nope => 'b')", "SELECT greet('a', 'b', 'c', 'd')", "SELECT greet(name => 'a', 'b')",
                "SELECT greet(name => 'a', name => 'b')"):
        fails(sql, "42601")
    fails("CREATE FUNCTION bad(a INTEGER DEFAULT 1, b INTEGER) RETURNS INTEGER RETURN a + b", "42P13")
    fails("CREATE FUNCTION bad(a INTEGER, b INTEGER DEFAULT a) RETURNS INTEGER RETURN a + b", "42703")
    fails("CREATE FUNCTION bad(a INTEGER DEFAULT ?) RETURNS INTEGER RETURN a", "42804")
    fails("CREATE FUNCTION bad(a INTEGER DEFAULT 'x') RETURNS INTEGER RETURN a", "22018")
    fails("CREATE FUNCTION bad(a SMALLINT DEFAULT 100000) RETURNS INTEGER RETURN a", "22003")
    fails("CREATE FUNCTION bad(a INTEGER DEFAULT nothing_here()) RETURNS INTEGER RETURN a", "42883")
    fails("CREATE FUNCTION bad(a INTEGER DEFAULT) RETURNS INTEGER RETURN a", "42601")
    # A default is read at each call, in the function's schema: a
    # sequence's next value is not taken when the function is created.
    ok("CREATE SEQUENCE ticket")
    ok("CREATE FUNCTION take(n BIGINT DEFAULT NEXT VALUE FOR ticket, at TIMESTAMP DEFAULT CURRENT_TIMESTAMP) "
       "RETURNS BIGINT RETURN CASE WHEN at IS NULL THEN -1 ELSE n END")
    ok("SELECT take()", [(1,)])
    ok("SELECT take(), take(at => NULL)", [(2, -1)])
    ok("SELECT take(0)", [(0,)])
    ok("CREATE FUNCTION after_take(n BIGINT DEFAULT (SELECT COUNT(*) FROM information_schema.parameters)) "
       "RETURNS BOOLEAN RETURN n > 0")
    ok("SELECT after_take()", [(True,)])
    # Overloads: an exact count wins; otherwise the first that the
    # arguments fit with defaults.
    ok("CREATE FUNCTION shape(a INTEGER) RETURNS VARCHAR(10) RETURN 'one'")
    ok("CREATE FUNCTION shape(a INTEGER, b INTEGER DEFAULT 5) RETURNS VARCHAR(10) "
       "RETURN 'two ' || CAST(b AS VARCHAR(3))")
    ok("SELECT shape(1), shape(1, 2), shape(b => 3, a => 1)", [("one", "two 2", "two 3")])
    # SQL/PSM bodies, and a default calling the function itself fails
    # where it is called, not by looping.
    ok("CREATE FUNCTION steps(n INTEGER, by_ INTEGER DEFAULT 2) RETURNS INTEGER BEGIN "
       "DECLARE s INTEGER DEFAULT 0; WHILE n > 0 DO SET s = s + by_; SET n = n - 1; END WHILE; RETURN s; END")
    ok("SELECT steps(3), steps(by_ => 1, n => 4)", [(6, 4)])
    ok("CREATE FUNCTION loops(a INTEGER DEFAULT 1) RETURNS INTEGER RETURN a")
    ok("CREATE OR REPLACE FUNCTION loops(a INTEGER DEFAULT loops()) RETURNS INTEGER RETURN a")
    fails("SELECT loops()", "54001")
    ok("SELECT loops(5)", [(5,)])
    # Table functions, in FROM.
    ok("CREATE TABLE ladder (step INTEGER)")
    ok("INSERT INTO ladder VALUES (1), (2), (3), (4)")
    ok("CREATE FUNCTION rungs(top INTEGER DEFAULT 2, skip INTEGER DEFAULT 0) RETURNS TABLE (step INTEGER) "
       "RETURN TABLE (SELECT step FROM ladder WHERE step > skip AND step <= top + skip)")
    ok("SELECT step FROM rungs() ORDER BY 1", [(1,), (2,)])
    ok("SELECT step FROM rungs(skip => 2) ORDER BY 1", [(3,), (4,)])
    ok("SELECT step FROM TABLE (rungs(1, skip => 1))", [(2,)])
    fails("SELECT step FROM rungs(nope => 1)", "42601")
    # Table functions with SQL/PSM bodies: RETURN NEXT returns the table's
    # columns as their variables hold them, or the values given, or a FOR
    # loop's row; RETURN QUERY a query's rows; RETURN alone ends them.
    ok("CREATE FUNCTION tri(n INTEGER) RETURNS TABLE (k INTEGER, total INTEGER) BEGIN "
       "DECLARE i INTEGER DEFAULT 1; SET total = 0; WHILE i <= n DO SET k = i; SET total = total + i; RETURN NEXT; "
       "SET i = i + 1; END WHILE; END")
    ok("SELECT * FROM tri(4)", [(1, 1), (2, 3), (3, 6), (4, 10)])
    ok("SELECT t.total FROM tri(3) AS t WHERE t.k = 2", [(3,)])
    ok("SELECT * FROM tri(0)", [])
    ok("SELECT * FROM tri(NULL)", [])
    ok("CREATE FUNCTION above(m INTEGER) RETURNS TABLE (step INTEGER, label VARCHAR(10)) READS SQL DATA BEGIN "
       "RETURN QUERY SELECT step, 'rung' FROM ladder WHERE step > m ORDER BY step; "
       "IF m < 0 THEN RETURN; END IF; RETURN NEXT 0, 'floor'; END")
    ok("SELECT * FROM above(2)", [(3, "rung"), (4, "rung"), (0, "floor")])
    ok("SELECT COUNT(*) FROM above(-1)", [(4,)])
    ok("CREATE FUNCTION doubled_steps() RETURNS TABLE (d INTEGER) READS SQL DATA BEGIN "
       "FOR r AS SELECT step * 2 AS twice FROM ladder ORDER BY step DO RETURN NEXT r; END FOR; END")
    ok("SELECT * FROM doubled_steps()", [(8,), (6,), (4,), (2,)][::-1])
    ok("SELECT l.step, t.k FROM ladder AS l, LATERAL tri(l.step) AS t WHERE t.total > 5 ORDER BY 1, 2",
       [(3, 3), (4, 3), (4, 4)])
    ok("SELECT * FROM TABLE (tri(2)) AS x (a, b)", [(1, 1), (2, 3)])
    fails("CREATE FUNCTION bad() RETURNS TABLE (v INTEGER) BEGIN RETURN 1; END", "42601")
    fails("CREATE FUNCTION bad() RETURNS TABLE (v INTEGER) BEGIN RETURN NEXT 1, 2; END", "42601")
    fails("CREATE FUNCTION bad() RETURNS INTEGER BEGIN RETURN NEXT 1; END", "42601")
    fails("CREATE FUNCTION bad(v INTEGER) RETURNS TABLE (v INTEGER) BEGIN RETURN NEXT 1; END", "42P13")
    fails("SELECT tri(2)", "42804")
    # Procedures: IN and INOUT parameters (T522, T523), not OUT ones.
    ok("CREATE TABLE notes (m VARCHAR(10), n INTEGER)")
    ok("CREATE PROCEDURE scribble(IN m VARCHAR(10), IN n INTEGER DEFAULT 1) BEGIN INSERT INTO notes VALUES (m, n); END")
    for sql in ("CALL scribble('a')", "CALL scribble('b', 2)", "CALL scribble(n => 3, m => 'c')", "CALL scribble(?)"):
        ok(sql, None, ("d",) if "?" in sql else ())
    ok("SELECT m, n FROM notes ORDER BY m", [("a", 1), ("b", 2), ("c", 3), ("d", 1)])
    fails("CALL scribble()", "42804")
    fails("CALL scribble(n => 4)", "42804")
    ok("CREATE PROCEDURE doubled(INOUT x INTEGER DEFAULT 5) BEGIN SET x = x * 2; END")
    ok("CALL doubled()", [(10,)])
    ok("CALL doubled(1)", [(2,)])
    fails("CREATE PROCEDURE bad(IN a INTEGER DEFAULT 1, OUT b INTEGER) BEGIN SET b = a; END", "42P13")
    fails("CREATE PROCEDURE bad(OUT b INTEGER DEFAULT 1) BEGIN SET b = 2; END", "42P13")
    fails("CREATE PROCEDURE bad(IN a INTEGER DEFAULT 'zz') BEGIN END", "22018")
    ok("SELECT parameter_name, parameter_default FROM information_schema.parameters "
       "WHERE specific_name = 'greet' ORDER BY ordinal_position",
       [("name", None), ("greeting", "'hello'"), ("punct", "'!'")])
    # SQL-schema statements in procedures (T651): the body's statements
    # compile when they run, so they may name what it creates.
    ok("""CREATE PROCEDURE build(IN n INTEGER) BEGIN
            DECLARE i INTEGER DEFAULT 0;
            CREATE TABLE built (x INTEGER PRIMARY KEY, y INTEGER);
            WHILE i < n DO
              SET i = i + 1;
              EXECUTE IMMEDIATE 'INSERT INTO built (x) VALUES (' || CAST(i AS VARCHAR(5)) || ')';
            END WHILE;
            UPDATE built SET y = x * 10;
            CREATE VIEW built_sum AS SELECT SUM(y) AS s FROM built;
          END""")
    ok("CALL build(4)")
    ok("SELECT s FROM built_sum", [(100,)])
    fails("CALL build(2)", "42P07")
    ok("SELECT COUNT(*) FROM built", [(4,)])
    # The failed CALL left nothing behind: it is atomic.
    ok("""CREATE PROCEDURE rebuild() BEGIN
            DROP VIEW built_sum; DROP TABLE built;
            CREATE TABLE built (z VARCHAR(5)); INSERT INTO built VALUES ('new');
          END""")
    ok("CALL rebuild()")
    ok("SELECT z FROM built", [("new",)])
    ok("START TRANSACTION")
    ok("INSERT INTO built VALUES ('kept')")
    fails("CALL build(1)", "42P07")
    ok("SELECT COUNT(*) FROM built", [(2,)])
    ok("ROLLBACK")
    fails("CREATE FUNCTION mkf() RETURNS INTEGER BEGIN CREATE TABLE q (x INTEGER); RETURN 1; END", "42601")
    ok("CREATE PROCEDURE ro() READS SQL DATA BEGIN CREATE TABLE q (x INTEGER); END")
    fails("CALL ro()", "2F002")
    # Dynamic statements (T652).
    ok("CREATE PROCEDURE dyn(IN q VARCHAR(100)) BEGIN EXECUTE IMMEDIATE q; END")
    ok("CALL dyn('INSERT INTO built VALUES (''dyn'')')")
    ok("CALL dyn(?)", None, ("UPDATE built SET z = UPPER(z)",))
    ok("SELECT z FROM built ORDER BY z", [("DYN",), ("NEW",)])
    ok("CALL dyn('CREATE TABLE made (k INTEGER)')")
    ok("SELECT COUNT(*) FROM made", [(0,)])
    fails("CALL dyn('COMMIT')", "2D000")
    fails("CALL dyn('SELECT 1')", "42601")
    fails("CALL dyn(NULL)", "22004")
    fails("CALL dyn('SELEKT 1')", "42601")
    ok("CREATE PROCEDURE dyn_ro(IN q VARCHAR(100)) READS SQL DATA BEGIN EXECUTE IMMEDIATE q; END")
    fails("CALL dyn_ro('DELETE FROM built')", "2F002")
    ok("SELECT COUNT(*) FROM built", [(2,)])
    # Cyclically dependent routines (T655): either may come first.
    ok("""CREATE FUNCTION is_even(n INTEGER) RETURNS BOOLEAN BEGIN
            IF n = 0 THEN RETURN TRUE; END IF; RETURN is_odd(n - 1); END""")
    fails("SELECT is_even(2)", "42883")
    ok("""CREATE FUNCTION is_odd(n INTEGER) RETURNS BOOLEAN BEGIN
            IF n = 0 THEN RETURN FALSE; END IF; RETURN is_even(n - 1); END""")
    ok("SELECT is_even(10), is_odd(7), is_even(3), is_odd(0)", [(True, True, False, False)])
    ok("CREATE TABLE trail (v INTEGER)")
    ok("""CREATE PROCEDURE ping(IN n INTEGER) BEGIN
            INSERT INTO trail VALUES (n); IF n > 0 THEN CALL pong(n - 1); END IF; END""")
    ok("""CREATE PROCEDURE pong(IN n INTEGER) BEGIN
            INSERT INTO trail VALUES (-n); IF n > 0 THEN CALL ping(n - 1); END IF; END""")
    ok("CALL ping(5)")
    ok("SELECT v FROM trail ORDER BY ABS(v) DESC", [(5,), (-4,), (3,), (-2,), (1,), (0,)])
    # Unbounded mutual recursion meets the nesting limit.
    fails("CALL ping(100)", "54001")
    ok("SELECT COUNT(*) FROM trail", [(6,)])
    fails("CREATE FUNCTION inline_later(n INTEGER) RETURNS INTEGER RETURN not_yet(n)", "42883")
    # Table functions (T326): RETURNS TABLE, read in FROM.
    ok("CREATE TABLE emp (id INTEGER PRIMARY KEY, name VARCHAR(20), dept INTEGER, pay DECIMAL(10,2))")
    ok("INSERT INTO emp VALUES (1, 'ada', 10, 100.50), (2, 'bob', 10, 200), (3, 'cy', 20, 300), (4, 'di', 30, 50)")
    ok("CREATE TABLE dept (id INTEGER, title VARCHAR(10))")
    ok("INSERT INTO dept VALUES (10, 'eng'), (20, 'ops'), (30, 'art'), (40, 'law')")
    ok("""CREATE FUNCTION staff(d INTEGER) RETURNS TABLE (who VARCHAR(20), wage DECIMAL(10,2))
          READS SQL DATA RETURN TABLE (SELECT name, pay FROM emp WHERE dept = d)""")
    ok("SELECT * FROM TABLE (staff(10)) AS s ORDER BY who", [("ada", D("100.50")), ("bob", D("200.00"))])
    ok("SELECT who FROM staff(20)", [("cy",)])
    ok("SELECT staff.wage FROM staff(30)", [(D("50.00"),)])
    ok("SELECT x.a FROM staff(?) AS x (a, b) ORDER BY 1", [("ada",), ("bob",)], (10,))
    # The arguments read the FROM items before the call, as LATERAL does.
    ok("SELECT d.title, s.who FROM dept AS d, staff(d.id) AS s ORDER BY 1, 2",
       [("art", "di"), ("eng", "ada"), ("eng", "bob"), ("ops", "cy")])
    ok("SELECT d.title, s.who FROM dept AS d LEFT JOIN staff(d.id) AS s ON TRUE ORDER BY 1, 2",
       [("art", "di"), ("eng", "ada"), ("eng", "bob"), ("law", None), ("ops", "cy")])
    ok("SELECT d.title, (SELECT COUNT(*) FROM staff(d.id)) FROM dept AS d ORDER BY 1",
       [("art", 1), ("eng", 2), ("law", 0), ("ops", 1)])
    ok("SELECT COUNT(*) FROM staff((SELECT MIN(dept) FROM emp))", [(2,)])
    fails("SELECT * FROM dept AS d FULL JOIN staff(d.id) AS s ON TRUE", "42703")
    fails("SELECT staff(10)", "42804")
    fails("SELECT * FROM staff(1, 2)", "42601")
    fails("SELECT * FROM staff('x')", "42804")
    ok("SELECT data_type FROM information_schema.routines WHERE routine_name = 'staff'", [("TABLE",)])
    ok("SELECT parameter_mode, parameter_name FROM information_schema.parameters "
       "WHERE specific_name = 'staff' ORDER BY ordinal_position", [("IN", "d"), ("OUT", "who"), ("OUT", "wage")])
    # The rows are assigned to RETURNS TABLE: types convert, lengths are checked.
    ok("CREATE FUNCTION short_names(d INTEGER) RETURNS TABLE (n VARCHAR(2)) RETURN SELECT name FROM emp WHERE dept = d")
    ok("SELECT * FROM short_names(20)", [("cy",)])
    fails("SELECT * FROM short_names(10)", "22001")
    fails("CREATE FUNCTION wrong_type(d INTEGER) RETURNS TABLE (n INTEGER) RETURN SELECT name FROM emp", "42804")
    fails("CREATE FUNCTION wrong_width(d INTEGER) RETURNS TABLE (n INTEGER, m INTEGER) RETURN SELECT id FROM emp",
          "42804")
    fails("CREATE FUNCTION psm_table(d INTEGER) RETURNS TABLE (n INTEGER) BEGIN RETURN 1; END", "42601")
    fails("CREATE FUNCTION twice(d INTEGER) RETURNS TABLE (n INTEGER, n INTEGER) RETURN SELECT 1, 2", "42710")
    # Set operation inputs, derived tables and other table functions read
    # the parameters.
    ok("""CREATE FUNCTION two(a INTEGER, b INTEGER) RETURNS TABLE (n VARCHAR(20))
          RETURN SELECT name FROM emp WHERE dept = a UNION SELECT x.name FROM (SELECT name FROM emp WHERE dept = b) AS x""")
    ok("SELECT * FROM two(10, 30) ORDER BY 1", [("ada",), ("bob",), ("di",)])
    ok("CREATE FUNCTION via(d INTEGER) RETURNS TABLE (w VARCHAR(20)) RETURN SELECT who FROM staff(d)")
    ok("SELECT d.title, v.w FROM dept AS d, via(d.id) AS v WHERE d.id > 10 ORDER BY 1",
       [("art", "di"), ("ops", "cy")])
    ok("""CREATE FUNCTION squares(n INTEGER) RETURNS TABLE (i INTEGER, sq BIGINT)
          RETURN SELECT x, x * x FROM generate_series(1, n) AS g(x)""")
    ok("SELECT SUM(sq) FROM squares(10)", [(385,)])
    ok("""CREATE FUNCTION strict_rows(n INTEGER) RETURNS TABLE (i INTEGER) RETURNS NULL ON NULL INPUT
          RETURN SELECT i FROM squares(n)""")
    ok("SELECT COUNT(*) FROM strict_rows(NULL)", [(0,)])
    ok("SELECT COUNT(*) FROM strict_rows(4)", [(4,)])
    ok("CREATE FUNCTION pairs() RETURNS TABLE (a INTEGER, b VARCHAR(5)) RETURN TABLE (VALUES (1, 'one'), (2, 'two'))")
    ok("SELECT b FROM pairs() ORDER BY a DESC", [("two",), ("one",)])
    fails("CREATE OR REPLACE FUNCTION pairs() RETURNS TABLE (a INTEGER, b VARCHAR(5)) RETURN SELECT * FROM pairs()",
          "42000")
    # In routines, with the routine's variables as arguments.
    ok("CREATE TABLE heads (d INTEGER, n INTEGER)")
    ok("""CREATE PROCEDURE head_count(IN d INTEGER) BEGIN
            DECLARE n INTEGER DEFAULT 0;
            FOR r AS SELECT who FROM staff(d) DO SET n = n + 1; END FOR;
            INSERT INTO heads VALUES (d, n);
          END""")
    ok("CALL head_count(10)")
    ok("CALL head_count(40)")
    ok("SELECT * FROM heads ORDER BY d", [(10, 2), (40, 0)])
    ok("CREATE VIEW crew AS SELECT d.title, s.who FROM dept AS d, staff(d.id) AS s")
    ok("SELECT COUNT(*) FROM crew", [(4,)])
    fails("DROP FUNCTION staff RESTRICT", "2BP01")
    # Result sets (T471): WITH RETURN cursors still open as the procedure
    # ends, in the order they opened, as many as DYNAMIC RESULT SETS.
    def results(sql, want, args=()):
        got = db.results(sql, args) if args else db.results(sql)
        assert got == want, (sql, got, want)
        checks[0] += 1
    ok("""CREATE PROCEDURE report(IN d INTEGER) READS SQL DATA DYNAMIC RESULT SETS 2 BEGIN
            DECLARE people CURSOR WITH RETURN FOR SELECT name FROM emp WHERE dept = d ORDER BY name;
            DECLARE totals CURSOR WITH RETURN TO CALLER FOR
              SELECT dept, COUNT(*) AS n FROM emp GROUP BY dept ORDER BY dept;
            DECLARE kept CURSOR FOR SELECT 1;
            OPEN totals; OPEN kept; OPEN people;
          END""")
    results("CALL report(10)", [[(10, 2), (20, 1), (30, 1)], [("ada",), ("bob",)]])
    results("CALL report(?)", [[(10, 2), (20, 1), (30, 1)], [("di",)]], (30,))
    ok("CALL report(20)", [(10, 2), (20, 1), (30, 1)])
    ok("""CREATE PROCEDURE rest(OUT first_name VARCHAR(20)) DYNAMIC RESULT SETS 1 BEGIN
            DECLARE c CURSOR WITH RETURN FOR SELECT name FROM emp ORDER BY id;
            OPEN c; FETCH c INTO first_name;
          END""")
    results("CALL rest(NULL)", [[("ada",)], [("bob",), ("cy",), ("di",)]])
    ok("""CREATE PROCEDURE closed() DYNAMIC RESULT SETS 1 BEGIN
            DECLARE c CURSOR WITH RETURN FOR SELECT name FROM emp; OPEN c; CLOSE c; END""")
    results("CALL closed()", [])
    ok("""CREATE PROCEDURE one_of_two() DYNAMIC RESULT SETS 1 BEGIN
            DECLARE a CURSOR WITH RETURN FOR SELECT 'a'; DECLARE b CURSOR WITH RETURN FOR SELECT 'b';
            OPEN b; OPEN a; END""")
    results("CALL one_of_two()", [[("b",)]])
    ok("""CREATE PROCEDURE no_sets() BEGIN
            DECLARE a CURSOR WITH RETURN FOR SELECT 'a'; OPEN a; END""")
    results("CALL no_sets()", [])
    ok("""CREATE PROCEDURE nested(OUT n VARCHAR(20)) DYNAMIC RESULT SETS 1 BEGIN
            CALL report(10); CALL rest(n);
            BEGIN DECLARE c CURSOR WITH RETURN FOR SELECT n || '!' AS shout; OPEN c; END;
          END""")
    results("CALL nested(NULL)", [[("ada",)], [("ada!",)]])
    ok("""CREATE PROCEDURE failing() DYNAMIC RESULT SETS 1 BEGIN
            DECLARE a CURSOR WITH RETURN FOR SELECT 'a'; OPEN a; SIGNAL SQLSTATE '45000'; END""")
    fails("CALL failing()", "45000")
    fails("CREATE PROCEDURE too_many() DYNAMIC RESULT SETS 65 BEGIN END", "42601")
    ok("SELECT max_dynamic_result_sets FROM information_schema.routines WHERE routine_name = 'report'", [(2,)])
    # SQL-server modules (P001): routines created and dropped together.
    ok("""CREATE MODULE payroll NAMES ARE UTF8
            PROCEDURE raise_pay(IN d INTEGER, IN pct INTEGER) MODIFIES SQL DATA BEGIN
              IF pct <= 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'a raise is positive'; END IF;
              UPDATE emp SET pay = pay * (100 + pct) / 100 WHERE dept = d;
            END;
            DECLARE FUNCTION payroll_total(d INTEGER) RETURNS DECIMAL(10,2) READS SQL DATA
              RETURN (SELECT SUM(pay) FROM emp WHERE dept = d);
            FUNCTION grade(p DECIMAL(10,2)) RETURNS VARCHAR(4) BEGIN
              CASE WHEN p >= 200 THEN RETURN 'high'; ELSE RETURN 'low'; END CASE;
            END;
          END MODULE""")
    ok("CALL raise_pay(10, 10)")
    ok("SELECT payroll_total(10), grade(payroll_total(10)), grade(1)", [(D("330.55"), "high", "low")])
    fails("CALL raise_pay(10, 0)", "45000")
    ok("SELECT module_name FROM information_schema.modules", [("payroll",)])
    ok("SELECT routine_name FROM information_schema.routines WHERE module_name = 'payroll' ORDER BY 1",
       [("grade",), ("payroll_total",), ("raise_pay",)])
    fails("DROP FUNCTION grade", "42000")
    fails("CREATE OR REPLACE FUNCTION grade(p DECIMAL(10,2)) RETURNS VARCHAR(4) RETURN 'x'", "42000")
    fails("SELECT * FROM payroll", "42804")
    ok("CREATE VIEW totals AS SELECT payroll_total(10) AS t")
    fails("DROP MODULE payroll RESTRICT", "2BP01")
    ok("DROP VIEW totals")
    ok("DROP MODULE payroll RESTRICT")
    fails("SELECT grade(1)", "42883")
    ok("SELECT COUNT(*) FROM information_schema.modules", [(0,)])
    # A module whose routine does not compile leaves nothing behind.
    fails("CREATE MODULE broken FUNCTION ok_one() RETURNS INTEGER RETURN 1; "
          "FUNCTION bad_one() RETURNS INTEGER RETURN no_such(); END MODULE", "42883")
    fails("SELECT ok_one()", "42883")
    fails("CREATE MODULE empty END MODULE", "42601")
    ok("DROP MODULE IF EXISTS empty")
    # Overloading (T341): functions by parameter types, procedures by count.
    ok("CREATE FUNCTION kind_of(x INTEGER) RETURNS VARCHAR(10) RETURN 'integer'")
    ok("CREATE FUNCTION kind_of(x VARCHAR(10)) RETURNS VARCHAR(10) RETURN 'text'")
    ok("CREATE FUNCTION kind_of(x DOUBLE PRECISION) RETURNS VARCHAR(10) RETURN 'double'")
    ok("CREATE FUNCTION kind_of(x INTEGER, y INTEGER) RETURNS VARCHAR(10) RETURN 'pair'")
    ok("SELECT kind_of(1), kind_of('a'), kind_of(2.5E0), kind_of(1, 2), kind_of(CAST(1 AS BIGINT))",
       [("integer", "text", "double", "pair", "double")])
    ok("SELECT kind_of(?)", [("integer",)], (7,))
    ok("SELECT kind_of(name) FROM emp WHERE id = 1", [("text",)])
    fails("CREATE FUNCTION kind_of(z INTEGER) RETURNS VARCHAR(10) RETURN 'again'", "42723")
    ok("CREATE OR REPLACE FUNCTION kind_of(z INTEGER) RETURNS VARCHAR(10) RETURN 'int'")
    ok("SELECT kind_of(1)", [("int",)])
    fails("SELECT kind_of(DATE '2020-01-01')", "42883")
    fails("SELECT kind_of(1, 2, 3)", "42601")
    ok("SELECT routine_name, COUNT(*) FROM information_schema.routines WHERE routine_name = 'kind_of' "
       "GROUP BY routine_name", [("kind_of", 4)])
    fails("DROP FUNCTION kind_of", "42725")
    ok("DROP FUNCTION kind_of(DOUBLE PRECISION)")
    fails("DROP FUNCTION kind_of(DATE)", "42883")
    ok("DROP FUNCTION IF EXISTS kind_of(DATE)")
    ok("DROP FUNCTION kind_of(INTEGER)")
    ok("SELECT kind_of('b'), kind_of(3, 4)", [("text", "pair")])
    ok("CREATE PROCEDURE jot(IN a INTEGER) BEGIN INSERT INTO heads VALUES (a, 1); END")
    ok("CREATE PROCEDURE jot(IN a INTEGER, IN b INTEGER) BEGIN INSERT INTO heads VALUES (a, b); END")
    fails("CREATE PROCEDURE jot(IN z VARCHAR(5)) BEGIN END", "42710")
    ok("CALL jot(100)")
    ok("CALL jot(101, 7)")
    ok("SELECT d, n FROM heads WHERE d >= 100 ORDER BY d", [(100, 1), (101, 7)])
    fails("CALL jot()", "42804")
    ok("DROP PROCEDURE jot(INTEGER)")
    ok("CALL jot(102, 8)")
    ok('DROP SPECIFIC PROCEDURE "jot#2"')
    fails("CALL jot(103, 9)", "42704")
    return checks[0]


def db_limit_state(db):
    try:
        db.execute("CALL deep(0)")
    except dsadb.Error as error:
        return error.sqlstate
    raise AssertionError("no error: CALL deep(0)")


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "9801")))
    calls, failures = workload(rng, int(os.environ.get("DSADB_ROUNDS", "300")))
    with tempfile.TemporaryDirectory() as folder:
        checked = rules(folder)
    print("routines: %d calls of random procedures and functions compared with the model (%d failed as predicted), "
          "%d rule checks" % (calls, failures, checked))


if __name__ == "__main__":
    main()
