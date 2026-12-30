#!/usr/bin/env python3
"""MERGE against a model built on sqlite3, which has no MERGE.

SQLite evaluates the same `source LEFT JOIN target ON condition` query
with every WHEN condition and SET/VALUES expression as a column. Python
then picks the first WHEN clause whose condition holds for each row,
raises a cardinality violation when one target row would change twice,
and applies deletes, updates and inserts. The constraints (PRIMARY KEY,
UNIQUE, NOT NULL, CHECK) are checked on the final table, which matches
this engine's statement-level checks. Both sides must succeed or fail
together and leave the same table."""
import random
import sqlite3
import sys

from windows import Engine

TARGET = ("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER CHECK (a IS NULL OR a < 1000), "
          "b TEXT UNIQUE, c INTEGER NOT NULL DEFAULT 7)")
SOURCE = "CREATE TABLE s(id INTEGER, a INTEGER, b TEXT)"
COLUMNS = ["id", "a", "b", "c"]


def text(rng):
    return "NULL" if rng.random() < 0.2 else "'%s'" % rng.choice("vwxyz")


def number(rng, high=30):
    return "NULL" if rng.random() < 0.15 else str(rng.randint(0, high))


def condition(rng, matched):
    if matched:
        return rng.choice(["s.a > %d" % rng.randint(0, 30), "t.a < s.a", "s.b IS NULL", "t.b = 'x'",
                           "s.a % 2 = 0", "t.c = 7", "t.a IS NULL OR s.a > 10", "t.b = s.b"])
    return rng.choice(["s.a > %d" % rng.randint(0, 30), "s.b IS NOT NULL", "s.a % 3 = 1",
                       "s.id > 4", "s.a IS NULL"])


def clause(rng, matched):
    """Return (WHEN text, model description)."""
    cond = condition(rng, matched) if rng.random() < 0.5 else None
    head = "WHEN %s" % ("MATCHED" if matched else "NOT MATCHED")
    if cond:
        head += " AND " + cond
    roll = rng.random()
    if roll < 0.12:
        return head + " THEN DO NOTHING", (cond, "nothing", [], [])
    if matched:
        if roll < 0.35:
            return head + " THEN DELETE", (cond, "delete", [], [])
        choices = [("a", "s.a"), ("a", "t.a + COALESCE(s.a, 1)"), ("b", "s.b"), ("b", "t.b || 'q'"),
                   ("c", "COALESCE(s.a, t.c)"), ("c", "s.a"), ("a", "s.a * 60"), ("id", "t.id + 100"),
                   ("b", "CASE WHEN s.a > 10 THEN 'z' ELSE t.b END"), ("a", "NULL")]
        picked = {}
        for _ in range(rng.randint(1, 3)):
            name, expr = rng.choice(choices)
            picked[name] = expr
        names = list(picked)
        exprs = [picked[n] for n in names]
        sets = ", ".join("%s = %s" % (n, e) for n, e in zip(names, exprs))
        return head + " THEN UPDATE SET " + sets, (cond, "update", names, exprs)
    shapes = [
        (None, ["s.id + 100", "s.a", "s.b", "1"]),
        (None, ["s.id * 10 + 3", "s.a", "'n'", "COALESCE(s.a, 0)"]),
        (["id", "a"], ["s.id + 200", "s.a"]),
        (["b", "id", "c"], ["s.b", "s.id + 300", "s.a"]),
        (["id", "b"], ["s.id", "s.b"]),
        (["id", "a"], ["s.id + 400", "s.a * 60"]),
    ]
    names, exprs = rng.choice(shapes)
    columns = "" if names is None else " (%s)" % ", ".join(names)
    text_ = "%s THEN INSERT%s VALUES (%s)" % (head, columns, ", ".join(exprs))
    return text_, (cond, "insert", names or COLUMNS, exprs)


def statement(rng):
    on = rng.choice(["t.id = s.id", "t.id = s.id", "t.id = s.id AND s.a > 5", "t.a = s.a",
                     "t.id = s.id + 1", "t.b = s.b"])
    clauses = []
    for _ in range(rng.randint(1, 4)):
        clauses.append(clause(rng, rng.random() < 0.6))
    source = "s"
    if rng.random() < 0.25:
        source = "(SELECT id, a, b FROM s WHERE id > 1) AS s"
    alias = rng.choice(["t", "t AS t", "t t"])
    sql = "MERGE INTO %s USING %s ON %s %s" % (alias, source, on, " ".join(c[0] for c in clauses))
    model_source = "s" if source == "s" else "(SELECT id, a, b FROM s WHERE id > 1) AS s"
    return sql, on, model_source, [c[1] for c in clauses], clauses


