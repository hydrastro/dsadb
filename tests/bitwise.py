#!/usr/bin/env python3
"""PostgreSQL's bitwise operators on INTEGER and BIGINT, against a model.

x & y, x | y, x # y (exclusive or), ~ x, x << n and x >> n, as
PostgreSQL computes them: a result as wide as the wider operand (a
shift as wide as what it shifts), the shift count taken modulo the width
in bits, >> keeping the sign, overflow wrapping; ~ x and the binary
operators bind more loosely than + and *, and a NULL operand gives NULL.

Usage: bitwise.py DSADB_CLI
"""
import random
import subprocess
import sys

CLI = sys.argv[1]
rng = random.Random(7)


def wrap(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def value(bits):
    return rng.choice([0, 1, -1, rng.randint(-40, 40), rng.randint(-(1 << (bits - 1)), (1 << (bits - 1)) - 1),
                       -(1 << (bits - 1)), (1 << (bits - 1)) - 1])


def literal(v, bits):
    text = "(%d)" % v if v != -(1 << 63) else "(-9223372036854775807 - 1)"
    return text + ("::bigint" if bits == 64 else "")


cases = []
for _ in range(400):
    bx, by = rng.choice([32, 64]), rng.choice([32, 64])
    x, y = value(bx), value(by)
    bits = max(bx, by)
    op = rng.choice(["&", "|", "#", "<<", ">>", "~"])
    if op == "~":
        cases.append(("~ " + literal(x, bx), wrap(~x, bx)))
    elif op in ("<<", ">>"):
        n = rng.randint(-70, 70)
        k = n & (bx - 1)
        cases.append(("%s %s %d" % (literal(x, bx), op, n), wrap(x << k, bx) if op == "<<" else x >> k))
    else:
        r = x & y if op == "&" else x | y if op == "|" else x ^ y
        cases.append(("%s %s %s" % (literal(x, bx), op, literal(y, by)), wrap(r, bits)))
# Precedence, NULLs and names, as PostgreSQL 16 gives them.
cases += [("~1 + 1", -3), ("~ 1 * 2", -3), ("1 + 2 & 3", 3), ("5 & 3 | 8", 9), ("1 << 2 + 1", 8),
          ("2 # 3 = 1", "TRUE"), ("1 | 2 || 'x'", "3x"), ("1 & NULL", "NULL"), ("~ NULL::integer", "NULL")]
script = "".join("SELECT %s AS v;\n" % expr for expr, _ in cases)
run = subprocess.run([CLI], input=script, capture_output=True, text=True)
assert run.returncode == 0, run.stderr
lines = run.stdout.splitlines()
assert len(lines) == 2 * len(cases), (len(lines), run.stderr)
for i, (expr, want) in enumerate(cases):
    assert lines[2 * i + 1] == str(want), (expr, lines[2 * i + 1], want)
run = subprocess.run([CLI], input="SELECT 6 & 3, 6 | 3, 6 # 3, ~6, 6 << 1, 6 >> 1;\n", capture_output=True, text=True)
assert run.stdout.splitlines()[0] == "\t".join(["?column?"] * 6), run.stdout
print("bitwise: %d cases checked" % (len(cases) + 1))
