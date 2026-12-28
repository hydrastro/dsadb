#!/usr/bin/env python3
"""IN lists on one column of a composite UNIQUE key or index, its other
columns equal, and equalities on every column of a key, against sqlite3.

Each round makes a table with a UNIQUE (a, b) constraint, indexes on
(c, b) and (b, c, a), a table with a composite PRIMARY KEY (k, m) and
one with a TEXT PRIMARY KEY (an IN list on it alone), then runs random
writes, in transactions that commit or roll back,
between random queries: equalities on a key's columns but one, which
has an IN list (repeated values, NULLs, a value of another kind), an
= ANY (VALUES ...) list or an = ANY (ARRAY[...]) array, and equalities on
all of a key's columns, some
values computed (CAST(... AS INTEGER), lower(...), || ''), with
other conditions or none (a second equality of a key column among them:
the probe then decides nothing alone), as SELECTs, counts, UPDATEs and
DELETEs. Both engines must give the same rows and changes; EXPLAIN must
show a probe of a key for a good share of them, and the integrity check
must pass. The integer columns are INTEGER or BIGINT,
each round's choice."""
import ctypes as C
import random
import sqlite3
import sys

from windows import Engine

WORDS = ["", "x", "y", "z", "xy", "yz"]


def number(rng, high, null=0.1):
    return "NULL" if rng.random() < null else str(rng.randint(-2, high))


def word(rng, null=0.1):
    return "NULL" if rng.random() < null else "'%s'" % rng.choice(WORDS)


def computed(rng, value, text):
    """The value, or (a quarter of the time) an expression of it that a
    run computes once: what a probe then evaluates before it looks."""
    if rng.random() >= 0.25:
        return value
    if text:
        return rng.choice(["lower(%s)", "(%s || '')", "CAST(%s AS TEXT)", "upper(%s)"]) % value
    return rng.choice(["CAST(%s AS INTEGER)", "(%s + 0)", "abs(%s)"]) % value


def in_list(rng, value):
    """An IN list of one to eight values, some repeated or NULL."""
    items = [value() for _ in range(rng.randint(1, 8))]
    if rng.random() < 0.3:
        items.append(rng.choice(items))
    if rng.random() < 0.15:
        items.append("NULL")
    rng.shuffle(items)
    return "(%s)" % ", ".join(items)


def write(rng):
    roll = rng.random()
    if roll < 0.06:
        return rng.choice(["INSERT INTO w VALUES ('%s', %s)" % (rng.choice(WORDS + ["q", "qq"]), number(rng, 50)),
                           "DELETE FROM w WHERE e IN %s" % in_list(rng, lambda: word(rng, 0)),
                           "UPDATE w SET v = %s WHERE e IN %s" % (number(rng, 50), in_list(rng, lambda: word(rng, 0)))])
    if roll < 0.15:
        rows = ["('%s', %s, %s)" % (rng.choice(WORDS), rng.randint(-2, 9), number(rng, 50))
                for _ in range(rng.randint(1, 4))]
        return "INSERT INTO u VALUES %s" % ", ".join(rows)
    if roll < 0.5:
        rows = ["(%d, %s, %s, %s)" % (rng.randint(1, 150), number(rng, 6), word(rng), number(rng, 9))
                for _ in range(rng.randint(1, 5))]
        return "INSERT INTO t VALUES %s" % ", ".join(rows)
    if roll < 0.75:
        column = rng.choice(["a", "b", "c"])
        new = {"a": number(rng, 6), "b": word(rng), "c": number(rng, 9)}[column]
        where = rng.choice(["id = %d" % rng.randint(1, 150), "a = %s" % number(rng, 6, 0),
                            "c > %s" % number(rng, 9, 0), "id %% 7 = %d" % rng.randint(0, 6)])
        return "UPDATE t SET %s = %s WHERE %s" % (column, new, where)
    if roll < 0.85:
        return "UPDATE u SET v = %s WHERE k = '%s' AND m IN %s" % (number(rng, 50), rng.choice(WORDS),
                                                                  in_list(rng, lambda: str(rng.randint(-2, 9))))
    if roll < 0.92:
        return "DELETE FROM u WHERE m = %d AND k IN %s" % (rng.randint(-2, 9), in_list(rng, lambda: word(rng, 0)))
    return "DELETE FROM t WHERE %s" % rng.choice(["id = %d" % rng.randint(1, 150),
                                                  "a = %s AND b IN %s" % (number(rng, 6, 0),
                                                                          in_list(rng, lambda: word(rng, 0))),
                                                  "id %% 11 = %d" % rng.randint(0, 10)])