def model(oracle, on, source, clauses, matched_flags):
    """Return the final rows, or None when the statement must fail."""
    columns = ["t.rowid"]
    for (cond, _, _, exprs) in clauses:
        columns.append(cond if cond else "1")
        columns.extend(exprs if exprs else [])
    query = "SELECT %s FROM %s LEFT JOIN t ON %s" % (", ".join(columns), source, on)
    rows = oracle.execute(query).fetchall()
    table = {r[0]: list(r[1:]) for r in oracle.execute("SELECT rowid, id, a, b, c FROM t")}
    touched, deletes, updates, inserts = set(), set(), {}, []
    for row in rows:
        rid = row[0]
        offset = 1
        chosen = None
        for (cond, action, names, exprs), matched in zip(clauses, matched_flags):
            value = row[offset]
            values = row[offset + 1: offset + 1 + len(exprs)]
            offset += 1 + len(exprs)
            if chosen is None and matched == (rid is not None) and value:
                chosen = (action, names, values)
        if chosen is None or chosen[0] == "nothing":
            continue
        action, names, values = chosen
        if action == "insert":
            new = {"id": None, "a": None, "b": None, "c": 7}
            new.update(zip(names, values))
            inserts.append([new[n] for n in COLUMNS])
            continue
        if rid in touched:
            return None
        touched.add(rid)
        if action == "delete":
            deletes.add(rid)
        else:
            new = dict(zip(COLUMNS, table[rid]))
            new.update(zip(names, values))
            updates[rid] = [new[n] for n in COLUMNS]
    final = [updates.get(rid, row) for rid, row in table.items() if rid not in deletes] + inserts
    ids, texts = set(), set()
    for row in final:
        rid, a, b, c = row
        if rid is None or rid in ids or c is None or (a is not None and a >= 1000):
            return None
        ids.add(rid)
        if b is not None:
            if b in texts:
                return None
            texts.add(b)
    return sorted(tuple(r) for r in final)


