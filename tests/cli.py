#!/usr/bin/env python3
"""Check script boundaries independently of the single-statement parser."""
from pathlib import Path
from tempfile import TemporaryDirectory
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

with TemporaryDirectory() as directory:
    path = Path(directory) / "database.snap"

    def run(*args, code=0):
        proc = subprocess.run([binary, *args], input=b"", capture_output=True)
        assert proc.returncode == code, (args, proc.stderr)
        return proc

    run("--save", path, "-e", "CREATE TABLE t(id INT PRIMARY KEY, s TEXT); "
        "INSERT INTO t(s,id) VALUES ('hello',7)")
    saved = path.read_bytes()
    assert run("--load", path, "-e", "SELECT s FROM t WHERE id=7").stdout == b"s\nhello\n"
    run("--load", path, "--save", path, "-e", "INSERT INTO t(id) VALUES (10); invalid", code=1)
    assert path.read_bytes() == saved
    run("--load", path, "--save", path, "-e", "INSERT INTO t(id) VALUES (10)")
    assert run("--load", path, "-e", "SELECT s FROM t WHERE id=10").stdout == b"s\nNULL\n"
    assert b"NOT_FOUND" in run("--load", path.with_name("absent"), code=1).stderr
    run("--save", directory, code=1)
    assert list(Path(directory).iterdir()) == [path]
print("CLI snapshot runs passed: 7")
