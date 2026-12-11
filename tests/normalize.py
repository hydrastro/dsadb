#!/usr/bin/env python3
"""Unicode normalization: NORMALIZE(text [, form]) and text IS [form] NORMALIZED.

Python's unicodedata (the Unicode version the tables were generated from)
is the oracle. Every code point except the surrogates is normalized in
all four forms, in runs of consecutive code points and one at a time
after a starter and before a combining mark, and random strings that mix
starters, combining marks of several classes, Hangul jamo and syllables
and compatibility characters are normalized and tested with IS
NORMALIZED. Fixed cases cover NULL, errors, the default form and a stored
column."""
import ctypes as C
import random
import sys
import unicodedata

from windows import Batch, Engine

FORMS = ["NFC", "NFD", "NFKC", "NFKD"]


class Bound(Engine):
    def __init__(self, path):
        Engine.__init__(self, path)
        lib = self.lib
        lib.db_bind_text.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.db_bind_text.restype = C.c_int
        lib.db_reset.argtypes = [C.c_void_p]
        lib.db_reset.restype = C.c_int
        self.prepared = {}

    def query(self, sql, text):
        """One row of a prepared query with the text bound to its parameter."""
        lib = self.lib
        stmt = self.prepared.get(sql)
        if stmt is None:
            stmt = C.c_void_p()
            assert lib.db_prepare(self.db, sql.encode(), C.byref(stmt)) == 0, self.error()
            self.prepared[sql] = stmt
        data = text.encode("utf-8", "surrogatepass")
        for i in range(sql.count("?")):
            assert lib.db_bind_text(stmt, i + 1, data, len(data)) == 0
        assert lib.db_execute(stmt) == 0, self.error()
        batch = C.POINTER(Batch)()
        assert lib.db_next(stmt, C.byref(batch)) == 1
        b = batch.contents
        row = []
        for c in range(b.column_count):
            v = b.columns[c]
            if v.type == 2:
                row.append(bool(v.integers[0]))
            else:
                t = v.texts[0]
                row.append(C.string_at(t.data, t.size).decode("utf-8"))
        lib.db_reset(stmt)
        return row


def check(engine, text, counts):
    for form in FORMS:
        got = engine.query("SELECT NORMALIZE(?, %s), ? IS %s NORMALIZED" % (form, form), text)
        want = unicodedata.normalize(form, text)
        assert got[0] == want, (form, [hex(ord(c)) for c in text], [hex(ord(c)) for c in got[0]],
                                [hex(ord(c)) for c in want])
        assert got[1] == (want == text), (form, [hex(ord(c)) for c in text])
        counts[0] += 1


def every_code_point(engine, counts):
    points = [cp for cp in range(0x110000) if not 0xD800 <= cp <= 0xDFFF]
    for k in range(0, len(points), 4000):
        check(engine, "".join(chr(cp) for cp in points[k:k + 4000]), counts)
    # Each character alone between a starter and a combining mark, where
    # it decomposes, composes or reorders (mapped characters only).
    mapped = [cp for cp in points if unicodedata.decomposition(chr(cp)) or unicodedata.combining(chr(cp))]
    for k in range(0, len(mapped), 200):
        check(engine, "".join("a" + chr(cp) + "́" for cp in mapped[k:k + 200]), counts)


