#!/usr/bin/env python3
"""XQuery regular expressions against Python's re module.

Random patterns use literals, '.', character classes (ranges, negation,
subtraction, \\d \\s \\w \\i \\c and \\p{..} escapes and their complements),
capturing and non-capturing groups, alternation, greedy and reluctant
quantifiers and anchors, under the flags s, m, i, x and q. Each pattern is
translated to an equivalent Python pattern: character sets are expanded
over the test alphabet by an independent model of the XQuery rules
(including case-insensitive matching), so Python's backtracking engine
decides match priority, groups and the enumeration of successive
matches. LIKE_REGEX, OCCURRENCES_REGEX, POSITION_REGEX, SUBSTRING_REGEX,
TRANSLATE_REGEX and their REGEXP_ aliases are compared with FROM, USING
OCTETS, OCCURRENCE and GROUP."""
import random
import re
import sys
import unicodedata

from windows import Engine

ALPHABET = "abcABCéÉ 12-_.$\n"
CATEGORIES = ["L", "Lu", "Ll", "N", "Nd", "P", "Po", "Pd", "Pc", "S", "Sc", "Z", "Zs", "C", "Cc"]


def sql_literal(text):
    return "'" + text.replace("'", "''") + "'"


def variants(x):
    out = {x}
    for f in (str.lower, str.upper):
        y = f(x)
        if len(y) == 1:
            out.add(y)
    return out


def name_start(ch):
    o = ord(ch)
    return (ch in ":_" or "A" <= ch <= "Z" or "a" <= ch <= "z" or 0xC0 <= o <= 0xD6 or
            0xD8 <= o <= 0xF6 or 0xF8 <= o <= 0x2FF)


def name_char(ch):
    return name_start(ch) or ch in "-.0123456789·"


ESCAPES = {
    "d": (lambda c: unicodedata.category(c) == "Nd", False),
    "D": (lambda c: unicodedata.category(c) == "Nd", True),
    "s": (lambda c: c in " \t\n\r", False),
    "S": (lambda c: c in " \t\n\r", True),
    "w": (lambda c: unicodedata.category(c)[0] in "PZC", True),
    "W": (lambda c: unicodedata.category(c)[0] in "PZC", False),
    "i": (name_start, False),
    "I": (name_start, True),
    "c": (name_char, False),
    "C": (name_char, True),
}


def escape_member(code, icase):
    """Membership test for a class escape: the base set is case-closed,
    then complemented."""
    if code.startswith("p{") or code.startswith("P{"):
        name = code[2:-1]
        base = lambda c: unicodedata.category(c) == name or (len(name) == 1 and unicodedata.category(c)[0] == name)
        negate = code[0] == "P"
    else:
        base, negate = ESCAPES[code]

    def member(x):
        hit = any(base(v) for v in variants(x)) if icase else base(x)
        return hit != negate
    return member


def py_set(members):
    if not members:
        return r"[^\s\S]"
    return "[" + "".join(re.escape(c) for c in sorted(members)) + "]"