def defaults(path):
    """DEFAULT in MERGE values: the column's default, a generated value or
    the next identity value, also where only DEFAULT may be written."""
    engine = Engine(path)
    cases = [
        ("CREATE TABLE d (id INTEGER GENERATED ALWAYS AS IDENTITY, a INT, b INT DEFAULT 5, "
         "c INT GENERATED ALWAYS AS (a * 10) NOT NULL, at TIMESTAMP DEFAULT CURRENT_TIMESTAMP)", []),
        ("CREATE TABLE src (a INT)", []),
        ("INSERT INTO src VALUES (7), (2)", []),
        ("MERGE INTO d USING src ON d.a = src.a WHEN NOT MATCHED THEN INSERT (id, a, b, c) "
         "VALUES (DEFAULT, src.a, DEFAULT, DEFAULT)", []),
        ("SELECT id, a, b, c, at IS NOT NULL FROM d ORDER BY a", [(2, 2, 5, 20, True), (1, 7, 5, 70, True)]),
        ("UPDATE d SET b = 1", []),
        ("MERGE INTO d USING src ON d.a = src.a WHEN MATCHED AND src.a = 7 THEN UPDATE SET b = DEFAULT, c = DEFAULT "
         "WHEN MATCHED THEN UPDATE SET id = DEFAULT", []),
        ("SELECT id, a, b, c FROM d ORDER BY a", [(3, 2, 1, 20), (1, 7, 5, 70)]),
        ("MERGE INTO d USING src ON d.a = src.a + 1 WHEN NOT MATCHED THEN "
         "INSERT VALUES (DEFAULT, src.a + 1, DEFAULT, DEFAULT, DEFAULT)", []),
        ("SELECT id, a, b, c FROM d ORDER BY id", [(1, 7, 5, 70), (3, 2, 1, 20), (4, 8, 5, 80), (5, 3, 5, 30)]),
        ("MERGE INTO d USING src ON d.a = src.a WHEN MATCHED THEN UPDATE SET id = 5",
         "a GENERATED ALWAYS identity column takes only DEFAULT"),
        ("MERGE INTO d USING src ON d.a = src.a WHEN MATCHED THEN UPDATE SET c = 5",
         "a generated column takes only DEFAULT"),
        ("MERGE INTO d USING src ON d.a = src.a WHEN NOT MATCHED THEN INSERT VALUES "
         "(DEFAULT, src.a, DEFAULT, DEFAULT, DEFAULT, DEFAULT)", "VALUES width does not match target columns"),
        # Fewer values than columns go to the first, as PostgreSQL has it.
        ("MERGE INTO d USING src ON d.a = src.a + 2 WHEN NOT MATCHED THEN INSERT VALUES (DEFAULT, src.a + 2)", []),
        ("SELECT a, b, c, at IS NOT NULL FROM d WHERE a IN (4, 9) ORDER BY a", [(4, 5, 40, True), (9, 5, 90, True)]),
        ("CREATE TABLE f (a INT, b INT DEFAULT 5, c INT GENERATED ALWAYS AS (a + 1) STORED, d TEXT)", []),
        ("INSERT INTO f VALUES (1)", []),
        ("INSERT INTO f VALUES (2, 3)", []),
        ("INSERT INTO f SELECT 4", []),
        ("SELECT a, b, c, d FROM f ORDER BY a", [(1, 5, 2, None), (2, 3, 3, None), (4, 5, 5, None)]),
        ("INSERT INTO f VALUES (1, 2, 3)", "a generated column takes only DEFAULT"),
        ("INSERT INTO f VALUES (1, 2, DEFAULT, 'x', 5)", "VALUES width does not match target columns"),
        ("CREATE TABLE n (a INT, b INT NOT NULL)", []),
        ("MERGE INTO n USING src ON n.a = src.a WHEN NOT MATCHED THEN INSERT VALUES (src.a, DEFAULT)",
         "violates not-null constraint"),
        ("MERGE INTO n USING src ON n.a = src.a WHEN NOT MATCHED THEN INSERT VALUES (src.a, DEFAULT + 1)",
         "expected"),
    ]
    for sql, expected in cases:
        got = engine.run(sql)
        if isinstance(expected, str):
            assert isinstance(got, tuple) and expected in got[2], (sql, got)
        else:
            assert got == expected, (sql, got, expected)
    return len(cases)


def main(path):
    rng = random.Random(20261210)
    engine = Engine(path)
    accepted = rejected = 0
    for round_ in range(150):
        oracle = sqlite3.connect(":memory:")
        engine.run("DROP TABLE IF EXISTS t")
        engine.run("DROP TABLE IF EXISTS s")
        for sql in (TARGET, SOURCE):
            assert engine.run(sql) == [], sql
            oracle.execute(sql)
        used = set()
        for _ in range(rng.randint(0, 8)):
            key = rng.randint(1, 12)
            if key in used:
                continue
            used.add(key)
            sql = "INSERT INTO t VALUES (%d, %s, %s, %s)" % (key, number(rng), text(rng), rng.randint(0, 9))
            if engine.run(sql) == []:
                oracle.execute(sql)
        for _ in range(rng.randint(0, 8)):
            sql = "INSERT INTO s VALUES (%s, %s, %s)" % (rng.randint(1, 12), number(rng), text(rng))
            assert engine.run(sql) == [], sql
            oracle.execute(sql)
        for _ in range(12):
            sql, on, source, clauses, raw = statement(rng)
            flags = [c[0].startswith("WHEN MATCHED") for c in raw]
            expected = model(oracle, on, source, clauses, flags)
            actual = engine.run(sql)
            failed = isinstance(actual, tuple) and actual[0] == "error"
            if expected is None:
                assert failed, (sql, actual)
                rejected += 1
            else:
                assert not failed, (sql, actual, expected)
                accepted += 1
                oracle.execute("DELETE FROM t")
                oracle.executemany("INSERT INTO t VALUES (?, ?, ?, ?)", expected)
            mine = engine.run("SELECT id, a, b, c FROM t ORDER BY id")
            theirs = oracle.execute("SELECT id, a, b, c FROM t ORDER BY id").fetchall()
            assert mine == theirs, (sql, mine, theirs)
    print("MERGE checks passed: %d accepted, %d rejected; %d DEFAULT cases" % (accepted, rejected, defaults(path)))


if __name__ == "__main__":
    main(sys.argv[1])