def random_strings(engine, rng, counts):
    marks = [cp for cp in range(0x300, 0x370)] + [0x5B0, 0x5B9, 0x5C1, 0x5C2, 0x0E38, 0x0E48, 0x1DC0,
                                                  0x20D0, 0x302A, 0x3099, 0x309A, 0x1D165, 0x1D16D]
    starters = list("aeiouAEOUnNcCsSyYgGkKzZ") + [chr(c) for c in (0x391, 0x3B1, 0x415, 0x435, 0x5D0,
                                                                0x3046, 0x304B, 0x30AB, 0x1F00)]
    jamo = [chr(c) for c in list(range(0x1100, 0x1113)) + list(range(0x1161, 0x1176)) + list(range(0x11A8, 0x11C3))
            + [0x1113, 0x1160, 0x1176, 0x11A7, 0x11C3, 0x115F] * 3]
    syllables = [chr(rng.randint(0xAC00, 0xD7A3)) for _ in range(40)]
    compat = [chr(c) for c in (0xFB01, 0x2126, 0x212B, 0x1E9B, 0x0F77, 0xFDFA, 0x2460, 0xFF21, 0x3392, 0x00BD,
                               0x01C4, 0x0344, 0x0F73, 0x2ADC, 0x1E0A, 0x00C5, 0x212B, 0x0958, 0xF900)]
    pools = [starters, [chr(c) for c in marks], jamo, syllables, compat]
    for text in ["\u1100\u1161\u11a7", "\u1100\u1161\u11a8", "\u1100\u1161\u11c2", "\u1100\u1161\u11c3",
                 "\uac00\u11a7", "\uac00\u11c3", "\u1112\u1175\u11c2", "\u1113\u1161", "\u1100\u1176"]:
        check(engine, text, counts)
    for _ in range(3000):
        n = rng.randint(1, 12)
        text = "".join(rng.choice(rng.choice(pools)) for _ in range(n))
        check(engine, text, counts)


def fixed(engine):
    cases = [
        ("SELECT NORMALIZE(NULL), NULL IS NORMALIZED, NORMALIZE('')", [(None, None, "")]),
        ("SELECT NORMALIZE('e' || CHR(769)) = CHR(233), 'abc' IS NORMALIZED", [(True, True)]),
        ("SELECT CHR(233) IS NFD NORMALIZED, CHR(233) IS NOT NFD NORMALIZED", [(False, True)]),
        ("SELECT NORMALIZE(CHR(64257), NFKD), NORMALIZE(CHR(64257))", [("fi", "ﬁ")]),
        ("SELECT CHAR_LENGTH(NORMALIZE(CHR(65018), NFKD))", [(18,)]),
        ("SELECT NORMALIZE(5)", -5),
        ("SELECT 5 IS NORMALIZED", -5),
        ("SELECT NORMALIZE('x', NFX)", (-4, "expected NFC, NFD, NFKC or NFKD")),
        ("SELECT NORMALIZE('x', NFC, 10)", -4),
        ("SELECT 'x' IS NFX NORMALIZED", -4),
        ("SELECT NORMALIZE(UNHEX('FF'))", -5),
        ("CREATE TABLE w (t VARCHAR(10))", []),
        ("INSERT INTO w VALUES ('A' || CHR(778)), (CHR(197)), (CHR(8491))", []),
        ("SELECT COUNT(DISTINCT NORMALIZE(t)), COUNT(DISTINCT t) FROM w", [(1, 3)]),
        ("SELECT COUNT(*) FROM w WHERE t IS NFC NORMALIZED", [(1,)]),
        ("SELECT NORMALIZE(t, NFD) AS d, COUNT(*) FROM w GROUP BY NORMALIZE(t, NFD)", [("Å", 3)]),
        ("SELECT COUNT(*) FROM w GROUP BY NORMALIZE(t, NFD), NORMALIZE(t, NFKC)", [(3,)]),
        ("SELECT NORMALIZE(t, NFKC) FROM w GROUP BY NORMALIZE(t, NFD)", -5),
        ("SELECT ('e' || CHR(769)) IS NORMALIZED, ('e' || CHR(769)) IS NFD NORMALIZED", [(False, True)]),
    ]
    for sql, expected in cases:
        got = engine.run(sql)
        if isinstance(expected, int):
            assert isinstance(got, tuple) and got[1] == expected, (sql, got)
        elif isinstance(expected, tuple):
            assert isinstance(got, tuple) and got[1] == expected[0] and expected[1] in got[2], (sql, got)
        else:
            assert got == expected, (sql, got, expected)
    return len(cases)


def main(path):
    engine = Bound(path)
    count = fixed(engine)
    counts = [0]
    every_code_point(engine, counts)
    random_strings(engine, random.Random(15), counts)
    print("normalization checks passed: %d normalizations and tests against Unicode %s; %d fixed cases"
          % (counts[0], unicodedata.unidata_version, count))


if __name__ == "__main__":
    main(sys.argv[1])
