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
    ("SELECT 1; SELECT 2;", 0, "?column?\n1\n?column?\n2\n"),
    ("SELECT 'a;''b'; /* ; */ SELECT 4; -- ;\n", 0, "?column?\na;'b\n?column?\n4\n"),
    ("SELECT 1 /* ignored */; -- ignored\nSELECT 2", 0, "?column?\n1\n?column?\n2\n"),
    ("SELECT '/*foo*/ --';", 0, "?column?\n/*foo*/ --\n"),
    ("SELECT 1 / 2;", 0, "?column?\n0\n"),
    ("/*/;", 1, None),
    ("/*", 1, None),
    ("/", 1, None),
    ("-", 1, None),
    ("SELECT 'unterminated;", 1, None),
    ("SELECT 1\x00;SELECT 2", 1, None),
    ("SELECT 1; invalid; SELECT 2;", 1, "?column?\n1\n"),
    # A trigger's BEGIN ATOMIC ... END keeps its semicolons, CASE ... END included.
    ("CREATE TABLE t(a INT, b TEXT); CREATE TRIGGER g BEFORE INSERT ON t FOR EACH ROW BEGIN ATOMIC "
     "SET new.b = CASE WHEN new.a > 0 THEN 'p;' ELSE 'n' END; SET new.a = ABS(new.a); end; "
     "INSERT INTO t VALUES (-2, NULL), (3, NULL); SELECT a, b FROM t;", 0, "OK 0\nOK 0\nOK 2\na\tb\n2\tn\n3\tp;\n"),
    ("SELECT 1 AS begin_atomic; SELECT 2 AS \"begin\";", 0, "begin_atomic\n1\nbegin\n2\n"),
    # MySQL's DELIMITER: the rest of the line is the terminator until the next one.
    ("CREATE TABLE t(a INT); CREATE TABLE u(a INT);\nDELIMITER ;;\nCREATE TRIGGER g AFTER INSERT ON t "
     "FOR EACH ROW BEGIN\n  INSERT INTO u VALUES (NEW.a);\nEND ;;\nINSERT INTO t VALUES (5);;\n"
     "delimiter ;\nSELECT a FROM u; DELIMITER $$\nSELECT 'x;y' AS v$$\nDELIMITER ;\nSELECT 3 AS w;",
     0, "OK 0\nOK 0\nOK 0\nOK 1\na\n5\nv\nx;y\nw\n3\n"),
    ("DELIMITER\nSELECT 1;", 1, None),
    ("SELECT 1 AS delimiter;", 0, "delimiter\n1\n"),
    # A module runs to END MODULE, its routines' semicolons included.
    ("CREATE MODULE m PROCEDURE p() BEGIN DECLARE x INTEGER; IF TRUE THEN SET x = 1; END IF; END; "
     "FUNCTION f() RETURNS INTEGER RETURN 2; END MODULE; SELECT f(); CALL p();", 0, "OK 0\nf\n2\nOK 0\n"),
    # A procedure's result sets are printed one after another.
    ("CREATE PROCEDURE r() DYNAMIC RESULT SETS 2 BEGIN DECLARE a CURSOR WITH RETURN FOR SELECT 1 AS one; "
     "DECLARE b CURSOR WITH RETURN FOR SELECT 'x' AS two; OPEN a; OPEN b; END; CALL r();", 0,
     "OK 0\none\n1\ntwo\nx\n"),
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

with TemporaryDirectory() as directory:
    query = "CREATE TABLE t(k INT); INSERT INTO t VALUES (2),(1),(2),(NULL); " \
            "SELECT DISTINCT k FROM t ORDER BY 1 DESC NULLS LAST FETCH FIRST 2 ROWS ONLY"
    result = run("--temp-dir", directory, "--sort-memory", "1", "--sort-stats", "-e", query)
    assert result.stdout == b"OK 0\nOK 4\nk\n2\n1\n"
    assert result.stderr == b"sort=external input=4 runs=4 passes=2 duplicates_removed=1\n"
    assert not list(Path(directory).iterdir())
    failed = run("--temp-dir", Path(directory) / "missing", "--sort-memory", "1", "-e", query, code=1)
    assert b"IO" in failed.stderr and b"temporary directory" in failed.stderr
