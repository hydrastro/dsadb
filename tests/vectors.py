"""Vectors as pgvector has them: VECTOR(n) columns (DOUBLE PRECISION
ARRAY[n]) taking '[1, 2, 3]' strings, arrays and Python lists; <-> (L2
distance), <=> (cosine distance), <#> (negative inner product) and <+>
(L1 distance), L2_DISTANCE, COSINE_DISTANCE, INNER_PRODUCT, L1_DISTANCE,
VECTOR_DIMS, VECTOR_NORM and L2_NORMALIZE, nearest-neighbour queries
(ORDER BY distance LIMIT k), and HNSW and IVFFlat index definitions.
Random vectors are compared with Python's math; then the rules (NULLs,
dimensions, MySQL's <=> between other operands)."""
import glob
import importlib.util
import math
import os
import random
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 60

checks = 0
compared = 0


def close(a, b):
    if a is None or b is None:
        return a is None and b is None
    return abs(a - b) <= 1e-9 * max(1.0, abs(a), abs(b))


def l2(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def cosine(a, b):
    na, nb = math.sqrt(sum(x * x for x in a)), math.sqrt(sum(y * y for y in b))
    if na == 0 or nb == 0:
        return None
    return min(2.0, max(0.0, 1 - sum(x * y for x, y in zip(a, b)) / (na * nb)))


def inner(a, b):
    return sum(x * y for x, y in zip(a, b))


def l1(a, b):
    return sum(abs(x - y) for x, y in zip(a, b))


def text(v):
    return "[" + ", ".join(repr(float(x)) for x in v) + "]"


def check_round(seed):
    global checks, compared
    rng = random.Random(seed)
    dim = rng.choice([1, 2, 3, 8, 33])
    db = dsadb.connect()
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, e VECTOR(%d))" % dim)
    if rng.random() < 0.5:
        db.execute("CREATE INDEX ON items USING %s (e %s)" % (rng.choice(["hnsw", "ivfflat"]),
                                                              rng.choice(["vector_l2_ops", "vector_cosine_ops",
                                                                          "vector_ip_ops"])))
    vectors = {}
    for i in range(rng.randint(1, 40)):
        v = None if rng.random() < 0.1 else [rng.choice([0, rng.uniform(-10, 10), rng.randint(-3, 3)])
                                              for _ in range(dim)]
        vectors[i] = v
        form = rng.randint(0, 2)
        if v is None:
            db.execute("INSERT INTO items VALUES (?, NULL)", (i,))
        elif form == 0:
            db.execute("INSERT INTO items VALUES (?, ?)", (i, v))
        elif form == 1:
            db.execute("INSERT INTO items VALUES (?, ?)", (i, text(v)))
        else:
            db.execute("INSERT INTO items VALUES (%d, '%s')" % (i, text(v)))
    q = [rng.uniform(-10, 10) for _ in range(dim)]
    got = db.execute("SELECT id, e <-> ?, e <=> ?, e <#> ?, e <+> ?, L2_DISTANCE(e, ?), COSINE_DISTANCE(e, ?), "
                     "INNER_PRODUCT(e, ?), L1_DISTANCE(e, ?), VECTOR_DIMS(e), VECTOR_NORM(e) FROM items ORDER BY id",
                     (q,) * 8)
    for row in got:
        v = vectors[row[0]]
        if v is None:
            assert all(x is None for x in row[1:]), row
            continue
        want = (l2(v, q), cosine(v, q), -inner(v, q), l1(v, q), l2(v, q), cosine(v, q), inner(v, q), l1(v, q))
        for g, w in zip(row[1:9], want):
            assert close(g, w), (row, want)
        assert row[9] == dim and close(row[10], math.sqrt(sum(x * x for x in v))), row
        compared += 1
    checks += 1
    # Nearest neighbours: ORDER BY distance LIMIT k (NULLs, lowest, first).
    k = rng.randint(1, 5)
    for op, f in (("<->", l2), ("<+>", l1), ("<#>", lambda a, b: -inner(a, b))):
        literal = text(q)
        got = [r[0] for r in db.execute("SELECT id FROM items WHERE e IS NOT NULL ORDER BY e %s '%s', id LIMIT %d"
                                        % (op, literal, k))]
        ranked = sorted((i for i in vectors if vectors[i] is not None), key=lambda i: (f(vectors[i], q), i))
        # Ties within rounding may order either way: compare the distances.
        assert [round(f(vectors[i], q), 6) for i in got] == [round(f(vectors[i], q), 6) for i in ranked[:k]], (op, got)
        checks += 1
    # L2_NORMALIZE gives a unit vector in the same direction.
    for i, v in vectors.items():
        if v is None or not any(v):
            continue
        unit = db.execute("SELECT L2_NORMALIZE(e) FROM items WHERE id = ?", (i,))[0][0]
        norm = math.sqrt(sum(x * x for x in v))
        assert all(close(a, b / norm) for a, b in zip(unit, v)), (unit, v)
        checks += 1
        break