def items_of(text):
    """The comma-separated items of a list's text, commas inside
    parentheses or quotes kept."""
    items, depth, quoted, start = [], 0, False, 0
    for i, ch in enumerate(text):
        if ch == "'":
            quoted = not quoted
        elif not quoted and ch == "(":
            depth += 1
        elif not quoted and ch == ")":
            depth -= 1
        elif not quoted and ch == "," and depth == 0:
            items.append(text[start:i].strip())
            start = i + 1
    items.append(text[start:].strip())
    return items


def any_values(term):
    """An IN list's term as x = ANY (VALUES (v), ...)."""
    if " IN (" not in term:
        return term
    column, items = term.split(" IN (", 1)
    return "%s = ANY (VALUES %s)" % (column, ", ".join("(%s)" % item for item in items_of(items[:-1])))


def any_array(term):
    """An IN list's term as x = ANY (ARRAY[v, ...]), the array the list."""
    if " IN (" not in term:
        return term
    column, items = term.split(" IN (", 1)
    return "%s = ANY (ARRAY[%s])" % (column, ", ".join(items_of(items[:-1])))


def query(rng):
    """The SELECT, and the same as sqlite3 reads it (IN lists for the
    = ANY (VALUES ...) ones)."""
    a = lambda: computed(rng, number(rng, 6, 0.03), False)
    b = lambda: computed(rng, word(rng, 0.03), True)
    c = lambda: computed(rng, number(rng, 9, 0.03), False)
    shape = rng.choice(["a=b in", "b=a in", "c=b in", "b=c in", "b=c=a in", "a=c=b in", "k=m in", "m=k in", "e in",
                        "a=b", "k=m", "e=", "id in"])
    if shape == "a=b in":
        terms = ["a = %s" % a(), "b IN %s" % in_list(rng, b)]
    elif shape == "b=a in":
        terms = ["b = %s" % b(), "a IN %s" % in_list(rng, a)]
    elif shape == "c=b in":
        terms = ["c = %s" % c(), "b IN %s" % in_list(rng, b)]
    elif shape == "b=c in":
        terms = ["b = %s" % b(), "c IN %s" % in_list(rng, c)]
    elif shape == "b=c=a in":
        terms = ["b = %s" % b(), "c = %s" % c(), "a IN %s" % in_list(rng, a)]
    elif shape == "a=c=b in":
        terms = ["a = %s" % a(), "c = %s" % c(), "b IN %s" % in_list(rng, b)]
    elif shape == "k=m in":
        terms = ["k = %s" % computed(rng, word(rng, 0), True),
                 "m IN %s" % in_list(rng, lambda: computed(rng, str(rng.randint(-2, 9)), False))]
    elif shape == "m=k in":
        terms = ["m = %s" % computed(rng, str(rng.randint(-2, 9)), False),
                 "k IN %s" % in_list(rng, lambda: computed(rng, word(rng, 0), True))]
    elif shape == "a=b":
        terms = ["a = %s" % a(), "b = %s" % b()]
    elif shape == "id in":
        # The INTEGER primary key's list: a probe of its key map each.
        terms = ["id IN %s" % in_list(rng, lambda: computed(rng, str(rng.randint(-3, 160)), False))]
    elif shape == "k=m":
        terms = ["k = %s" % computed(rng, word(rng, 0), True),
                 "m = %s" % computed(rng, str(rng.randint(-2, 9)), False)]
    elif shape == "e=":
        terms = ["e = %s" % computed(rng, "'%s'" % rng.choice(WORDS + ["q", "qq"]), True)]
    else:
        terms = ["e IN %s" % in_list(rng, lambda: computed(rng, rng.choice(["'%s'" % w for w in WORDS + ["q", "qq"]]),
                                                            True))]
    table = "u" if shape in ("k=m in", "m=k in", "k=m") else "w" if shape in ("e in", "e=") else "t"
    if rng.random() < 0.1:
        # The same key column equal twice: values that agree or not.
        terms.append({"t": "a = %s" % a(), "u": "m = %d" % rng.randint(-2, 9),
                      "w": "e = '%s'" % rng.choice(WORDS)}[table])
    if rng.random() < 0.3:
        terms.append("id %% 3 <> %d" % rng.randint(0, 2) if table == "t" else "v IS NOT NULL")
    if rng.random() < 0.1 and table == "t":
        # A double beside the integers: a key the probe takes or leaves.
        terms.append("a IN (2.5, 3.0, 1)")
    rng.shuffle(terms)
    theirs = " AND ".join(terms)
    roll = rng.random()
    if roll < 0.2:
        # x = ANY (VALUES (v), ...), PostgreSQL's spelling of the list.
        terms = [any_values(term) for term in terms]
    elif roll < 0.4:
        # x = ANY (ARRAY[...]): the array's elements, the list.
        terms = [any_array(term) for term in terms]
    what = rng.choice(["id", "count(*), min(id), max(id)", "id, a, b, c"]) if table == "t" else \
        rng.choice(["k, m, v", "count(*), sum(v)"]) if table == "u" else rng.choice(["e, v", "count(*), sum(v)"])
    return ("SELECT %s FROM %s WHERE %s" % (what, table, " AND ".join(terms)),
            "SELECT %s FROM %s WHERE %s" % (what, table, theirs))


