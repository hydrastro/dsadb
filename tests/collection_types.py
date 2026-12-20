"""Collection types (SQL:2023 4.10, 6.24-6.27, 6.36-6.42, 7.6, 8.16-8.19,
10.9, 14.15): arrays and multisets as column, parameter and result types.

Random workloads keep a table with bounded and unbounded arrays and
multisets of integers and strings, change it with constructors, element
assignment (SET a[i] = v), concatenation, TRIM_ARRAY, the multiset
operators, SET, ARRAY(query) and MULTISET(query), delete by MEMBER OF,
SUBMULTISET, IS A SET and three-valued equality, and query it with element
access, UNNEST (WITH ORDINALITY, lateral, LEFT JOIN, correlated in
subqueries), the collection aggregates, and grouping and ordering by
collections. A Python model predicts every result and every SQLSTATE.
Statements bind Python lists as arrays and collections.Counter as
multisets half the time. Transactions roll back with the model, some
rounds spill their sorts, and some are reopened from the live log, a
loaded snapshot and the paged reader. Then the rules: typing, store
assignment and its limits, the three-valued predicates with NULL elements,
UNNEST in every FROM position, derived tables reading enclosing queries,
information_schema, domains, functions, keys, persistence of declared
cardinalities, and the SQLSTATEs.
"""
import collections
import copy
import datetime
import decimal
import glob
import importlib.util
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import zlib


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
CLI = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "..", "build", "dsadb")

A_MAX = 5                      # a INTEGER ARRAY[5]; multisets have no declared maximum
M_LONGEST = 6                  # m INTEGER MULTISET, as generated
INTS = [-2, -1, 0, 1, 2, 3]
B_WORDS = ["", "a", "b", "ab", "abc"]      # b VARCHAR(3) ARRAY
S_WORDS = ["", "a", "b", "ab"]             # s VARCHAR(2) MULTISET
KEYS = 40
TABLE = ("CREATE TABLE c (k INTEGER PRIMARY KEY, a INTEGER ARRAY[5], b VARCHAR(3) ARRAY, "
         "m INTEGER MULTISET, s VARCHAR(2) MULTISET)")
Counter = collections.Counter


def expect_error(db, sql, state, args=(), fragment=""):
    try:
        db.execute(sql, args) if args else db.execute(sql)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, state, str(error))
        assert fragment in str(error), (sql, str(error))
        return error
    raise AssertionError("no error: " + sql)


# ---- the model ------------------------------------------------------------

def nulls_first(x):
    return (x is not None, x)


def ordered(values):
    """A multiset as the database keeps it: sorted, NULLs first."""
    return None if values is None else sorted(values, key=nulls_first)


