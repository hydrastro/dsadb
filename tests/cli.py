#!/usr/bin/env python3
"""Check script boundaries independently of the single-statement parser."""
import subprocess
import sys

binary = sys.argv[1]
cases = [
    ("", 0, ""),
    (" ; ; -- only comment\n /*nothing*/ ", 0, ""),
    ("SELECT 1; SELECT 2;", 0, "expr\n1\nexpr\n2\n"),
    ("SELECT 'a;''b'; /* ; */ SELECT 4; -- ;\n", 0, "expr\na;'b\nexpr\n4\n"),
    ("SELECT 1 /* ignored */; -- ignored\nSELECT 2", 0, "expr\n1\nexpr\n2\n"),
    ("SELECT '/*foo*/ --';", 0, "expr\n/*foo*/ --\n"),
    ("SELECT 1 / 2;", 0, "expr\n0\n"),
    ("/*/;", 1, None),
    ("/*", 1, None),
    ("/", 1, None),
    ("-", 1, None),
    ("SELECT 'unterminated;", 1, None),
    ("SELECT 1\x00;SELECT 2", 1, None),
    ("SELECT 1; invalid; SELECT 2;", 1, "expr\n1\n"),
]
for sql, code, output in cases:
    result = subprocess.run([binary], input=sql.encode(), capture_output=True, check=False)
    assert result.returncode == code, (sql, result.returncode, result.stderr)
    if output is not None:
        assert result.stdout.decode() == output, (sql, result.stdout)
print(f"CLI script cases passed: {len(cases)}")