def rules():
    global checks
    db = dsadb.connect()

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

    db.execute("CREATE TABLE v (id INTEGER PRIMARY KEY, e VECTOR(3))")
    db.execute("INSERT INTO v VALUES (1, '[1,2,3]'), (2, '{4, 5, 6}'), (3, ARRAY[1, 1, 1]), (4, NULL)")
    same("SELECT e FROM v ORDER BY id", [([1.0, 2.0, 3.0],), ([4.0, 5.0, 6.0],), ([1.0, 1.0, 1.0],), (None,)])
    same("SELECT L2_DISTANCE(ARRAY[0, 0], ARRAY[3, 4]), COSINE_DISTANCE(ARRAY[1, 0], ARRAY[0, 1]), "
         "INNER_PRODUCT(ARRAY[1, 2], ARRAY[3, 4]), L1_DISTANCE(ARRAY[1, 2], ARRAY[3, 5])", [(5.0, 1.0, 11.0, 5.0)])
    same("SELECT ARRAY[3, 4] <-> '[0, 0]', '[0, 0]' <+> ARRAY[3, 4]", [(5.0, 7.0)])
    same("SELECT VECTOR_DIMS(e), VECTOR_NORM(e) FROM v WHERE id = 3", [(3, math.sqrt(3))])
    same("SELECT id FROM v WHERE e <-> '[1, 2, 3]' < 1", [(1,)])
    same("SELECT id FROM v ORDER BY e <-> '[4, 5, 6]' LIMIT 2", [(4,), (2,)])
    same("SELECT ARRAY[0, 0] <=> ARRAY[1, 1]", [(None,)])
    same("UPDATE v SET e = '[9, 9, 9]' WHERE id = 4 RETURNING e", [([9.0, 9.0, 9.0],)])
    # MySQL's NULL-safe equality between operands that are no arrays.
    same("SELECT 1 <=> 1, 1 <=> NULL, NULL <=> NULL, 'a' <=> 'b'", [(True, False, True, False)])
    # Precedence: below + and -, above comparisons.
    same("SELECT ARRAY[0] <-> ARRAY[1 + 2] < 4", [(True,)])
    fails("SELECT ARRAY[1, 2] <-> ARRAY[1, 2, 3]", "22000")
    fails("SELECT ARRAY[1, NULL] <-> ARRAY[1, 2]", "22004")
    fails("SELECT ARRAY['a'] <-> ARRAY['b']", "42804")
    fails("INSERT INTO v VALUES (5, '[1, 2, 3, 4]')", "2202F")
    fails("INSERT INTO v VALUES (5, 'not a vector')", "22P02")
    fails("SELECT e <-> 'oops' FROM v", "22P02")
    fails("CREATE TABLE w (e VECTOR(0))", "22003")
    fails("CREATE TABLE w (e VECTOR(16001))", "22003")
    for sql in ["CREATE INDEX i1 ON v USING hnsw (e vector_l2_ops)",
                "CREATE INDEX i2 ON v USING ivfflat (e vector_cosine_ops) WITH (lists = 100)",
                "CREATE INDEX i3 ON v USING hnsw (e vector_ip_ops) WITH (m = 16, ef_construction = 64)"]:
        same(sql, [])
    same("DROP INDEX i1", [])
    same("SELECT id FROM v ORDER BY e <=> '[1, 1, 1]', id LIMIT 1", [(3,)])


