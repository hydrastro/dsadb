#!/usr/bin/env python3
"""SIMILAR TO against Python's re module. Random patterns are built from
the SQL:2023 grammar (%, _, |, *, +, ?, {m,n}, groups, classes with
ranges, negation and [:NAME:], escaped specials) and translated to Python
regular expressions; both must agree on random byte strings, and on NOT
SIMILAR TO and NULL."""
import random
import re
import sys

from windows import Engine

ALPHABET = "abc-]%_"
NAMED = {"ALPHA": "a-zA-Z", "DIGIT": "0-9", "UPPER": "A-Z", "LOWER": "a-z", "ALNUM": "a-zA-Z0-9"}


def sql_literal(text):
    return "'" + text.replace("'", "''") + "'"


def atom(rng, depth):
    """Return (sql, python) for one primary."""
    roll = rng.random()
    if roll < 0.15:
        return "%", "(?:.*)"
    if roll < 0.25:
        return "_", "."
    if roll < 0.4:
        negate = rng.random() < 0.3
        items_sql, items_py = [], []
        for _ in range(rng.randint(1, 3)):
            kind = rng.random()
            if kind < 0.2:
                name = rng.choice(list(NAMED))
                items_sql.append("[:%s:]" % name)
                items_py.append(NAMED[name])
            elif kind < 0.5:
                lo, hi = sorted(rng.sample("abcxyz", 2))
                items_sql.append("%s-%s" % (lo, hi))
                items_py.append("%s-%s" % (lo, hi))
            else:
                c = rng.choice("abc19")
                items_sql.append(c)
                items_py.append(re.escape(c))
        return ("[%s%s]" % ("^" if negate else "", "".join(items_sql)),
                "[%s%s]" % ("^" if negate else "", "".join(items_py)))
    if roll < 0.5 and depth < 3:
        s, p = alternation(rng, depth + 1)
        return "(%s)" % s, "(?:%s)" % p
    if roll < 0.58:
        c = rng.choice("%_|*()")
        return "!" + c, re.escape(c)
    c = rng.choice("abc1A")
    return c, re.escape(c)


def factor(rng, depth):
    s, p = atom(rng, depth)
    roll = rng.random()
    if roll < 0.1:
        return s + "*", "(?:%s)*" % p
    if roll < 0.18:
        return s + "+", "(?:%s)+" % p
    if roll < 0.25:
        return s + "?", "(?:%s)?" % p
    if roll < 0.32:
        lo = rng.randint(0, 3)
        hi = rng.choice([lo, lo + 1, lo + 2, None])
        if hi is None:
            return s + "{%d,}" % lo, "(?:%s){%d,}" % (p, lo)
        if hi == lo:
            return s + "{%d}" % lo, "(?:%s){%d}" % (p, lo)
        return s + "{%d,%d}" % (lo, hi), "(?:%s){%d,%d}" % (p, lo, hi)
    return s, p


def alternation(rng, depth=0):
    terms = []
    for _ in range(1 if rng.random() < 0.7 else rng.randint(2, 3)):
        parts = [factor(rng, depth) for _ in range(rng.randint(0 if depth else 1, 4))]
        terms.append(("".join(x for x, _ in parts), "".join(y for _, y in parts)))
    return "|".join(t for t, _ in terms), "|".join("(?:%s)" % q if q else "" for _, q in terms)


def main(path):
    rng = random.Random(20261213)
    engine = Engine(path)
    checks = 0
    for _ in range(400):
        sql_pattern, py_pattern = alternation(rng)
        compiled = re.compile(py_pattern, re.DOTALL)
        texts = ["".join(rng.choice("abc1A%_xyz") for _ in range(rng.randint(0, 7))) for _ in range(12)]
        selects = ", ".join("%s SIMILAR TO %s ESCAPE '!'" % (sql_literal(t), sql_literal(sql_pattern)) for t in texts)
        actual = engine.run("SELECT " + selects)
        assert isinstance(actual, list), (sql_pattern, actual)
        expected = tuple(compiled.fullmatch(t) is not None for t in texts)
        assert actual[0] == expected, (sql_pattern, py_pattern, texts, actual[0], expected)
        negated = engine.run("SELECT %s NOT SIMILAR TO %s ESCAPE '!'" % (sql_literal(texts[0]), sql_literal(sql_pattern)))
        assert negated[0][0] == (not expected[0]), (sql_pattern, texts[0])
        checks += len(texts) + 1
    assert engine.run("SELECT NULL SIMILAR TO 'a', 'a' SIMILAR TO NULL") == [(None, None)]
    print("SIMILAR TO cases compared with Python re: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
