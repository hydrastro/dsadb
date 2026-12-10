#!/usr/bin/env python3
"""UPPER, LOWER and INITCAP with Unicode simple case mappings, and the
LTRIM, RTRIM and BTRIM functions with character sets, against Python on
random strings over letters from several scripts, digits, punctuation,
combining marks and characters whose full case mappings expand."""
import importlib.util
import os
import random
import sys
import unicodedata

from windows import Engine

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("unicode_tables", os.path.join(HERE, "..", "scripts", "unicode_tables.py"))
tables = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tables)

POOL = ("aAzZ09 -_.,'ßẞǆǅǄıİiIſsSkKKµΜμΣσςᾀᾈᾳΐﬀŉÅåÉéèçÇøØœŒ"
        "ДдЖжЯяЁёԱաႠⴀᏸᏰɐⱯǈǇ́ͅǰ٣३Ⅻⅻ①ⓐⒶ𐐀𐐨𑢠𖹠𞤀𞤢€$")


def upper(c):
    return chr(tables.simple(ord(c), "upper"))


def lower(c):
    return chr(tables.simple(ord(c), "lower"))


def initcap(text):
    out = []
    joined = False
    for c in text:
        c = lower(c) if joined else upper(c)
        out.append(c)
        joined = unicodedata.category(c)[0] in "LMN"
    return "".join(out)


def literal(text):
    return "'" + text.replace("'", "''") + "'"


def main(path):
    rng = random.Random(20261213)
    engine = Engine(path)
    checks = 0
    for _ in range(300):
        texts = ["".join(rng.choice(POOL) for _ in range(rng.randint(0, 12))) for _ in range(4)]
        exprs, expected = [], []
        for t in texts:
            exprs += ["UPPER(%s)" % literal(t), "LOWER(%s)" % literal(t), "INITCAP(%s)" % literal(t)]
            expected += ["".join(map(upper, t)), "".join(map(lower, t)), initcap(t)]
            chars = "".join(rng.choice(POOL) for _ in range(rng.randint(0, 4)))
            padded = "".join(rng.choice(chars or " ") for _ in range(rng.randint(0, 3))) + t + \
                     "".join(rng.choice(chars or " ") for _ in range(rng.randint(0, 3)))
            exprs += ["LTRIM(%s, %s)" % (literal(padded), literal(chars)),
                      "RTRIM(%s, %s)" % (literal(padded), literal(chars)),
                      "BTRIM(%s, %s)" % (literal(padded), literal(chars)),
                      "BTRIM(%s)" % literal(" " + t + "  ")]
            expected += [padded.lstrip(chars), padded.rstrip(chars), padded.strip(chars), (" " + t + "  ").strip(" ")]
        actual = engine.run("SELECT " + ", ".join(exprs))
        assert isinstance(actual, list), actual
        for e, a, x in zip(exprs, actual[0], expected):
            assert a == x, (e, a, x)
        checks += len(exprs)
    # Bytes that are not UTF-8 keep the ASCII rules and are not rejected.
    assert engine.run("SELECT HEX(UPPER(UNHEX('61FF62'))), HEX(LOWER(UNHEX('41C3')))") == [("41FF42", "61C3")]
    assert engine.run("SELECT LTRIM(UNHEX('FF'), 'a')")[1] == -5
    print("Unicode case mappings and character-set trims compared: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
