"""PostgreSQL's array operators @>, <@ and && through an index of the
elements (a GIN index over arrays): the rows a scan finds, either way
round, with literals, array text and parameters, as rows are written
between the queries."""
import importlib.util
import os
import random
import sys

CHECKS = [0]


def check(ok, context):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(context)


def holds(a, b):
    """a @> b: NULL for a NULL array, else every element of b equals one
    of a's (a NULL equals none)."""
    if a is None or b is None:
        return None
    present = [x for x in a if x is not None]
    return all(x is not None and x in present for x in b)


def overlaps(a, b):
    if a is None or b is None:
        return None
    return any(x is not None and x in b for x in a)


def text_literal(values):
    return "'{%s}'" % ",".join("NULL" if v is None else str(v) for v in values)


def array_literal(values, kind):
    if not values:
        return "ARRAY[]::%s[]" % kind
    cells = ["NULL" if v is None else ("'%s'" % v if kind == "TEXT" else repr(v)) for v in values]
    if all(v is None for v in values):
        return "ARRAY[%s]::%s[]" % (", ".join(cells), kind)
    return "ARRAY[%s]" % ", ".join(cells)


def words(rng):
    if rng.random() < 0.06:
        return None
    return [None if rng.random() < 0.08 else rng.choice("abcdefgh") for _ in range(rng.randrange(0, 6))]


def numbers(rng):
    if rng.random() < 0.06:
        return None
    return [None if rng.random() < 0.08 else rng.randrange(1, 9) for _ in range(rng.randrange(0, 5))]


def probe(rng, rows, column, make):
    """Elements from a row, or made up; numbers sometimes as decimals."""
    source = [r[column] for r in rows.values() if r[column]]
    if source and rng.random() < 0.7:
        pick = rng.choice(source)
        values = rng.sample(pick, rng.randint(0, len(pick)))
        if rng.random() < 0.3:
            values += make(rng) or []
    else:
        values = make(rng) or []
    if column == 2 and rng.random() < 0.3:
        values = [None if v is None else float(v) for v in values]
    return values


def main():
    spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    rng = random.Random(int(os.environ.get("ARRAY_INDEX_SEED", "20261228")))
    db = dsadb.connect()
    db.execute("CREATE TABLE x (id INTEGER PRIMARY KEY, t TEXT[], n INTEGER[])")
    rows = {}
    for i in range(1, 301):
        rows[i] = (i, words(rng), numbers(rng))
        db.execute("INSERT INTO x VALUES (?, ?, ?)", (i, rows[i][1], rows[i][2]))
    db.execute("CREATE INDEX xt ON x USING GIN (t)")
    db.execute("CREATE INDEX xn ON x (n)")
    next_id = 301
    queries = 0
    for round_ in range(600):
        k = rng.random()
        if k < 0.15:
            rows[next_id] = (next_id, words(rng), numbers(rng))
            db.execute("INSERT INTO x VALUES (?, ?, ?)", (next_id, rows[next_id][1], rows[next_id][2]))
            next_id += 1
        elif k < 0.3 and rows:
            i = rng.choice(sorted(rows))
            rows[i] = (i, words(rng), numbers(rng))
            db.execute("UPDATE x SET t = ?, n = ? WHERE id = ?", (rows[i][1], rows[i][2], i))
        elif k < 0.35 and rows:
            i = rng.choice(sorted(rows))
            del rows[i]
            db.execute("DELETE FROM x WHERE id = ?", (i,))
        column = rng.randrange(1, 3)
        name, kind = ("t", "TEXT") if column == 1 else ("n", "INTEGER")
        values = probe(rng, rows, column, words if column == 1 else numbers)
        op = rng.choice(["@>", "<@", "&&", "@>f", "&&f"])
        flipped = rng.random() < 0.4
        form = rng.randrange(3)
        if form == 2 and column == 2 and any(isinstance(v, float) for v in values):
            form = 1
        param = None
        if form == 0:
            other, param = "?", values
        elif form == 1:
            other = array_literal(values, kind)
        else:
            other = text_literal(values)
        if op == "@>f":
            cond = "arraycontains(%s, %s)" % ((other, name) if flipped else (name, other))
            test = (lambda a: holds(values, a)) if flipped else (lambda a: holds(a, values))
        elif op == "&&f":
            cond = "arrayoverlap(%s, %s)" % ((other, name) if flipped else (name, other))
            test = lambda a: overlaps(a, values)
        else:
            cond = "%s %s %s" % ((other, op, name) if flipped else (name, op, other))
            if op == "&&":
                test = lambda a: overlaps(a, values)
            else:
                outer = (op == "@>") != flipped
                test = (lambda a: holds(a, values)) if outer else (lambda a: holds(values, a))
        sql = "SELECT id FROM x WHERE %s ORDER BY id" % cond
        want = sorted(i for i, r in rows.items() if test(r[column]))
        got = [r[0] for r in (db.execute(sql, (param,)) if param is not None else db.execute(sql))]
        check(got == want, (sql, param, len(got), len(want)))
        queries += 1
        if round_ % 40 == 0:
            plan = db.execute("EXPLAIN " + sql, (param,)) if param is not None else db.execute("EXPLAIN " + sql)
            index = "xt" if column == 1 else "xn"
            check("ARRAY SEARCH USING INDEX " + index in plan[0][0], ("the index answers", sql, plan))
            check(db.integrity_check() is None, "integrity")
    built = db.execute("SELECT indexname, inverted_built FROM dsadb_indexes WHERE indexname IN ('xt', 'xn') "
                       "ORDER BY 1")
    check(built == [("xn", True), ("xt", True)], ("built", built))
    db.close()
    print("array index: %d searches through indexes of array elements, as rows change, find what a scan finds"
          % queries)
    print("array index: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
