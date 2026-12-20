"""Check the SQL arithmetic results against independent, exact Python types."""
from decimal import Decimal, ROUND_HALF_UP, getcontext
import random
import subprocess
import sys

getcontext().prec = 160
rng = random.Random(120)
cases = []

def division(x, y):
    """x / y as PostgreSQL rounds it (select_div_scale: 16 significant
    digits, at least either operand's scale), with digits past 38 rounded
    off as a DECIMAL holds them."""
    def first(d):
        if not d:
            return 0, 0
        w = d.adjusted() // 4
        return w, int(abs(d).scaleb(-4 * w))
    (w1, f1), (w2, f2) = first(x), first(y)
    q = w1 - w2 - (1 if f1 <= f2 else 0)
    scale = min(max(16 - 4 * q, -x.as_tuple().exponent, -y.as_tuple().exponent, 0), 38)
    exact = abs(x) / abs(y)
    digits = len(str(int(exact.scaleb(scale))))
    scale -= min(max(digits - 38, 0), scale)
    value = exact.quantize(Decimal(1).scaleb(-scale), rounding=ROUND_HALF_UP)
    return -value if (x < 0) != (y < 0) else value

def check(expression, value):
    if isinstance(value, Decimal):
        value = format(value if value else abs(value), "f")
    cases.append((expression, str(value)))

for _ in range(120):
    a = rng.randrange(-(2**63), 2**63)
    b = rng.randrange(1, 2**31) * rng.choice((-1, 1))
    q = (abs(a) // abs(b)) * (-1 if (a < 0) != (b < 0) else 1)
    for op, value in (("/", q), ("%", a-q*b), ("+", a+b), ("-", a-b)):
        if -(2**63) <= value < 2**63:
            check(f"CAST({a} AS BIGINT) {op} ({b})", value)
    x = Decimal(rng.randrange(-10**18, 10**18)).scaleb(-rng.randrange(1, 12))
    y = Decimal(rng.randrange(1, 10**16) * rng.choice((-1, 1))).scaleb(-rng.randrange(1, 12))
    for op, value in (("+", x+y), ("-", x-y), ("*", x*y), ("%", x%y), ("/", division(x, y))):
        check(f"({x:f}) {op} ({y:f})", value)
    check(f"CAST({x:f} AS DECIMAL(38,2))", x.quantize(Decimal(".01"), rounding=ROUND_HALF_UP))

# Integer literals past BIGINT are exact DECIMALs, to 38 digits.
for _ in range(40):
    n = rng.randrange(2**63, 10**37) * rng.choice((-1, 1))
    check(f"{n}", n)
    check(f"{n} + 1", n + 1)
check("9223372036854775807", 2**63 - 1)
check("-9223372036854775808", -(2**63))
check("9223372036854775808", 2**63)
check("-9223372036854775809", -(2**63) - 1)

query = "".join(f"SELECT {expr} AS v;\n" for expr, _ in cases)
run = subprocess.run([sys.argv[1]], input=query, capture_output=True, text=True)
assert run.returncode == 0, run.stderr
lines = run.stdout.splitlines()
assert len(lines) == 2*len(cases)
for i, (expr, expected) in enumerate(cases):
    assert lines[2*i:2*i+2] == ["v", expected], (expr, expected, lines[2*i+1])
print(f"Exact numeric oracle cases passed: {len(cases)}")