def main(path, rounds=10, steps=500):
    engine = Engine(path)
    engine.lib.db_integrity_check.argtypes = [C.c_void_p]
    engine.lib.db_integrity_check.restype = C.c_int
    checks = probed = 0
    for r in range(rounds):
        rng = random.Random(4100 + r)
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        kinds = (rng.choice(["INTEGER", "BIGINT"]), rng.choice(["INTEGER", "BIGINT"]))
        for sql in ["DROP TABLE IF EXISTS t", "DROP TABLE IF EXISTS u", "DROP TABLE IF EXISTS w",
                    "CREATE TABLE w (e TEXT PRIMARY KEY, v INTEGER)",
                    "CREATE TABLE t (id INTEGER PRIMARY KEY, a %s, b TEXT, c %s, UNIQUE (a, b))" % kinds,
                    "CREATE TABLE u (k TEXT NOT NULL, m INTEGER NOT NULL, v INTEGER, PRIMARY KEY (k, m))",
                    "CREATE INDEX i_cb ON t (c, b)", "CREATE INDEX i_bca ON t (b, c, a)"]:
            mine = engine.run(sql)
            assert not (isinstance(mine, tuple) and mine[0] == "error"), (sql, mine)
            oracle.execute(sql)
        in_transaction = False
        for step in range(steps):
            if rng.random() < 0.45:
                if not in_transaction and rng.random() < 0.15:
                    engine.run("BEGIN")
                    oracle.execute("BEGIN")
                    in_transaction = True
                sql = write(rng)
                mine = engine.run(sql)
                try:
                    oracle.execute(sql)
                    theirs = "ok"
                except sqlite3.Error:
                    theirs = "error"
                failed = isinstance(mine, tuple) and mine[0] == "error"
                assert failed == (theirs == "error"), (r, step, sql, mine)
                if in_transaction and rng.random() < 0.2:
                    end = rng.choice(["COMMIT", "ROLLBACK"])
                    engine.run(end)
                    oracle.execute(end)
                    in_transaction = False
                continue
            sql, oracle_sql = query(rng)
            mine = engine.run(sql)
            assert not (isinstance(mine, tuple) and mine[0] == "error"), (r, step, sql, mine)
            theirs = [tuple(row) for row in oracle.execute(oracle_sql).fetchall()]
            mine, theirs = sorted([tuple(row) for row in mine], key=repr), sorted(theirs, key=repr)
            assert mine == theirs, (r, step, sql, mine, theirs)
            checks += 1
            plan = engine.run("EXPLAIN " + sql)
            if any("UNIQUE KEY" in str(row) or "MULTI-PROBE" in str(row) for row in plan):
                probed += 1
            if step % 50 == 0:
                assert engine.lib.db_integrity_check(engine.db) == 0, (r, step, engine.error())
        if in_transaction:
            engine.run("COMMIT")
            oracle.execute("COMMIT")
        for table in ("t", "u", "w"):
            mine = sorted([tuple(row) for row in engine.run("SELECT * FROM %s" % table)], key=repr)
            theirs = sorted([tuple(row) for row in oracle.execute("SELECT * FROM %s" % table).fetchall()], key=repr)
            assert mine == theirs, (r, table)
        assert engine.lib.db_integrity_check(engine.db) == 0, (r, engine.error())
    assert probed > checks // 2, (probed, checks)
    print("key list checks passed: %d queries (%d planned as a probe of a key), %d rounds" % (checks, probed, rounds))


if __name__ == "__main__":
    main(sys.argv[1], *(int(a) for a in sys.argv[2:]))