class Gen:
    def __init__(self, rng, flags):
        self.rng = rng
        self.flags = flags
        self.icase = "i" in flags
        self.groups = 0

    def literal(self):
        """(xquery, members) for one literal character."""
        c = self.rng.choice(ALPHABET)
        if c == "\n":
            xq = r"\n"
        elif c in ".$":
            xq = "\\" + c
        elif c == " " and "x" in self.flags:
            xq = "[ ]"
        else:
            xq = c
        members = {x for x in ALPHABET if (variants(x) & {c} if self.icase else x == c)}
        return xq, members

    def escape(self):
        rng = self.rng
        if rng.random() < 0.6:
            code = rng.choice("dDsSwWiIcC")
        else:
            code = rng.choice("pP") + "{" + rng.choice(CATEGORIES) + "}"
        return "\\" + code, escape_member(code, self.icase)

    def group(self, depth=0):
        """(xquery, membership) for a character class expression."""
        rng = self.rng
        negate = rng.random() < 0.25
        items, lits, escs = [], [], []
        for k in range(rng.randint(1, 3)):
            roll = rng.random()
            if roll < 0.35:
                c = rng.choice(ALPHABET)
                xq = {"\n": r"\n", "-": r"\-"}.get(c, c)
                items.append(xq)
                lits.append((ord(c), ord(c)))
            elif roll < 0.6:
                lo, hi = sorted(rng.sample("abcABC12", 2), key=ord)
                items.append("%s-%s" % (lo, hi))
                lits.append((ord(lo), ord(hi)))
            else:
                xq, member = self.escape()
                items.append(xq)
                escs.append(member)
        sub = None
        text = "".join(items)
        if depth == 0 and rng.random() < 0.15:
            sub_text, sub = self.group(depth + 1)
            text += "-" + sub_text
        icase = self.icase

        def member(x):
            cands = variants(x) if icase else {x}
            hit = any(lo <= ord(v) <= hi for v in cands for lo, hi in lits) or any(m(x) for m in escs)
            if negate:
                hit = not hit
            if sub is not None and sub(x):
                hit = False
            return hit
        return "[" + ("^" if negate else "") + text + "]", member

    def atom(self, depth):
        """(xquery, python, nullable)."""
        rng = self.rng
        roll = rng.random()
        if roll < 0.4:
            xq, members = self.literal()
            return xq, py_set(members), False
        if roll < 0.5:
            dotall = "s" in self.flags
            return ".", py_set({c for c in ALPHABET if dotall or c not in "\n\r"}), False
        if roll < 0.68:
            xq, member = self.group()
            return xq, py_set({c for c in ALPHABET if member(c)}), False
        if roll < 0.78:
            xq, member = self.escape()
            return xq, py_set({c for c in ALPHABET if member(c)}), False
        if roll < 0.93 and depth < 3:
            capture = rng.random() < 0.7
            if capture:
                self.groups += 1
            xq, py, nullable = self.alternation(depth + 1)
            if capture:
                return "(" + xq + ")", "(" + py + ")", nullable
            return "(?:" + xq + ")", "(?:" + py + ")", nullable
        multiline = "m" in self.flags
        if rng.random() < 0.5:
            return "^", (r"(?:\A|(?<=\n))" if multiline else r"\A"), True
        return "$", (r"(?=\n|\Z)" if multiline else r"\Z"), True

    def piece(self, depth):
        xq, py, nullable = self.atom(depth)
        if nullable or self.rng.random() < 0.6:
            return xq, py, nullable
        rng = self.rng
        roll = rng.random()
        if roll < 0.25:
            q, low = "*", 0
        elif roll < 0.45:
            q, low = "+", 1
        elif roll < 0.65:
            q, low = "?", 0
        else:
            low = rng.randint(0, 3)
            high = rng.choice([low, low + 1, low + 2, None])
            q = "{%d}" % low if high == low else "{%d,}" % low if high is None else "{%d,%d}" % (low, high)
        if rng.random() < 0.3:
            q += "?"
        pyq = q
        return xq + q, "(?:" + py + ")" + pyq, low == 0

    def branch(self, depth):
        parts = [self.piece(depth) for _ in range(self.rng.randint(0 if depth else 1, 4))]
        xq = "".join(p[0] for p in parts)
        if "x" in self.flags and self.rng.random() < 0.5:
            xq = " ".join(p[0] for p in parts) + " "
        return xq, "".join(p[1] for p in parts), all(p[2] for p in parts)

    def alternation(self, depth=0):
        branches = [self.branch(depth) for _ in range(1 if self.rng.random() < 0.7 else self.rng.randint(2, 3))]
        return ("|".join(b[0] for b in branches), "|".join(b[1] for b in branches),
                any(b[2] for b in branches))


def expand(replacement, match, groups):
    """XQuery fn:replace rules for $N, \\\\ and \\$."""
    out = []
    i = 0
    while i < len(replacement):
        c = replacement[i]
        if c == "\\":
            out.append(replacement[i + 1])
            i += 2
            continue
        if c != "$":
            out.append(c)
            i += 1
            continue
        j = i + 1
        while j < len(replacement) and replacement[j].isdigit():
            j += 1
        k = j
        while k - (i + 1) > 1 and int(replacement[i + 1:k]) > max(groups, 9):
            k -= 1
        n = int(replacement[i + 1:k])
        if n <= groups and match.group(n) is not None:
            out.append(match.group(n))
        i = k
    return "".join(out)