print("CLI sort diagnostics and anonymous directory cleanup passed")

proc = subprocess.run([binary, "--sort-memory", "1", "--sort-stats", "-e",
                       "CREATE TABLE a(n INT); INSERT INTO a VALUES (4),(1),(4),(2); "
                       "SELECT COUNT(DISTINCT n),SUM(DISTINCT n) FROM a"], capture_output=True)
assert proc.returncode == 0 and proc.stdout.endswith(b"3\t7\n"), proc
assert b"aggregate_distinct=external input=8" in proc.stderr, proc.stderr

with TemporaryDirectory() as directory:
    path = Path(directory) / "budget.snap"
    query = "CREATE TABLE t(id INT PRIMARY KEY); " \
            "INSERT INTO t SELECT value FROM generate_series(1,4095)"
    run("--save", path, "-e", query)
    proc = run("--memory-limit", "65536", "--scan-snapshot", path, "t", "--memory-stats")
    assert proc.stdout.splitlines() == [b"id"] + [str(i).encode() for i in range(1, 4096)]
    stats = dict((k, int(v)) for k, v in (x.split(b"=") for x in proc.stderr.split()))
    assert 0 < stats[b"memory_used"] <= stats[b"memory_peak"] <= stats[b"memory_limit"] == 65536
    assert b"LIMIT" in run("--load", path, "--memory-limit", "65536", code=1).stderr
    assert run("--list-snapshot", path, "--memory-limit", "65536").stdout.endswith(b"t\t1\t4095\n")
    for option in ("0", "-1", "12a", "999999999999999999999999999", ""):
        assert b"usage" in run("--memory-limit", option, code=1).stderr
    assert b"usage" in run("--scan-snapshot", path, "t", "-e", "SELECT 1", code=1).stderr
print("CLI memory accounting and budgeted 4095-row snapshot scan passed")


# The group input, computed strings and output together exceed the heap.
# Check every payload across output batches, top-N evictions and merge passes.
wide = 'z' * 257
source = f"CREATE TABLE seed(n INT); INSERT INTO seed SELECT value FROM generate_series(1,768); "
key = f"CONCAT('{wide}', CAST(n % 151 AS TEXT))"
arg = "CASE WHEN n % 17 = 0 THEN NULL ELSE CONCAT('v',CAST(n AS TEXT)) END"
group = f"SELECT {key} AS k,MIN({arg}) AS lo,MAX({arg}) AS hi,COUNT(DISTINCT {arg}) AS c FROM seed GROUP BY k"
groups = {wide + str(k): [] for k in range(151)}
for n in range(1, 769):
    if n % 17:
        groups[wide + str(n % 151)].append('v' + str(n))
rows = [(k, min(v), max(v), str(len(set(v)))) for k, v in sorted(groups.items())]
for budget, order, expected in [
    ('700', '', rows),
    ('700', ' ORDER BY k DESC', rows[::-1]),
    ('4096', ' ORDER BY k DESC LIMIT 5 OFFSET 2', rows[::-1][2:7]),
]:
    proc = run('--sort-memory', budget, '--sort-stats', '--memory-limit', '300000',
               '-e', source + group + order)
    assert b'group_sort=external' in proc.stderr, proc.stderr
    assert proc.stdout.decode().splitlines()[3:] == ['\t'.join(r) for r in expected]
    if 'LIMIT' in order:
        assert b'sort=top-n' in proc.stderr
print("Wide computed GROUP BY keys, TEXT extrema, DISTINCT, streaming and top-N passed")