def lit(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        return "'%s'" % v.replace("'", "''")
    return str(v)


def arr(values):
    return "NULL" if values is None else "ARRAY[%s]" % ", ".join(lit(v) for v in values)


def mul(values):
    return "NULL" if values is None else "MULTISET[%s]" % ", ".join(lit(v) for v in values)


def eq_array(x, y):
    """8.2: equal cardinality and every pair of elements equal."""
    if x is None or y is None:
        return None
    if len(x) != len(y):
        return False
    unknown = False
    for p, q in zip(x, y):
        if p is None or q is None:
            unknown = True
        elif p != q:
            return False
    return None if unknown else True


def eq_multiset(x, y):
    """8.2: true if some pairing pairs only equal elements, false if every
    pairing pairs two unequal ones."""
    if x is None or y is None:
        return None
    if len(x) != len(y):
        return False
    cx = Counter(v for v in x if v is not None)
    cy = Counter(v for v in y if v is not None)
    common = sum((cx & cy).values())
    nx, ny = x.count(None), y.count(None)
    if len(x) - nx - common > ny:
        return False
    return None if nx or ny else True


def not3(v):
    return None if v is None else not v


def member(v, m):
    if m is None:
        return None
    if not m:
        return False
    if v is not None and v in [e for e in m if e is not None]:
        return True
    if v is None or None in m:
        return None
    return False


def submultiset(a, b):
    if a is None or b is None:
        return None
    ca = Counter(e for e in a if e is not None)
    cb = Counter(e for e in b if e is not None)
    if any(cb[e] < n for e, n in ca.items()):
        return False
    return None if None in a else True


def multiset_op(op, every, a, b):
    """The multiset operators: NULL elements are not distinct here."""
    if a is None or b is None:
        return None
    ca, cb = Counter(a), Counter(b)
    if op == "UNION":
        r = ca + cb if every else Counter(set(ca) | set(cb))
    elif op == "INTERSECT":
        r = (ca & cb) if every else Counter(set(ca) & set(cb))
    else:
        r = (ca - cb) if every else Counter(set(ca) - set(cb))
    return ordered(list(r.elements()))


def is_a_set(m):
    return None if m is None else len(set(m)) == len(m)


def collection_key(values):
    """How arrays and multisets order: NULL first, then element by element,
    NULL elements first, a prefix before its extensions."""
    return (values is not None, [nulls_first(v) for v in values] if values is not None else [])


class Run:
    def __init__(self, rng, db):
        self.rng = rng
        self.db = db
        self.rows = {}
        self.statements = self.queries = self.errors = 0

    # -- helpers --
    def values(self, pool, longest, exact=None, nulls=0.15):
        n = self.rng.randrange(longest + 1) if exact is None else exact
        return [None if self.rng.random() < nulls else self.rng.choice(pool) for _ in range(n)]

    def maybe(self, make, nulls=0.12):
        return None if self.rng.random() < nulls else make()

    def change(self, sql, args=(), state=None, apply=None):
        self.statements += 1
        if state:
            expect_error(self.db, sql, state, args)
            self.errors += 1
            return
        self.db.execute(sql, args) if args else self.db.execute(sql)
        if apply:
            apply()

    def compare(self, sql, expected, state=None, unordered=False, args=()):
        self.queries += 1
        if state:
            expect_error(self.db, sql, state, args)
            self.errors += 1
            return
        got = self.db.execute(sql, args) if args else self.db.execute(sql)
        if unordered:
            got = sorted(got, key=repr)
            expected = sorted(expected, key=repr)
        assert got == expected, (sql, got, expected)

    def keys(self):
        return sorted(self.rows)

    # -- changes --
    def insert(self):
        rng = self.rng
        k = rng.randrange(KEYS)
        a = self.maybe(lambda: self.values(INTS, A_MAX))
        b = self.maybe(lambda: self.values(B_WORDS, 4))
        m = self.maybe(lambda: self.values(INTS, M_LONGEST))
        s = self.maybe(lambda: self.values(S_WORDS, 4))
        state = None
        fault = rng.randrange(16)
        # Store assignment checks each value before the key is checked.
        if fault == 0:
            a = self.values(INTS, 0, exact=A_MAX + 1 + rng.randrange(2))
            state = "2202F"
        elif fault == 1:
            b = (b or []) + ["abcd"]
            rng.shuffle(b)
            state = "22001"
        elif fault == 2:
            a = (a or [])[:A_MAX - 1] + [2 ** 40]
            state = "22003"
        elif fault == 3:
            s = (s or []) + ["abc"]
            state = "22001"
        elif k in self.rows:
            state = "23505"
        if rng.random() < 0.5:
            sql = "INSERT INTO c VALUES (?, ?, ?, ?, ?)"
            args = (k, a, b, None if m is None else Counter(m), None if s is None else Counter(s))
        else:
            sql = "INSERT INTO c VALUES (%d, %s, %s, %s, %s)" % (k, arr(a), arr(b), mul(m), mul(s))
            args = ()

        def apply():
            self.rows[k] = {"a": a, "b": b, "m": ordered(m), "s": ordered(s)}
        self.change(sql, args, state, apply)

    def assign(self):
        """SET a[i] = v (14.15): NULL targets and positions fail, a position
        past the end extends the array with NULLs, up to its maximum."""
        rng = self.rng
        k = rng.randrange(KEYS)
        row = self.rows.get(k)
        if rng.random() < 0.6:
            column, limit = "a", A_MAX
            i = rng.choice([None, -1, 0, 1, 2, 3, 4, 5, 6])
            v = rng.choice(INTS + [None])
            long_value = False
        else:
            column, limit = "b", None
            i = rng.choice([None, 0, 1, 2, 3, 4, 6])
            v = rng.choice(B_WORDS + [None, "abcd"])
            long_value = v == "abcd"
        if rng.random() < 0.5:
            sql = "UPDATE c SET %s[?] = ? WHERE k = ?" % column
            args = (i, v, k)
            if column == "a" and i is None and v is None:
                # Two NULL parameters type as nothing; spell them out.
                sql, args = "UPDATE c SET a[NULL] = NULL WHERE k = %d" % k, ()
        else:
            sql = "UPDATE c SET %s[%s] = %s WHERE k = %d" % (column, lit(i), lit(v), k)
            args = ()
        state = None
        if row is not None:
            current = row[column]
            if current is None or i is None:
                state = "2200E"
            elif i < 1 or (limit and i > limit):
                state = "2202E"
            elif long_value:
                state = "22001"

        def apply():
            if row is None:
                return
            current = list(row[column])
            current += [None] * max(0, i - len(current))
            current[i - 1] = v
            row[column] = current
        self.change(sql, args, state, apply)

    def update_many(self):
        rng = self.rng
        mod = rng.randrange(2, 5)
        r = rng.randrange(mod)
        where = " WHERE k %% %d = %d" % (mod, r)
        targets = [k for k in self.rows if k % mod == r]
        form = rng.randrange(8)
        new = {}
        state = None
        if form == 0:
            ext = self.values(INTS, 3)
            sql = "UPDATE c SET a = a || %s" % arr(ext) + where
            column = "a"
            for k in targets:
                a = self.rows[k]["a"]
                new[k] = None if a is None else a + ext
                if new[k] is not None and len(new[k]) > A_MAX:
                    state = "2202F"
        elif form == 1:
            n = rng.randrange(4)
            sql = "UPDATE c SET b = TRIM_ARRAY(b, %d)" % n + where
            column = "b"
            for k in targets:
                b = self.rows[k]["b"]
                if b is not None and n > len(b):
                    state = "2202E"
                new[k] = None if b is None else b[:len(b) - n]
        elif form == 2:
            ext = self.values(INTS, 2)
            sql = "UPDATE c SET m = m MULTISET UNION ALL %s" % mul(ext) + where
            column = "m"
            for k in targets:
                new[k] = multiset_op("UNION", True, self.rows[k]["m"], ext)
        elif form == 3:
            op = rng.choice(["INTERSECT", "EXCEPT"])
            every = rng.random() < 0.5
            ext = self.values(INTS, 4)
            sql = "UPDATE c SET m = m MULTISET %s %s %s" % (op, "ALL" if every else "DISTINCT", mul(ext)) + where
            column = "m"
            for k in targets:
                new[k] = multiset_op(op, every, self.rows[k]["m"], ext)
        elif form == 4:
            sql = "UPDATE c SET s = SET(s)" + where
            column = "s"
            for k in targets:
                s = self.rows[k]["s"]
                new[k] = None if s is None else ordered(list(set(s)))
        elif form == 5:
            sql = ("UPDATE c SET a = ARRAY(SELECT x FROM UNNEST(a) AS u(x) WHERE x IS NOT NULL ORDER BY x)"
                   + where)
            column = "a"
            for k in targets:
                new[k] = sorted(v for v in (self.rows[k]["a"] or []) if v is not None)
        elif form == 6:
            sql = "UPDATE c SET m = MULTISET(SELECT x FROM UNNEST(a) AS u(x))" + where
            column = "m"
            for k in targets:
                new[k] = ordered(list(self.rows[k]["a"] or []))
        else:
            sql = "UPDATE c SET b = ARRAY(SELECT x FROM UNNEST(s) AS u(x) ORDER BY x DESC)" + where
            column = "b"
            for k in targets:
                # NULLs first ascending, so last descending.
                new[k] = list(reversed(self.rows[k]["s"] or []))

        def apply():
            for k, value in new.items():
                self.rows[k][column] = value
        self.change(sql, (), state, apply)

    def delete(self):
        rng = self.rng
        form = rng.randrange(6)
        if form == 0:
            v = rng.choice(INTS + [None])
            sql = "DELETE FROM c WHERE %s MEMBER OF m" % lit(v)
            gone = [k for k, row in self.rows.items() if member(v, row["m"]) is True]
        elif form == 1:
            n = rng.randrange(1, 6)
            sql = "DELETE FROM c WHERE CARDINALITY(a) > %d" % n
            gone = [k for k, row in self.rows.items() if row["a"] is not None and len(row["a"]) > n]
        elif form == 2:
            negate = rng.random() < 0.5
            sql = "DELETE FROM c WHERE s IS %sA SET" % ("NOT " if negate else "")
            gone = [k for k, row in self.rows.items()
                    if (not3(is_a_set(row["s"])) if negate else is_a_set(row["s"])) is True]
        elif form == 3:
            target = self.values(INTS, 3)
            sql = "DELETE FROM c WHERE a = %s" % arr(target)
            gone = [k for k, row in self.rows.items() if eq_array(row["a"], target) is True]
        elif form == 4:
            target = self.values(INTS, 0, exact=self.rng.randrange(1, 3))
            sql = "DELETE FROM c WHERE %s SUBMULTISET OF m" % mul(target)
            gone = [k for k, row in self.rows.items() if submultiset(ordered(target), row["m"]) is True]
        else:
            target = self.values(INTS, 3)
            sql = "DELETE FROM c WHERE m = %s" % mul(target)
            gone = [k for k, row in self.rows.items() if eq_multiset(row["m"], ordered(target)) is True]

        def apply():
            for k in gone:
                del self.rows[k]
        self.change(sql, (), None, apply)

    # -- queries --
    def query(self):
        rng, rows = self.rng, self.rows
        keys = self.keys()
        form = rng.randrange(22)
        if form == 0:
            self.compare("SELECT k, a, b, m, s FROM c ORDER BY k",
                         [(k, rows[k]["a"], rows[k]["b"], rows[k]["m"], rows[k]["s"]) for k in keys])
        elif form == 1:
            self.compare("SELECT c.k, u.x, u.n FROM c, UNNEST(c.a) WITH ORDINALITY AS u(x, n) ORDER BY 1, 3",
                         [(k, x, n) for k in keys for n, x in enumerate(rows[k]["a"] or [], 1)])
        elif form == 2:
            expected = []
            for k in keys:
                b = rows[k]["b"]
                expected += [(k, x, n) for n, x in enumerate(b, 1)] if b else [(k, None, None)]
            self.compare("SELECT c.k, u.x, u.n FROM c LEFT JOIN UNNEST(c.b) WITH ORDINALITY AS u(x, n) ON TRUE "
                         "ORDER BY 1, 3", expected)
        elif form == 3:
            expected = []
            for k in keys:
                a, m, s = rows[k]["a"], rows[k]["m"], rows[k]["s"]
                expected.append((k, None if a is None else len(a), None if m is None else len(m), is_a_set(m),
                                 None if s is None else not s, None if s is None else ordered(list(set(s))), A_MAX))
            self.compare("SELECT k, CARDINALITY(a), CARDINALITY(m), m IS A SET, s IS EMPTY, SET(s), "
                         "ARRAY_MAX_CARDINALITY(a) FROM c ORDER BY k", expected)
        elif form == 4:
            i = rng.randrange(0, 4)
            state = None
            for k in keys:
                a = rows[k]["a"]
                if a is not None and not 1 <= i <= len(a):
                    state = "2202E"
            expected = [(k, None if rows[k]["a"] is None else rows[k]["a"][i - 1]) for k in keys] if not state else None
            self.compare("SELECT k, a[%d] FROM c ORDER BY k" % i, expected, state)
        elif form == 5:
            i = rng.randrange(1, 4)
            self.compare("SELECT k, a[%d], (a)[CARDINALITY(a)] FROM c WHERE CARDINALITY(a) >= %d ORDER BY k" % (i, i),
                         [(k, rows[k]["a"][i - 1], rows[k]["a"][-1]) for k in keys
                          if rows[k]["a"] is not None and len(rows[k]["a"]) >= i])
        elif form == 6:
            v = rng.choice(INTS + [None])
            negate = rng.random() < 0.5
            self.compare("SELECT k FROM c WHERE %s %sMEMBER OF m ORDER BY k" % (lit(v), "NOT " if negate else ""),
                         [(k,) for k in keys
                          if (not3(member(v, rows[k]["m"])) if negate else member(v, rows[k]["m"])) is True])
        elif form == 7:
            x = self.values(INTS, 3)
            y = self.values(INTS, 3)
            self.compare("SELECT k, a = %s, m = %s, a <> %s, m <> %s FROM c ORDER BY k" % (arr(x), mul(y), arr(x), mul(y)),
                         [(k, eq_array(rows[k]["a"], x), eq_multiset(rows[k]["m"], ordered(y)),
                           not3(eq_array(rows[k]["a"], x)), not3(eq_multiset(rows[k]["m"], ordered(y))))
                          for k in keys])
        elif form == 8:
            x, y, z = self.values(INTS, 3), self.values(INTS, 3), self.values(INTS, 3)
            ex, ey, ez = rng.random() < 0.5, rng.random() < 0.5, rng.random() < 0.5
            word = lambda every: "ALL" if every else "DISTINCT"
            self.compare("SELECT k, m MULTISET UNION %s %s, m MULTISET INTERSECT %s %s, m MULTISET EXCEPT %s %s "
                         "FROM c ORDER BY k" % (word(ex), mul(x), word(ey), mul(y), word(ez), mul(z)),
                         [(k, multiset_op("UNION", ex, rows[k]["m"], x),
                           multiset_op("INTERSECT", ey, rows[k]["m"], y),
                           multiset_op("EXCEPT", ez, rows[k]["m"], z)) for k in keys])
        elif form == 9:
            x = self.values(INTS, 2)
            y = self.values(S_WORDS, 4)
            self.compare("SELECT k, %s SUBMULTISET OF m, s SUBMULTISET OF %s, s NOT SUBMULTISET OF %s "
                         "FROM c ORDER BY k" % (mul(x), mul(y), mul(y)),
                         [(k, submultiset(ordered(x), rows[k]["m"]), submultiset(rows[k]["s"], ordered(y)),
                           not3(submultiset(rows[k]["s"], ordered(y)))) for k in keys])
        elif form == 10:
            low = rng.randrange(KEYS)
            chosen = [k for k in keys if k >= low]
            cards = [len(rows[k]["a"]) for k in chosen if rows[k]["a"] is not None]
            ms = [rows[k]["m"] for k in chosen if rows[k]["m"] is not None]
            fusion = ordered([v for m in ms for v in m]) if ms else None
            inter = None
            for m in ms:
                inter = m if inter is None else multiset_op("INTERSECT", True, inter, m)
            self.compare("SELECT ARRAY_AGG(k ORDER BY k DESC), COLLECT(CARDINALITY(a)), FUSION(m), INTERSECTION(m), "
                         "ARRAY_AGG(CARDINALITY(s) ORDER BY k) FROM c WHERE k >= %d" % low,
                         [(sorted(chosen, reverse=True) or None, ordered(cards) if cards else None, fusion, inter,
                           [None if rows[k]["s"] is None else len(rows[k]["s"]) for k in chosen] or None)])
        elif form == 11:
            groups = collections.defaultdict(list)
            for k in keys:
                a = rows[k]["a"]
                groups[None if a is None else len(a)].append(k)
            self.compare("SELECT CARDINALITY(a), ARRAY_AGG(k ORDER BY k), "
                         "ARRAY_AGG(k ORDER BY k) FILTER (WHERE k % 2 = 0) FROM c GROUP BY CARDINALITY(a) ORDER BY 1",
                         [(g, groups[g], [k for k in groups[g] if k % 2 == 0] or None)
                          for g in sorted(groups, key=nulls_first)])
        elif form == 12:
            counts = Counter(None if rows[k]["a"] is None else tuple(rows[k]["a"]) for k in keys)
            self.compare("SELECT a, COUNT(*) FROM c GROUP BY a",
                         [(None if g is None else list(g), n) for g, n in counts.items()], unordered=True)
        elif form == 13:
            distinct = set(None if rows[k]["m"] is None else tuple(rows[k]["m"]) for k in keys)
            self.compare("SELECT DISTINCT m FROM c", [(None if g is None else list(g),) for g in distinct],
                         unordered=True)
        elif form == 14:
            self.compare("SELECT k, ARRAY(SELECT x FROM UNNEST(c.a) AS u(x) WHERE x IS NOT NULL ORDER BY x DESC), "
                         "(SELECT SUM(x) FROM UNNEST(c.m) AS u(x)) FROM c ORDER BY k",
                         [(k, sorted((v for v in rows[k]["a"] or [] if v is not None), reverse=True),
                           sum(v for v in rows[k]["m"] if v is not None)
                           if rows[k]["m"] and any(v is not None for v in rows[k]["m"]) else None)
                          for k in keys])
        elif form == 15:
            self.compare("SELECT x.k, y.k FROM c AS x JOIN c AS y ON x.a = y.a ORDER BY 1, 2",
                         [(p, q) for p in keys for q in keys if eq_array(rows[p]["a"], rows[q]["a"]) is True])
        elif form == 16:
            column = rng.choice(["a", "b", "m", "s"])
            descending = rng.random() < 0.3
            order = sorted(keys, key=lambda k: (collection_key(rows[k][column]), k))
            if descending:
                # DESC reverses the collections, not the tie-breaking key.
                order = sorted(keys, key=lambda k: k)
                order = sorted(order, key=lambda k: collection_key(rows[k][column]), reverse=True)
            self.compare("SELECT k FROM c ORDER BY %s%s, k" % (column, " DESC" if descending else ""),
                         [(k,) for k in order])
        elif form == 17:
            counts = Counter(v for k in keys for v in rows[k]["m"] or [])
            self.compare("SELECT x, COUNT(*) FROM c, UNNEST(c.m) AS u(x) GROUP BY x ORDER BY x",
                         [(v, counts[v]) for v in sorted(counts, key=nulls_first)])
        elif form == 18:
            k = rng.randrange(KEYS)
            row = rows.get(k)
            state = None
            expected = []
            if row is not None:
                s = row["s"]
                if s is not None and len(s) != 1:
                    state = "21000"
                else:
                    expected = [(None if s is None else s[0],)]
            self.compare("SELECT ELEMENT(s) FROM c WHERE k = %d" % k, expected, state)
        elif form == 19:
            w = rng.choice(B_WORDS)
            self.compare("SELECT k FROM c WHERE EXISTS (SELECT 1 FROM UNNEST(c.b) AS u(x) WHERE x = %s) ORDER BY k"
                         % lit(w), [(k,) for k in keys if w in (rows[k]["b"] or [])])
        elif form == 20:
            n = rng.randrange(0, 3)
            state = None
            for k in keys:
                a = rows[k]["a"]
                if a is not None and n > len(a):
                    state = "2202E"
            self.compare("SELECT k, TRIM_ARRAY(a, %d) FROM c ORDER BY k" % n,
                         None if state else [(k, None if rows[k]["a"] is None else rows[k]["a"][:len(rows[k]["a"]) - n])
                                             for k in keys], state)
        else:
            counts = Counter(None if rows[k]["s"] is None else tuple(rows[k]["s"]) for k in keys)
            self.compare("SELECT s, COUNT(*), MIN(k) FROM c GROUP BY s",
                         [(None if g is None else list(g), n,
                           min(k for k in keys if (None if rows[k]["s"] is None else tuple(rows[k]["s"])) == g))
                          for g, n in counts.items()], unordered=True)

    def step(self, nested=False):
        kind = self.rng.randrange(100)
        if kind < 24:
            self.insert()
        elif kind < 36:
            self.assign()
        elif kind < 46:
            self.update_many()
        elif kind < 51:
            self.delete()
        elif kind < 54 and not nested:
            self.transaction()
        else:
            self.query()

    def transaction(self):
        self.change("BEGIN")
        saved = copy.deepcopy(self.rows)
        for _ in range(self.rng.randrange(1, 8)):
            self.step(nested=True)
        if self.rng.random() < 0.5:
            self.change("ROLLBACK")
            self.rows = saved
        else:
            self.change("COMMIT")


def reopened_checks(db, rows):
    keys = sorted(rows)
    got = db.execute("SELECT k, a, b, m, s FROM c ORDER BY k")
    assert got == [(k, rows[k]["a"], rows[k]["b"], rows[k]["m"], rows[k]["s"]) for k in keys], got
    got = db.execute("SELECT c.k, u.x FROM c, UNNEST(c.m) AS u(x) ORDER BY 1, 2")
    assert got == [(k, x) for k in keys for x in rows[k]["m"] or []], got
    # The declared limits came back with the table.
    assert db.execute("SELECT column_name, data_type, maximum_cardinality FROM information_schema.columns "
                      "WHERE table_name = 'c' ORDER BY ordinal_position") == [
        ("k", "integer", None), ("a", "ARRAY", A_MAX), ("b", "ARRAY", 1048576),
        ("m", "MULTISET", 1048576), ("s", "MULTISET", 1048576)]
    assert db.execute("SELECT ARRAY_MAX_CARDINALITY(a) FROM c FETCH FIRST 1 ROW ONLY") in ([], [(A_MAX,)])


def workload(rng, rounds, folder):
    statements = queries = errors = reopened = 0
    for round_number in range(rounds):
        live = os.path.join(folder, "live%d" % round_number) if round_number % 5 == 0 else None
        db = dsadb.connect(live=live) if live else dsadb.connect(sort_memory=rng.choice([0, 512]))
        db.execute(TABLE)
        run = Run(rng, db)
        for _ in range(rng.randrange(15, 40)):
            run.insert()
        for _ in range(rng.randrange(80, 220)):
            run.step()
        statements += run.statements
        queries += run.queries
        errors += run.errors
        if live:
            snap = os.path.join(folder, "round%d.snap" % round_number)
            db.save(snap)
            db.close()
            for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
                reopened_checks(opened, run.rows)
                opened.integrity_check()
                opened.close()
                reopened += 1
            # The limits still hold for writes after reopening.
            db = dsadb.connect(live=live)
            expect_error(db, "INSERT INTO c (k, a) VALUES (100, ARRAY[1, 2, 3, 4, 5, 6])", "2202F")
            expect_error(db, "INSERT INTO c (k, s) VALUES (100, MULTISET['abc'])", "22001")
            db.close()
        else:
            db.close()
    return statements, queries, errors, reopened


# ---- the rules ------------------------------------------------------------

def rules(folder):
    db = dsadb.connect()
    checks = 0

    def same(sql, expected, args=()):
        nonlocal checks
        got = db.execute(sql, args) if args else db.execute(sql)
        assert got == expected, (sql, got, expected)
        checks += 1

    def fails(sql, state, fragment="", args=()):
        nonlocal checks
        expect_error(db, sql, state, args, fragment)
        checks += 1

    # Constructors and their element types (6.36, 6.38).
    same("SELECT ARRAY[1, 2], ARRAY[], MULTISET[2, 1, 2], MULTISET[]", [([1, 2], [], [1, 2, 2], [])])
    same("SELECT ARRAY[1, 2.5], ARRAY[1, 2.5e0], ARRAY['a', NULL]",
         [([decimal.Decimal("1"), decimal.Decimal("2.5")], [1.0, 2.5], ["a", None])])
    same("SELECT ARRAY[DATE '2024-01-02', NULL], ARRAY[TRUE, FALSE], ARRAY[X'0A']",
         [(["2024-01-02", None], [True, False], [b"\n"])])
    same("SELECT TYPEOF(ARRAY[1]), TYPEOF(MULTISET['a']), TYPEOF(ARRAY[])", [("array", "multiset", "array")])
    fails("SELECT ARRAY[ARRAY[1]]", "42804", "elements cannot be collections")
    fails("SELECT ARRAY[1, DATE '2024-01-02']", "42804", "different types")
    # A quoted string beside typed elements reads as their type, as in PostgreSQL.
    same("SELECT ARRAY[1, '2'], ARRAY['a', 'b']", [([1, 2], ["a", "b"])])
    fails("SELECT ARRAY[1, 'a']", "22P02", "invalid input syntax")
    fails("SELECT ARRAY[1] < ARRAY[2]", "42804", "only for equality")
    fails("SELECT MULTISET[1] MULTISET UNION ARRAY[1]", "42804")
    fails("SELECT ARRAY[1] || MULTISET[1]", "42804")

    # Element access and its errors (6.24, 6.25).
    same("SELECT ARRAY[5, 6, 7][2], (ARRAY[5, 6])[1], CARDINALITY(ARRAY[NULL, NULL]), CARDINALITY(MULTISET[])",
         [(6, 5, 2, 0)])
    same("SELECT (CAST(NULL AS INTEGER ARRAY))[1], ARRAY[1][CAST(NULL AS INTEGER)], "
         "CARDINALITY(CAST(NULL AS INTEGER ARRAY))", [(None, None, None)])
    fails("SELECT ARRAY[5, 6][3]", "2202E", "array element error")
    fails("SELECT ARRAY[5, 6][0]", "2202E")
    fails("SELECT MULTISET[1][1]", "42804", "only an array")
    fails("SELECT ARRAY[1]['x']", "42804")
    same("SELECT TRIM_ARRAY(ARRAY[1, 2, 3], 2), TRIM_ARRAY(ARRAY[1], 0), TRIM_ARRAY(ARRAY[1], 1)", [([1], [1], [])])
    fails("SELECT TRIM_ARRAY(ARRAY[1, 2], 3)", "2202E")
    fails("SELECT TRIM_ARRAY(ARRAY[1, 2], -1)", "2202E")
    same("SELECT ARRAY[1] || ARRAY[2, NULL], ARRAY[] || ARRAY[3], ARRAY[1] || CAST(NULL AS INTEGER ARRAY)",
         [([1, 2, None], [3], None)])
    same("SELECT ARRAY_MAX_CARDINALITY(ARRAY[1]), MAX_CARDINALITY(ARRAY[1])", [(1048576, 1048576)])
    same("SELECT ELEMENT(MULTISET['x'])", [("x",)])
    fails("SELECT ELEMENT(MULTISET[1, 2])", "21000", "cardinality violation")
    fails("SELECT ELEMENT(MULTISET[])", "21000")

    # Three-valued equality (8.2): arrays pair by position, multisets by
    # any pairing of their elements.
    same("SELECT ARRAY[1, NULL] = ARRAY[1, 2], ARRAY[1, NULL] = ARRAY[2, NULL], ARRAY[1] = ARRAY[1, 2], "
         "ARRAY[] = ARRAY[], ARRAY[1, 2] <> ARRAY[1, 2]", [(None, False, False, True, False)])
    same("SELECT MULTISET[1, NULL] = MULTISET[NULL, 1], MULTISET[1, 2] = MULTISET[2, 1], "
         "MULTISET[1, NULL] = MULTISET[1, 2], MULTISET[1, NULL] = MULTISET[2, 3], "
         "MULTISET[1, 1, NULL] = MULTISET[1, 2, 2], MULTISET[1] = MULTISET[1.0]",
         [(None, True, None, False, False, True)])
    same("SELECT ARRAY[1, NULL] IS DISTINCT FROM ARRAY[1, NULL], MULTISET[NULL, 1] IS NOT DISTINCT FROM MULTISET[1, NULL]",
         [(False, True)])
    same("SELECT COALESCE(CAST(NULL AS INTEGER ARRAY), ARRAY[0]), NULLIF(ARRAY[1], ARRAY[1]), "
         "CASE WHEN TRUE THEN ARRAY[1] ELSE ARRAY[2, 3] END", [([0], None, [1])])

    # Membership and the multiset predicates (8.16-8.19).
    same("SELECT 1 MEMBER OF MULTISET[NULL], NULL MEMBER OF MULTISET[1], 1 MEMBER OF MULTISET[], "
         "2 MEMBER OF MULTISET[1, 2], 3 NOT MEMBER OF MULTISET[1, 2]", [(None, None, False, True, True)])
    same("SELECT MULTISET[NULL] SUBMULTISET OF MULTISET[NULL], MULTISET[1] SUBMULTISET OF MULTISET[NULL], "
         "MULTISET[] SUBMULTISET OF MULTISET[NULL], MULTISET[1, 1] SUBMULTISET OF MULTISET[1, 2, 1], "
         "MULTISET[1, 1] SUBMULTISET OF MULTISET[1, 2]", [(None, False, True, True, False)])
    same("SELECT MULTISET[1, NULL] IS A SET, MULTISET[NULL, NULL] IS A SET, MULTISET[] IS EMPTY, "
         "MULTISET[NULL] IS NOT EMPTY, CAST(NULL AS INTEGER MULTISET) IS A SET", [(True, False, True, True, None)])
    same("SELECT SET(MULTISET[NULL, NULL, 1, 1]), MULTISET[NULL, 1] MULTISET INTERSECT ALL MULTISET[NULL, NULL], "
         "MULTISET[NULL, 1] MULTISET EXCEPT ALL MULTISET[NULL], MULTISET[NULL, NULL, 1] MULTISET UNION MULTISET[NULL]",
         [([None, 1], [None], [1], [None, 1])])
    same("SELECT MULTISET[3, 1] MULTISET UNION ALL MULTISET[1], MULTISET[1, 1, 2] MULTISET EXCEPT DISTINCT MULTISET[2]",
         [([1, 1, 3], [1])])
    fails("SELECT 1 MEMBER OF ARRAY[1]", "42804")
    fails("SELECT 'a' MEMBER OF MULTISET[1]", "42804")

    # CAST between collection types converts each element (6.13).
    same("SELECT CAST(ARRAY['1', '2'] AS INTEGER ARRAY), CAST(ARRAY['abc'] AS VARCHAR(2) ARRAY), "
         "CAST(MULTISET[2, 1] AS BIGINT MULTISET)", [([1, 2], ["ab"], [1, 2])])
    fails("SELECT CAST(ARRAY[1, 2, 3] AS INTEGER ARRAY[2])", "2202F", "right truncation")
    fails("SELECT CAST(ARRAY[1] AS INTEGER MULTISET)", "42804")
    # To text, as PostgreSQL prints an array.
    same("SELECT CAST(ARRAY[1] AS VARCHAR(10)), CAST(MULTISET[2, 1] AS TEXT)", [("{1}", "{1,2}")])
    fails("SELECT CAST(ARRAY['x'] AS INTEGER ARRAY)", "22018")

    # ARRAY(query) and MULTISET(query) keep the query's order and NULLs (6.37, 6.39).
    same("SELECT ARRAY(SELECT x FROM UNNEST(ARRAY[3, NULL, 1]) AS u(x) ORDER BY x DESC), "
         "MULTISET(SELECT x FROM UNNEST(ARRAY[2, 1, 2]) AS u(x)), ARRAY(SELECT 1 WHERE FALSE)",
         [([3, 1, None], [1, 2, 2], [])])
    fails("SELECT ARRAY(SELECT 1, 2)", "42804", "one column")
    fails("SELECT ARRAY(SELECT ARRAY[1])", "42804")

    # The collection aggregates (10.9): ARRAY_AGG keeps NULLs, the others
    # skip them; FILTER drops rows; no rows give NULL.
    for memory in (0, 512):
        agg = dsadb.connect(sort_memory=memory)
        agg.execute("CREATE TABLE g (k INTEGER PRIMARY KEY, v INTEGER, grp INTEGER, m INTEGER MULTISET)")
        agg.execute("INSERT INTO g VALUES (1, 1, 0, MULTISET[1, 1, 2]), (2, NULL, 1, MULTISET[2, NULL]), "
                    "(3, 3, 0, NULL), (4, 4, 1, MULTISET[]), (5, NULL, 0, MULTISET[2, 2])")
        for sql, expected in [
                ("SELECT ARRAY_AGG(v ORDER BY k), ARRAY_AGG(v ORDER BY k) FILTER (WHERE k > 2), COLLECT(v), "
                 "FUSION(m), INTERSECTION(m) FROM g",
                 [([1, None, 3, 4, None], [3, 4, None], [1, 3, 4], [None, 1, 1, 2, 2, 2, 2], [])]),
                ("SELECT grp, ARRAY_AGG(v ORDER BY k DESC), COLLECT(v), FUSION(m), INTERSECTION(m) "
                 "FROM g GROUP BY grp ORDER BY grp",
                 [(0, [None, 3, 1], [1, 3], [1, 1, 2, 2, 2], [2]), (1, [4, None], [4], [None, 2], [])]),
                ("SELECT ARRAY_AGG(v), COLLECT(v), FUSION(m), INTERSECTION(m) FROM g WHERE k > 10",
                 [(None, None, None, None)]),
                ("SELECT COLLECT(v) FROM g WHERE v IS NULL", [(None,)]),
                ("SELECT ARRAY_AGG(v) FILTER (WHERE FALSE) FROM g", [(None,)]),
                ("SELECT grp, ARRAY_AGG(m ORDER BY k) FROM g GROUP BY grp ORDER BY grp", None)]:
            if expected is None:
                expect_error(agg, sql, "42804", fragment="cannot be collections")
            else:
                got = agg.execute(sql)
                assert got == expected, (memory, sql, got, expected)
            checks += 1
        # ARRAY_AGG is a window function too (PostgreSQL's); COLLECT and the
        # multiset aggregates are not.
        whole = agg.execute("SELECT DISTINCT ARRAY_AGG(v) OVER () FROM g")
        assert whole == agg.execute("SELECT ARRAY_AGG(v) FROM g"), (memory, whole)
        expect_error(agg, "SELECT COLLECT(v) OVER () FROM g", "42601")
        agg.close()

    # Columns: store assignment checks the declared maximum and each
    # element's type (9.2).
    for sql in ["CREATE TABLE t (k INTEGER PRIMARY KEY, a INTEGER ARRAY[3], v VARCHAR(2) ARRAY, "
                "m DECIMAL(5, 2) MULTISET, d DATE ARRAY)",
                "INSERT INTO t VALUES (1, ARRAY[1, 2], ARRAY['ab'], MULTISET[1.5, 1.25], ARRAY[DATE '2024-02-29'])",
                "INSERT INTO t (k) VALUES (2)"]:
        db.execute(sql)
    fails("INSERT INTO t (k, a) VALUES (3, ARRAY[1, 2, 3, 4])", "2202F", "right truncation")
    fails("INSERT INTO t (k, v) VALUES (3, ARRAY['abc'])", "22001")
    fails("INSERT INTO t (k, m) VALUES (3, MULTISET[12345.5])", "22003")
    fails("INSERT INTO t (k, a) VALUES (3, ARRAY['x'])", "42804")
    fails("INSERT INTO t (k, a) VALUES (3, MULTISET[1])", "42804")
    fails("INSERT INTO t (k, a) VALUES (3, 1)", "42804")
    same("SELECT a, v, m, d FROM t ORDER BY k",
         [([1, 2], ["ab"], [decimal.Decimal("1.25"), decimal.Decimal("1.50")], ["2024-02-29"]),
          (None, None, None, None)])
    same("SELECT ARRAY_MAX_CARDINALITY(a), ARRAY_MAX_CARDINALITY(v) FROM t WHERE k = 1", [(3, 1048576)])

    # SET a[i] = v (14.15).
    same("UPDATE t SET a[3] = 9 WHERE k = 1 RETURNING a", [([1, 2, 9],)])
    db.execute("UPDATE t SET a = ARRAY[1] WHERE k = 1")
    same("UPDATE t SET a[3] = 7 WHERE k = 1 RETURNING a", [([1, None, 7],)])
    fails("UPDATE t SET a[4] = 1 WHERE k = 1", "2202E", "array element error")
    fails("UPDATE t SET a[0] = 1 WHERE k = 1", "2202E")
    fails("UPDATE t SET a[1] = 1 WHERE k = 2", "2200E", "null value in array target")
    fails("UPDATE t SET a[NULL] = 1 WHERE k = 1", "2200E")
    fails("UPDATE t SET a[1] = 'x' WHERE k = 1", "42804")
    fails("UPDATE t SET v[1] = 'abc' WHERE k = 1", "22001")
    fails("UPDATE t SET m[1] = 1 WHERE k = 1", "42804", "only an array")
    fails("UPDATE t SET k[1] = 1", "42804")
    same("UPDATE t SET a[1] = a[1] + 10, v[2] = 'z' WHERE k = 1 RETURNING a, v", [([11, None, 7], ["ab", "z"])])
    same("INSERT INTO t (k, a) VALUES (1, ARRAY[0]) ON CONFLICT (k) DO UPDATE SET a[2] = 5 RETURNING a",
         [([11, 5, 7],)])
    fails("MERGE INTO t USING (VALUES (1)) AS s(x) ON t.k = s.x WHEN MATCHED THEN UPDATE SET a[1] = 0", "42601")

    # UNNEST (7.6): elements side by side, padded with NULLs, then their
    # ordinality; it may read the FROM items before it.
    same("SELECT * FROM UNNEST(ARRAY[10, 20]) WITH ORDINALITY", [(10, 1), (20, 2)])
    same("SELECT * FROM UNNEST(ARRAY[1, 2], ARRAY['a', 'b', 'c'], MULTISET[NULL]) WITH ORDINALITY AS u(x, y, z, n)",
         [(1, "a", None, 1), (2, "b", None, 2), (None, "c", None, 3)])
    same("SELECT unnest FROM UNNEST(MULTISET[3, 1, 2])", [(1,), (2,), (3,)])
    same("SELECT unnest1, unnest2, ordinality FROM UNNEST(ARRAY[1], ARRAY[2]) WITH ORDINALITY", [(1, 2, 1)])
    same("SELECT * FROM UNNEST(CAST(NULL AS INTEGER ARRAY)) AS u, UNNEST(ARRAY[1]) AS v", [])
    same("SELECT * FROM UNNEST(ARRAY[]) AS u(x)", [])
    same("SELECT x FROM UNNEST(CAST(? AS INTEGER ARRAY)) AS u(x)", [(3,), (None,)], args=([3, None],))
    fails("SELECT * FROM UNNEST(?) AS u(x)", "42804", "use CAST", args=([1],))
    fails("SELECT * FROM UNNEST(5)", "42804", "an array or multiset is required")
    fails("SELECT * FROM UNNEST(ARRAY[1]) AS u(x, y)", "42601", "differ in number")
    fails("SELECT * FROM UNNEST()", "42601")
    error = expect_error(db, "SELECT * FROM UNNEST(ARRAY[1], ARRAY[1 / 0])", "22012")
    checks += 1
    db.execute("CREATE TABLE r (k INTEGER PRIMARY KEY, a INTEGER ARRAY, b VARCHAR(5) MULTISET)")
    db.execute("INSERT INTO r VALUES (1, ARRAY[1, 2], MULTISET['x', 'x', 'y']), (2, ARRAY[], MULTISET[]), "
               "(3, NULL, NULL), (4, ARRAY[7, NULL], MULTISET['z'])")
    same("SELECT r.k, u.x, u.n FROM r, UNNEST(r.a) WITH ORDINALITY AS u(x, n) ORDER BY 1, 3",
         [(1, 1, 1), (1, 2, 2), (4, 7, 1), (4, None, 2)])
    same("SELECT r.k, u.x FROM r CROSS JOIN UNNEST(a) AS u(x) WHERE u.x IS NOT NULL ORDER BY 1, 2",
         [(1, 1), (1, 2), (4, 7)])
    same("SELECT r.k, u.x FROM r LEFT JOIN UNNEST(r.a) AS u(x) ON TRUE ORDER BY 1, 2",
         [(1, 1), (1, 2), (2, None), (3, None), (4, None), (4, 7)])
    same("SELECT r.k, u.x FROM r JOIN LATERAL UNNEST(r.a) AS u(x) ON u.x > 1 ORDER BY 1", [(1, 2), (4, 7)])
    same("SELECT k, (SELECT COUNT(*) FROM UNNEST(r.b) AS u(x) WHERE x = 'x') FROM r ORDER BY k",
         [(1, 2), (2, 0), (3, 0), (4, 0)])
    same("SELECT k FROM r WHERE 2 IN (SELECT * FROM UNNEST(r.a)) OR EXISTS (SELECT 1 FROM UNNEST(r.b) AS u(x) "
         "WHERE x = 'z') ORDER BY k", [(1,), (4,)])
    same("SELECT r.k, d.* FROM r, LATERAL (SELECT x, COUNT(*) FROM UNNEST(r.b) AS q(x) GROUP BY x) AS d "
         "ORDER BY 1, 2", [(1, "x", 2), (1, "y", 1), (4, "z", 1)])
    same("SELECT r.k, v.y FROM r RIGHT JOIN UNNEST(ARRAY[1, 5]) AS v(y) ON v.y = r.k ORDER BY 2", [(1, 1), (None, 5)])
    same("SELECT * FROM UNNEST(ARRAY[1, 2]) AS u(x) NATURAL JOIN UNNEST(ARRAY[2, 3]) AS v(x)", [(2,)])
    same("SELECT r.k, v.y FROM r FULL JOIN UNNEST(ARRAY[1, 9]) AS v(y) ON v.y = r.k ORDER BY 2, 1",
         [(2, None), (3, None), (4, None), (1, 1), (None, 9)])
    fails("SELECT r.k FROM r RIGHT JOIN UNNEST(r.a) AS u(x) ON TRUE", "42703", "unknown column")
    fails("SELECT r.k FROM r RIGHT JOIN LATERAL UNNEST(r.a) AS u(x) ON TRUE", "42601")
    same("SELECT k, (SELECT COUNT(*) FROM (VALUES (1)) AS z(w) FULL JOIN UNNEST(r.a) AS u(x) ON x = w) "
         "FROM r ORDER BY k", [(1, 2), (2, 1), (3, 1), (4, 3)])
    db.execute("CREATE VIEW flat AS SELECT r.k, u.x FROM r, UNNEST(r.a) AS u(x)")
    same("SELECT * FROM flat ORDER BY 1, 2", [(1, 1), (1, 2), (4, None), (4, 7)])
    same("WITH w AS (SELECT a FROM r WHERE k = 1) SELECT x FROM w, UNNEST(w.a) AS u(x) ORDER BY x", [(1,), (2,)])
    same("SELECT * FROM UNNEST(ARRAY(SELECT k FROM r ORDER BY k DESC)) WITH ORDINALITY AS u(x, n)",
         [(4, 1), (3, 2), (2, 3), (1, 4)])
    same("INSERT INTO r SELECT x + 10, ARRAY[x], NULL FROM UNNEST(ARRAY[1, 2]) AS u(x) RETURNING k, a",
         [(11, [1]), (12, [2])])
    same("DELETE FROM r WHERE 2 MEMBER OF MULTISET(SELECT * FROM UNNEST(a)) RETURNING k", [(1,), (12,)])
    # Each operand is evaluated once.
    db.execute("CREATE SEQUENCE q")
    same("SELECT * FROM UNNEST(ARRAY[NEXT VALUE FOR q, NEXT VALUE FOR q]) AS u(x)", [(1,), (2,)])
    same("SELECT NEXT VALUE FOR q", [(3,)])
    # Errors in an operand point into it, as the statement wrote it.
    for sql, at in [("SELECT * FROM UNNEST(ARRAY[1], ARRAY[1 / 0])", "/"),
                    ("SELECT * FROM UNNEST(ARRAY[1], nothing)", "nothing"),
                    ("SELECT * FROM (VALUES (ARRAY[1])) AS r(a) RIGHT JOIN UNNEST(r.a) AS u(x) ON TRUE", "r.a"),
                    ("SELECT * FROM UNNEST(ARRAY[1], ARRAY[1 +])", "])"),
                    ("SELECT * FROM UNNEST(ARRAY[1], 5)", "UNNEST")]:
        output = subprocess.run([CLI, "-e", sql], capture_output=True, text=True).stderr
        offset = int(re.search(r"at byte (\d+)", output).group(1))
        assert sql.index(at) <= offset <= sql.index(at) + 1, (sql, output)
        checks += 1

    # A derived table reads the queries around its FROM clause, never the
    # FROM items beside it unless LATERAL (7.6).
    same("SELECT k, (SELECT y FROM (SELECT r.k * 2 AS y) AS d) FROM r ORDER BY k",
         [(2, 4), (3, 6), (4, 8), (11, 22)])
    same("SELECT k, (SELECT COUNT(*) FROM r AS z, (SELECT r.k AS y) AS d WHERE z.k <= d.y) FROM r ORDER BY k",
         [(2, 1), (3, 2), (4, 3), (11, 4)])
    same("SELECT k, (SELECT y FROM (VALUES (1)) AS z(w), LATERAL (SELECT r.k + w AS y) AS d) FROM r ORDER BY k",
         [(2, 3), (3, 4), (4, 5), (11, 12)])
    fails("SELECT * FROM r, (SELECT r.k) AS d", "42703")
    fails("SELECT * FROM (SELECT x) AS d(x)", "42703")
    # A derived table's collection keeps its elements' fractions: seconds
    # to the microsecond, and each decimal's own scale.
    same("SELECT * FROM (SELECT ARRAY[CAST('2026-06-28 12:25:58.808+00:00' AS TIMESTAMP(3) WITH TIME ZONE)] AS v) "
         "AS d", [(["2026-06-28 12:25:58.808+00:00"],)])
    same("SELECT * FROM (SELECT ARRAY[TIME '12:25:58.123456'] AS a, MULTISET[TIMESTAMP '2026-01-01 00:00:00.5'] AS b) "
         "AS d",
         [(["12:25:58.123456"], ["2026-01-01 00:00:00.5"])])
    same("SELECT * FROM (SELECT ARRAY[CAST(1.25 AS DECIMAL(10, 2)), 3.125] AS v) AS d",
         [([decimal.Decimal("1.25"), decimal.Decimal("3.125")],)])

    # information_schema: collection columns and their element types.
    same("SELECT column_name, data_type, character_maximum_length, maximum_cardinality, dtd_identifier "
         "FROM information_schema.columns WHERE table_name = 't' ORDER BY ordinal_position",
         [("k", "integer", None, None, "1"), ("a", "ARRAY", None, 3, "2"), ("v", "ARRAY", None, 1048576, "3"),
          ("m", "MULTISET", None, 1048576, "4"), ("d", "ARRAY", None, 1048576, "5")])
    same("SELECT object_name, object_type, collection_type_identifier, data_type, character_maximum_length, "
         "numeric_precision, numeric_scale, datetime_precision, maximum_cardinality "
         "FROM information_schema.element_types WHERE object_name = 't' ORDER BY collection_type_identifier",
         [("t", "TABLE", "2", "integer", None, 32, 0, None, 3),
          ("t", "TABLE", "3", "character varying", 2, None, None, None, 1048576),
          ("t", "TABLE", "4", "decimal", None, 5, 2, None, 1048576),
          ("t", "TABLE", "5", "date", None, None, None, 0, 1048576)])

    # Domains over collection types keep their maximum and constraints.
    db.execute("CREATE DOMAIN triple AS INTEGER ARRAY[3] CHECK (CARDINALITY(VALUE) >= 1)")
    db.execute("CREATE TABLE dt (x triple)")
    db.execute("INSERT INTO dt VALUES (ARRAY[1, 2, 3])")
    fails("INSERT INTO dt VALUES (ARRAY[1, 2, 3, 4])", "2202F")
    fails("INSERT INTO dt VALUES (ARRAY[])", "23514")
    fails("SELECT CAST(ARRAY[1, 2, 3, 4] AS triple)", "2202F")
    same("SELECT CAST(ARRAY[4] AS triple), ARRAY_MAX_CARDINALITY(x) FROM dt", [([4], 3)])
    same("SELECT domain_name, data_type FROM information_schema.domains WHERE domain_name = 'triple'",
         [("triple", "ARRAY")])
    same("SELECT object_type, data_type, maximum_cardinality FROM information_schema.element_types "
         "WHERE object_name = 'triple'", [("DOMAIN", "integer", 3)])
    # The element's length belongs to element_types, not to the collection.
    db.execute("CREATE DOMAIN words AS VARCHAR(4) ARRAY")
    same("SELECT data_type, character_maximum_length FROM information_schema.domains WHERE domain_name = 'words'",
         [("ARRAY", None)])
    same("SELECT data_type, character_maximum_length FROM information_schema.element_types "
         "WHERE object_name = 'words'", [("character varying", 4)])

    # Functions take and return collections.
    db.execute("CREATE FUNCTION firsts(x INTEGER ARRAY) RETURNS INTEGER RETURN x[1]")
    db.execute("CREATE FUNCTION pair(x INTEGER) RETURNS INTEGER ARRAY RETURN ARRAY[x, x]")
    db.execute("CREATE FUNCTION total(x INTEGER MULTISET) RETURNS INTEGER RETURN (SELECT SUM(e) FROM UNNEST(x) AS u(e))")
    same("SELECT firsts(ARRAY[7, 8]), pair(4), CARDINALITY(pair(4)), total(MULTISET[1, 2, 3])", [(7, [4, 4], 2, 6)])
    same("SELECT data_type FROM information_schema.routines WHERE routine_name = 'pair'", [("ARRAY",)])
    same("SELECT data_type FROM information_schema.parameters WHERE specific_name = 'total'", [("MULTISET",)])
    db.execute("CREATE FUNCTION firstword(x VARCHAR(4) ARRAY) RETURNS VARCHAR(4) RETURN x[1]")
    same("SELECT data_type, character_maximum_length FROM information_schema.parameters "
         "WHERE specific_name = 'firstword'", [("ARRAY", None)])
    same("SELECT data_type, character_maximum_length, firstword(ARRAY['abcd']) FROM information_schema.routines "
         "WHERE routine_name = 'firstword'", [("character varying", 4, "abcd")])

    # Keys, indexes and grouping compare collections as values; multisets
    # ignore their elements' order, NULL elements are not distinct.
    db.execute("CREATE TABLE w (a INTEGER ARRAY PRIMARY KEY)")
    db.execute("INSERT INTO w VALUES (ARRAY[1, 2]), (ARRAY[1]), (ARRAY[1, NULL]), (ARRAY[])")
    fails("INSERT INTO w VALUES (ARRAY[1, 2])", "23505")
    fails("INSERT INTO w VALUES (ARRAY[1, NULL])", "23505")
    same("SELECT a FROM w ORDER BY a", [([],), ([1],), ([1, None],), ([1, 2],)])
    same("SELECT a FROM w ORDER BY a DESC", [([1, 2],), ([1, None],), ([1],), ([],)])
    same("SELECT a FROM w WHERE a = ARRAY[1]", [([1],)])
    db.execute("CREATE TABLE w2 (k INTEGER, s VARCHAR(3) MULTISET UNIQUE)")
    fails("INSERT INTO w2 VALUES (1, MULTISET['a', 'b']), (2, MULTISET['b', 'a'])", "23505")
    db.execute("INSERT INTO w2 VALUES (1, MULTISET['a', 'b']), (2, MULTISET['b']), (3, NULL), (4, NULL)")
    db.execute("CREATE INDEX w2s ON w2 (s)")
    same("SELECT k FROM w2 WHERE s = MULTISET['b', 'a']", [(1,)])
    same("SELECT s FROM w2 UNION SELECT MULTISET['b'] ORDER BY 1", [(None,), (["a", "b"],), (["b"],)])
    same("SELECT s FROM w2 INTERSECT SELECT MULTISET['b']", [(["b"],)])
    same("SELECT s FROM w2 EXCEPT SELECT MULTISET['b'] ORDER BY 1", [(None,), (["a", "b"],)])
    same("SELECT COUNT(DISTINCT s), COUNT(s) FROM w2", [(2, 2)])

    # Python lists bind as arrays and Counters as multisets.
    same("SELECT ?, ?, ?, ?", [([1, None, 3], ["x", None, "é"], [], [None])],
         args=([1, None, 3], ["x", None, "é"], [], [None]))
    same("SELECT ?, ?, ?", [([1, 2 ** 40], [1.0, 2.5], [b"x", None])], args=([1, 2 ** 40], [1, 2.5], [b"x", None]))
    same("SELECT ?, CARDINALITY(?)", [([None, 1, 1, 3], 0)], args=(Counter([3, 1, 1, None]), Counter()))
    same("SELECT ? MULTISET UNION ALL ?", [(["a", "b", "b"],)], args=(Counter("b"), Counter("ab")))
    same("SELECT ?", [([decimal.Decimal("1.5"), None],)], args=([decimal.Decimal("1.5"), None],))
    same("SELECT ?", [([True, False],)], args=([True, False],))
    for bad in ([[1]], [1, "x"], [object()]):
        try:
            db.execute("SELECT ?", (bad,))
        except TypeError:
            checks += 1
        else:
            raise AssertionError(bad)
    # One cached statement rebinds elements of another type.
    for value, expected in (([1, 2], [1, 2]), (["a"], ["a"]), ([], []), ([None], [None]), ([2.5], [2.5])):
        same("SELECT ? AS value", [(expected,)], args=(value,))

    # Collections survive the live log, snapshots and the paged reader,
    # with their declared maximums and element types.
    live = os.path.join(folder, "rules-live")
    saved = dsadb.connect(live=live)
    saved.execute("CREATE DOMAIN pairs AS VARCHAR(2) ARRAY[2]")
    saved.execute("CREATE TABLE p (k INTEGER PRIMARY KEY, x pairs, d DECIMAL(4, 1) MULTISET, "
                  "t TIMESTAMP ARRAY, i INTERVAL DAY TO SECOND ARRAY, f DOUBLE PRECISION MULTISET, z BOOLEAN ARRAY)")
    saved.execute("INSERT INTO p VALUES (1, ARRAY['ab', NULL], MULTISET[1.5, NULL, 1.5], "
                  "ARRAY[TIMESTAMP '2024-01-02 03:04:05.25'], ARRAY[INTERVAL '1 02:03:04' DAY TO SECOND], "
                  "MULTISET[-0.0, 2.5e0], ARRAY[TRUE, NULL])")
    saved.execute("INSERT INTO p (k) VALUES (2)")
    snap = os.path.join(folder, "rules.snap")
    saved.save(snap)
    expected = saved.execute("SELECT * FROM p ORDER BY k")
    saved.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        assert opened.execute("SELECT * FROM p ORDER BY k") == expected
        assert opened.execute("SELECT ARRAY_MAX_CARDINALITY(x) FROM p WHERE k = 1") == [(2,)]
        assert opened.execute("SELECT data_type, maximum_cardinality FROM information_schema.element_types "
                              "WHERE object_name = 'pairs'") == [("character varying", 2)]
        opened.integrity_check()
        opened.close()
        checks += 3
    reopened = dsadb.connect(live=live)
    expect_error(reopened, "INSERT INTO p (k, x) VALUES (3, ARRAY['a', 'b', 'c'])", "2202F")
    expect_error(reopened, "INSERT INTO p (k, d) VALUES (3, MULTISET[1000])", "22003")
    expect_error(reopened, "INSERT INTO p (k, x) VALUES (3, ARRAY['abc'])", "22001")
    reopened.execute("UPDATE p SET x[2] = 'cd' WHERE k = 1")
    # ALTER TABLE declares maximums the log keeps too.
    reopened.execute("ALTER TABLE p ADD COLUMN y INTEGER ARRAY[2]")
    reopened.execute("ALTER TABLE p ALTER COLUMN z SET DATA TYPE VARCHAR(5) ARRAY[3]")
    expect_error(reopened, "ALTER TABLE p ALTER COLUMN z SET DATA TYPE BOOLEAN ARRAY[1]", "2202F")
    expect_error(reopened, "ALTER TABLE p ALTER COLUMN z SET DATA TYPE INTEGER", "42804")
    reopened.close()
    reopened = dsadb.connect(live=live)
    assert reopened.execute("SELECT x, z, ARRAY_MAX_CARDINALITY(y), ARRAY_MAX_CARDINALITY(z) FROM p WHERE k = 1") == [
        (["ab", "cd"], ["TRUE", None], 2, 3)]
    expect_error(reopened, "UPDATE p SET y = ARRAY[1, 2, 3]", "2202F")
    reopened.close()
    checks += 7

    # A stored collection that does not decode is a corrupt snapshot, even
    # when its page checksum is right.
    plain = dsadb.connect()
    plain.execute("CREATE TABLE e (a INTEGER ARRAY)")
    plain.execute("INSERT INTO e VALUES (ARRAY[123456789])")
    snap = os.path.join(folder, "broken.snap")
    plain.save(snap)
    plain.close()
    data = bytearray(open(snap, "rb").read())
    payload = struct.pack("<IB", 1, 1) + struct.pack("<q", 123456789)
    at = data.find(payload)
    assert at > 0
    data[at] = 2
    page = at - at % 4096
    data[page + 4092:page + 4096] = struct.pack("<I", zlib.crc32(bytes(data[page:page + 4092])))
    open(snap, "wb").write(bytes(data))
    for opener in (lambda: dsadb.connect(load=snap), lambda: dsadb.connect(snapshot=snap).execute("SELECT * FROM e")):
        try:
            opener()
        except dsadb.Error as error:
            assert "CORRUPT" in str(error).upper(), str(error)
            checks += 1
        else:
            raise AssertionError("a corrupt collection loaded")
    db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "9601")))
    with tempfile.TemporaryDirectory() as folder:
        statements, queries, errors, reopened = workload(rng, int(os.environ.get("DSADB_ROUNDS", "200")), folder)
        checks = rules(folder)
    print("collections: %d statements and %d queries over the model, %d expected errors, "
          "%d reopened databases, %d rule checks" % (statements, queries, errors, reopened, checks))


if __name__ == "__main__":
    main()