def random_replacement(rng, groups):
    pieces = []
    for _ in range(rng.randint(0, 4)):
        roll = rng.random()
        if roll < 0.4:
            pieces.append("$%d" % rng.randint(0, groups + 1))
        elif roll < 0.5:
            pieces.append("$1%d" % rng.randint(0, 9))
        elif roll < 0.6:
            pieces.append(rng.choice(["\\\\", "\\$"]))
        else:
            pieces.append(rng.choice(["x", "-", "é", "<", ">"]))
    return "".join(pieces)


def octet_position(text, chars):
    return len(text[:chars].encode()) + 1


def compare(engine, rng, flags, xq, py, groups, subjects, pyflags=0):
    compiled = re.compile(py, pyflags)
    exprs, expected = [], []
    pat = sql_literal(xq)
    flag = " FLAG " + sql_literal(flags) if flags else ""
    for text in subjects:
        lit = sql_literal(text)
        n = len(text)
        exprs.append("%s LIKE_REGEX %s%s" % (lit, pat, flag))
        expected.append(compiled.search(text) is not None)
        start = rng.randint(1, n + 2)
        sub = text[start - 1:] if start <= n + 1 else None
        matches = list(compiled.finditer(sub)) if sub is not None else []
        exprs.append("OCCURRENCES_REGEX(%s%s IN %s FROM %d)" % (pat, flag, lit, start))
        expected.append(len(matches))
        occurrence = rng.randint(1, 3)
        group = rng.randint(0, groups)
        after = rng.random() < 0.3
        octets = rng.random() < 0.3
        m = matches[occurrence - 1] if len(matches) >= occurrence else None
        if m is None or m.start(group) < 0:
            pos = 0
        else:
            chars = start - 1 + (m.end(group) if after else m.start(group))
            pos = octet_position(text, chars) if octets else chars + 1
        ostart = octet_position(text, start - 1) if octets and start <= n + 1 else start
        if octets and start > n + 1:
            ostart = len(text.encode()) + 2
        exprs.append("POSITION_REGEX(%s%s%s IN %s FROM %d%s OCCURRENCE %d GROUP %d)" % (
            "AFTER " if after else "", pat, flag, lit, ostart, " USING OCTETS" if octets else "",
            occurrence, group))
        expected.append(pos)
        exprs.append("SUBSTRING_REGEX(%s%s IN %s FROM %d OCCURRENCE %d GROUP %d)" % (
            pat, flag, lit, start, occurrence, group))
        expected.append(None if m is None else m.group(group))
        replacement = random_replacement(rng, groups)
        every = rng.random() < 0.6
        if sub is None:
            result = text
        else:
            out, copied, seen = [], 0, 0
            for k, mm in enumerate(matches):
                if not every and k + 1 != occurrence:
                    continue
                out.append(sub[copied:mm.start()])
                out.append(expand(replacement, mm, groups))
                copied = mm.end()
            out.append(sub[copied:])
            result = text[:start - 1] + "".join(out)
        exprs.append("TRANSLATE_REGEX(%s%s IN %s WITH %s FROM %d%s)" % (
            pat, flag, lit, sql_literal(replacement), start, "" if every else " OCCURRENCE %d" % occurrence))
        expected.append(result)
    actual = engine.run("SELECT " + ", ".join(exprs))
    assert isinstance(actual, list), (xq, flags, actual)
    for e, a, x in zip(exprs, actual[0], expected):
        assert a == x, (flags, xq, py, e, a, x)
    return len(exprs)