def extreme_metrics():
    # Keep both the packed DOUBLE-array path and the converted text path
    # honest at magnitudes where a naive sum of squares returns zero/inf.
    global checks
    db = dsadb.connect()
    tiniest = math.ldexp(1.0, sys.float_info.min_exp - sys.float_info.mant_dig)
    largest = sys.float_info.max

    def nearly(actual, expected):
        global checks
        assert actual is not None, expected
        assert math.isclose(actual, expected, rel_tol=2e-15, abs_tol=0.0), (actual, expected)
        checks += 1

    for a in ([3e200, 4e200], [3e-200, 4e-200], [tiniest, 0.0],
              [largest, 0.0], [1.0, 3e-200]):

        cardinality = len(a)
        zero = [0.0] * cardinality
        want = math.hypot(*a)
        for operand in (a, text(a)):
            distance, norm, normalized = db.execute(
                "SELECT L2_DISTANCE(?, ?), VECTOR_NORM(?), L2_NORMALIZE(?)",
                (operand, zero, operand, operand))[0]
            nearly(distance, want)
            nearly(norm, want)
            for x, y in zip(normalized, a):
                nearly(x, y / want)

    for a, b, expected in (([3e200, 4e200], [3e-200, 4e-200], 0.0),
                           ([3e200, 4e200], [-3e-200, -4e-200], 2.0),
                           ([largest, largest], [-largest, largest], 1.0),
                           ([tiniest, 0.0], [0.0, tiniest], 1.0)):
        function, operator = db.execute("SELECT COSINE_DISTANCE(?, ?), ? <=> ?",
                                        (text(a), text(b), a, b))[0]
        # Cosine distance near zero can differ by one rounding step.
        assert math.isclose(function, expected, rel_tol=2e-15, abs_tol=1e-15), function
        assert math.isclose(operator, expected, rel_tol=2e-15, abs_tol=1e-15), operator
        checks += 2

    unit = db.execute("SELECT L2_NORMALIZE(?)", ([largest, largest],))[0][0]
    for x in unit:
        nearly(x, 1.0 / math.sqrt(2.0))
    assert db.execute("SELECT L2_NORMALIZE(?), COSINE_DISTANCE(?, ?)",
                      (text([0, 0]), text([0, 0]), text([largest, 0]))) == [([0.0, 0.0], None)]
    checks += 1

    for sql, args, state in (
        ("SELECT VECTOR_NORM(?)", ([largest, largest],), "22003"),
        ("SELECT ? <-> ?", ([largest], [-largest]), "22003"),
        ("SELECT L2_DISTANCE(?, ?)", ('[1e309]', '[0]'), "22P02"),
    ):
        try:
            db.execute(sql, args)
        except dsadb.Error as error:
            assert error.sqlstate == state, (sql, error.sqlstate, str(error))
            checks += 1
        else:
            raise AssertionError("no error: " + sql)

    db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, e VECTOR(2))")
    db.executemany("INSERT INTO t VALUES (?, ?)",
                   [(1, [3e-200, 4e-200]), (2, [1e-200, 1e-200]), (3, [1e-200, 0.0])])
    nearest = "SELECT id FROM t ORDER BY e <-> ?, id LIMIT 2"
    assert db.execute(nearest, ([0.0, 0.0],)) == [(3,), (2,)]
    db.execute("CREATE INDEX t_v ON t USING HNSW (e vector_l2_ops)")
    assert db.execute(nearest, ([0.0, 0.0],)) == [(3,), (2,)]
    checks += 2
    db.close()


def main():
    rules()
    extreme_metrics()
    for seed in range(ROUNDS):
        check_round(seed)
    print("vectors: %d distances compared with Python, %d checks" % (compared, checks))


main()