def backreferences(engine, rng):
    """Back-references to groups that take part in every match run on the
    backtracking executor; Python's semantics agree for those. The syntax
    used here means the same in both dialects on subjects over "abAB1 "."""
    checks = 0
    bodies = [".", "[ab]", "[ab]+", "[ab]+?", "a|b", "\\w{1,2}", "a*b", ".?.", "[^b]+", "(?:ab|a)", "b*?a"]
    others = ["a", "b", ".", "[ab]*", "A?", "1", " ", ".*?", "\\w+"]
    for _ in range(300):
        flags = "i" if rng.random() < 0.3 else ""
        xq_parts, py_parts, closed = [], [], 0
        for _ in range(rng.randint(2, 5)):
            roll = rng.random()
            if roll < 0.4:
                body = "(" + rng.choice(bodies) + ")" + rng.choice(["", "", "+", "{1,2}", "+?", "{2}"])
                xq_parts.append(body)
                py_parts.append(body)
                closed += 1
            elif roll < 0.75 and closed:
                k = rng.randint(1, closed)
                xq_parts.append("\\%d" % k)
                py_parts.append("(?:\\%d)" % k)
            else:
                piece = rng.choice(others)
                xq_parts.append(piece)
                py_parts.append(piece)
        if not closed:
            continue
        subjects = []
        for _ in range(6):
            w = "".join(rng.choice("abAB") for _ in range(rng.randint(1, 3)))
            pre = "".join(rng.choice("abAB1 ") for _ in range(rng.randint(0, 3)))
            post = "".join(rng.choice("abAB1 ") for _ in range(rng.randint(0, 3)))
            subjects.append(pre + w + rng.choice([w, w.upper(), w.lower(), w + w, ""]) + post)
        checks += compare(engine, rng, flags, "".join(xq_parts), "".join(py_parts), closed, subjects,
                          re.I if flags else 0)
    return checks


def aliases(engine, rng, checks):
    """REGEXP_ functions are the standard ones with positional arguments, in
    PostgreSQL's dialect: REGEXP_REPLACE replaces the first match unless 'g'
    or an N of 0, and its replacement names groups \\1 and \\& (PostgreSQL
    16's results); without a replacement every match goes (Oracle's)."""
    cases = [
        ("REGEXP_LIKE('Banana', '^b', 'i')", True),
        ("REGEXP_COUNT('banana', 'an', 3)", 1),
        ("REGEXP_INSTR('banana', '(a)(n)', 1, 2, 1, '', 2)", 6),
        ("REGEXP_SUBSTR('k1=v1;k2=v2', '(\\w+)=(\\w+)', 1, 2, '', 2)", "v2"),
        ("REGEXP_REPLACE('banana', 'a', '<$0>')", "b<$0>nana"),
        ("REGEXP_REPLACE('banana', 'a', '<\\&>', 'g')", "b<a>n<a>n<a>"),
        ("REGEXP_REPLACE('banana', 'a', 'o', 1, 2)", "banona"),
        ("REGEXP_REPLACE('banana', 'a', 'o', 1, 0)", "bonono"),
        ("REGEXP_REPLACE('banana', 'a')", "bnn"),
    ]
    actual = engine.run("SELECT " + ", ".join(c for c, _ in cases))
    assert actual == [tuple(x for _, x in cases)], actual
    return checks + len(cases)


def main(path):
    rng = random.Random(20261210)
    engine = Engine(path)
    checks = 0
    patterns = 0
    for _ in range(700):
        flags = "".join(f for f in "smix" if rng.random() < 0.25)
        if rng.random() < 0.05:
            # q: the pattern is literal text.
            text = "".join(rng.choice("ab.*$()[]\\^ ") for _ in range(rng.randint(1, 4)))
            icase = rng.random() < 0.5
            flags = "q" + ("i" if icase else "")
            py = "".join(py_set({x for x in ALPHABET if (variants(x) & {c} if icase else x == c)})
                         if c in ALPHABET else re.escape(c) for c in text)
            xq, groups = text, 0
        else:
            gen = Gen(rng, flags)
            xq, py, _ = gen.alternation()
            groups = gen.groups
        subjects = ["".join(rng.choice(ALPHABET) for _ in range(rng.randint(0, 9))) for _ in range(6)]
        checks += compare(engine, rng, flags, xq, py, groups, subjects)
        patterns += 1
    checks += backreferences(engine, rng)
    checks = aliases(engine, rng, checks)
    assert engine.run("SELECT 'a' LIKE_REGEX NULL, OCCURRENCES_REGEX('a' IN NULL), "
                      "SUBSTRING_REGEX('a' FLAG NULL IN 'a')") == [(None, None, None)]
    print("regular expressions: %d patterns, %d results compared with Python re" % (patterns, checks))


if __name__ == "__main__":
    main(sys.argv[1])
