#!/usr/bin/env python3
"""dsadb's shell: psql's ways, on an embedded database and connected.

Scripts through the shell (standard input, -c, -f, \\i and \\ir) and what
they print; exit statuses and ON_ERROR_STOP; variables, :name
interpolation and \\gset; COPY FROM STDIN and TO STDOUT, \\copy both
ways; \\o, \\g FILE, \\watch; the printing options; errors with their
SQLSTATE and a caret; dollar quotes, E'' strings and DELIMITER; a dump
restored through -f, and pg_dump's output. The terminal side, through a pseudo-terminal:
prompts while a statement goes on, Ctrl-C, Ctrl-D, history kept in a
file and recalled whole, Tab completion, Ctrl-R, bracketed paste,
editing keys, \\e, the pager, colors, and Ctrl-C stopping a statement.
Connected to a dsadb server: URLs and key=value pairs, a Unix socket,
SCRAM, md5 and cleartext passwords, .pgpass, \\c, notifications,
Ctrl-C cancelling the server's statement, a lost connection, TLS. When
psql is installed, output the same as psql's, byte for byte; and where
PostgreSQL's server is, the same against PostgreSQL itself, with its
password methods.

Usage: shell.py DSADB_CLI
"""
import hashlib
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
from postgres_fixture import TCP, endpoint
import threading
import time

CHECKS = [0]
PROGRAM = None
WORK = None


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def contains(text, part, context):
    CHECKS[0] += 1
    assert part in text, (context, part, text[-3000:])


def lacks(text, part, context):
    CHECKS[0] += 1
    assert part not in text, (context, part, text[-3000:])


def environment(**extra):
    env = dict(os.environ)
    for name in ("PGHOST", "PGPORT", "PGUSER", "PGDATABASE", "PGPASSWORD", "PGSSLMODE", "PSQL_PAGER", "LESS"):
        env.pop(name, None)
    env.update({"HOME": os.path.join(WORK, "home"), "PAGER": "cat", "TERM": "xterm-256color", "LC_ALL": "C.UTF-8"})
    env.update(extra)
    return env


def shell(*args, stdin="", env=None):
    """The shell with a script on standard input: status, output, errors."""
    p = subprocess.run([PROGRAM, "-X"] + list(args), input=stdin, capture_output=True, text=True,
                       env=env or environment(), timeout=120)
    return p.returncode, p.stdout, p.stderr


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, extra=(), directory=None):
        self.port = free_port()
        self.socket_dir = tempfile.mkdtemp(prefix="dsadb-sock-", dir=WORK)
        args = [PROGRAM]
        if directory:
            args += ["--database", directory]
        args += ["--serve", "--port", str(self.port)] + endpoint(self.socket_dir) + list(extra)
        self.process = subprocess.Popen(args, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def args(self, user="tester", dbname="db"):
        return ["-h", "127.0.0.1", "-p", str(self.port), "-U", user, "-d", dbname]

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            self.process.communicate(timeout=20)
        shutil.rmtree(self.socket_dir, ignore_errors=True)


ESCAPES = re.compile(r"\x1b\[[0-9;?]*[A-Za-z~]|\x1b\][^\x07]*\x07")


def plain(text):
    return ESCAPES.sub("", text).replace("\r", "")


class Terminal:
    """The shell on a pseudo-terminal, read as it writes."""

    def __init__(self, args, env=None, columns=100, rows=30):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execve(PROGRAM, [PROGRAM] + list(args), env or environment())
        import fcntl
        import termios
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
        self.raw = b""
        self.mark = 0
        self.status = None

    def pump(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.02)
            if not r:
                continue
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return False
            if not data:
                return False
            self.raw += data
        return True

    def text(self):
        return plain(self.raw.decode("utf-8", "replace"))

    def expect(self, part, timeout=15):
        """Waits for part after the mark; the text up to it; the mark after it."""
        end = time.time() + timeout
        while True:
            text = self.text()
            at = text.find(part, self.mark)
            if at >= 0:
                seen = text[self.mark:at + len(part)]
                self.mark = at + len(part)
                return seen
            if time.time() > end:
                raise AssertionError(("waited for", part, text[self.mark:][-3000:]))
            if not self.pump(0.05):
                text = self.text()
                if text.find(part, self.mark) < 0:
                    raise AssertionError(("the shell ended before", part, text[self.mark:][-3000:]))

    def send(self, keys):
        os.write(self.fd, keys.encode() if isinstance(keys, str) else keys)

    def line(self, text):
        self.send(text + "\r")

    def run_long(self, statement):
        """A statement entered, and running when this returns."""
        self.line(statement)
        self.expect(statement[-16:] + "\n")
        time.sleep(0.5)

    def finish(self, timeout=15):
        end = time.time() + timeout
        while time.time() < end:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.pump(0.1)
                self.status = os.waitstatus_to_exitcode(status)
                os.close(self.fd)
                return self.status
            self.pump(0.05)
        os.kill(self.pid, signal.SIGKILL)
        os.waitpid(self.pid, 0)
        raise AssertionError(("the shell did not end", self.text()[-2000:]))


# ---- scripts ---------------------------------------------------------------------------

def scripts():
    db = os.path.join(WORK, "scripts")
    rc, out, err = shell(db, "-q", stdin="""
CREATE TABLE customers (id int PRIMARY KEY, name text NOT NULL UNIQUE, city text DEFAULT 'Rome');
INSERT INTO customers VALUES (1, 'Ada', 'London'), (2, 'Grace', NULL), (3, 'Linus', 'Helsinki');
SELECT * FROM customers ORDER BY id;
""")
    check((rc, err), (0, ""), "a script")
    check(out, " id | name  |   city   \n----+-------+----------\n  1 | Ada   | London\n  2 | Grace | \n"
               "  3 | Linus | Helsinki\n(3 rows)\n\n", "an aligned table")
    # Tags, RETURNING, an empty result, several statements on a line.
    rc, out, err = shell(db, stdin="INSERT INTO customers VALUES (4, 'Edsger', 'Austin') RETURNING id, name;\n"
                                    "UPDATE customers SET city = 'Nuenen' WHERE id = 4; DELETE FROM customers WHERE id = 4;\n"
                                    "SELECT id FROM customers WHERE id > 100;\n")
    check(out, " id |  name  \n----+--------\n  4 | Edsger\n(1 row)\n\nINSERT 0 1\nUPDATE 1\nDELETE 1\n"
               " id \n----\n(0 rows)\n\n", "tags")
    # -c: each command; a failing one makes the status 1.
    rc, out, err = shell(db, "-c", "SELECT count(*) AS n FROM customers", "-c", "\\x", "-c", "SELECT * FROM customers WHERE id = 1")
    check((rc, out), (0, " n \n---\n 3\n(1 row)\n\nExpanded display is on.\n-[ RECORD 1 ]\nid   | 1\nname | Ada\ncity | London\n\n"),
          "-c and \\x")
    rc, out, err = shell(db, "-c", "SELECT * FROM nope")
    check((rc, err), (1, "ERROR:  42P01: unknown table\n"), "-c failing")
    # Errors: a caret under the spot, on the statement's line; VERBOSITY.
    rc, out, err = shell(db, stdin="SELECT id\nFROM customers\nWHERE nme = 1;\nSELECT 1 +;\n")
    check((rc, err), (0, "ERROR:  42703: unknown column\nLINE 3: WHERE nme = 1;\n              ^\n"
                         "ERROR:  42601: expected expression\nLINE 1: SELECT 1 +;\n                  ^\n"), "carets")
    rc, out, err = shell(db, "-v", "VERBOSITY=terse", "-c", "SELECT nme FROM customers")
    check(err, "ERROR:  unknown column\n", "terse")
    rc, out, err = shell(db, "-v", "VERBOSITY=default", "-c", "SELECT nme FROM customers")
    check(err, "ERROR:  unknown column\nLINE 1: SELECT nme FROM customers\n               ^\n", "psql's default")
    # ON_ERROR_STOP: the script ends at the error, status 3.
    rc, out, err = shell(db, "-q", "-v", "ON_ERROR_STOP=1", stdin="SELECT 1 AS a;\nSELECT * FROM nope;\nSELECT 2 AS b;\n")
    check((rc, "a" in out, "b" in out), (3, True, False), "ON_ERROR_STOP")
    rc, out, err = shell(db, "-q", stdin="SELECT * FROM nope;\nSELECT 2 AS b;\n")
    check((rc, "b" in out), (0, True), "errors go on by default")
    # -f FILE: errors name the file and line; \i and \ir nest.
    sub = os.path.join(WORK, "sub")
    os.makedirs(sub, exist_ok=True)
    with open(os.path.join(sub, "inner.sql"), "w") as f:
        f.write("SELECT 'inner' AS w;\n")
    with open(os.path.join(sub, "outer.sql"), "w") as f:
        f.write("SELECT 'outer' AS w;\n\\ir inner.sql\nSELECT nope;\n")
    rc, out, err = shell(db, "-q", "-f", os.path.join(sub, "outer.sql"))
    check(out.count("outer") + out.count("inner"), 2, "\\ir")
    contains(err, "dsadb:%s:3: ERROR:  42703: unknown column" % os.path.join(sub, "outer.sql"), "a script's error")
    rc, out, err = shell(db, "-q", stdin="\\i %s\n" % os.path.join(sub, "inner.sql"))
    contains(out, "inner", "\\i")
    rc, out, err = shell(db, "-q", stdin="\\i /nonexistent.sql\n")
    contains(err, "/nonexistent.sql: No such file or directory", "\\i a missing file")
    # Variables: -v, \set (concatenated), :name, :'name', :"name", casts, \gset.
    rc, out, err = shell(db, "-q", "-v", "n=2", "-v", "col=the col", stdin="""\\set who Ada
\\set joined 'a' b 'c'
\\t on
\\a
SELECT :n + 1, :'who', :'joined', 1::text, ':n', :"col" FROM (SELECT 5 AS "the col") s;
SELECT name AS first, city FROM customers WHERE id = 1 \\gset c_
\\echo :c_first in :c_city
SELECT 1 WHERE false \\gset
\\echo :ERROR :SQLSTATE
""")
    lines = out.splitlines()
    check(lines[:2], ["3|Ada|abc|1|:n|5", "Ada in London"], "variables and \\gset")
    contains(err, "no rows returned for \\gset", "\\gset with no row")
    # COPY FROM STDIN in a script, TO STDOUT; \copy both ways.
    csv = os.path.join(WORK, "people.csv")
    with open(csv, "w") as f:
        f.write("10,Barbara\n11,\"Tony, Sir\"\n")
    out_file = os.path.join(WORK, "out.csv")
    rc, out, err = shell(db, stdin="""CREATE TABLE people (id int, name text);
COPY people FROM STDIN;
1\tAlan
2\tKaren
\\.
\\copy people from '%s' csv
\\copy people to '%s' csv
COPY (SELECT id FROM people ORDER BY id) TO STDOUT;
\\copy (SELECT name FROM people WHERE id = 11) to stdout csv
""" % (csv, out_file))
    check(err, "", "COPY")
    check(out, "CREATE TABLE\nCOPY 2\nCOPY 2\nCOPY 4\n1\n2\n10\n11\nCOPY 4\n\"Tony, Sir\"\nCOPY 1\n", "COPY's output")
    with open(out_file) as f:
        check(sorted(f.read().splitlines()), ["1,Alan", "10,Barbara", "11,\"Tony, Sir\"", "2,Karen"], "\\copy to a file")
    # \o, \g FILE, \w, \p, \r.
    o_file, g_file, w_file = (os.path.join(WORK, n) for n in ("o.txt", "g.txt", "w.sql"))
    rc, out, err = shell(db, "-q", stdin="""\\o %s
SELECT 1 AS inside;
\\o
SELECT 2 AS outside;
SELECT 3 AS g \\g %s
SELECT 4
\\p
\\w %s
\\r
\\p
""" % (o_file, g_file, w_file))
    with open(o_file) as f:
        contains(f.read(), "inside", "\\o")
    with open(g_file) as f:
        contains(f.read(), " g \n---\n 3\n", "\\g FILE")
    with open(w_file) as f:
        check(f.read(), "SELECT 4\n", "\\w")
    contains(out, "outside", "\\o back")
    contains(out, "SELECT 4\nSELECT 3 AS g\n", "\\p, then \\r and \\p: the last statement")
    # \watch: a statement again, with a title.
    rc, out, err = shell(db, "-q", stdin="SELECT count(*) AS n FROM customers \\watch i=0 c=2\n")
    check((rc, out.count("(every 0s)"), out.count(" 3\n")), (0, 2, 2), "\\watch")
    # Printing options.
    rc, out, err = shell(db, stdin="""\\pset null '(null)'
\\pset border 2
SELECT id, city FROM customers WHERE id = 2;
\\pset format csv
SELECT id, name FROM customers ORDER BY id LIMIT 2;
\\pset format aligned
\\pset border 1
\\C 'Some title'
SELECT 1 AS x;
\\C
\\pset footer off
SELECT 1 AS x;
""")
    check(out, "Null display is \"(null)\".\nBorder style is 2.\n+----+--------+\n| id |  city  |\n+----+--------+\n"
               "|  2 | (null) |\n+----+--------+\n(1 row)\n\nOutput format is csv.\nid,name\n1,Ada\n2,Grace\n"
               "Output format is aligned.\nBorder style is 1.\nTitle is \"Some title\".\nSome title\n x \n---\n 1\n"
               "(1 row)\n\nTitle is unset.\nDefault footer is off.\n x \n---\n 1\n\n", "\\pset")
    # \x auto: expanded only where the table is wider than the terminal.
    rc, out, err = shell(db, "-q", "-c", "\\x auto", "-c", "SELECT repeat('x', 100) AS a, 1 AS b",
                         "-c", "SELECT 1 AS a, 2 AS b", env=environment(COLUMNS="60"))
    contains(out, "-[ RECORD 1 ]", "\\x auto, wide")
    contains(out, " a | b \n---+---\n", "\\x auto, narrow")
    # Statements the scanner must not split: dollar quotes, E'' strings,
    # comments; MySQL's DELIMITER.
    rc, out, err = shell(db, "-q", "-t", stdin="""SELECT $$a;b$$, E'it\\'s;', 'x''y;' -- c;
;
SELECT /* ; */ 'z';
DELIMITER //
SELECT 'mysql';//
DELIMITER ;
SELECT 'back';
""")
    check([[part.strip() for part in l.split("|")] for l in out.splitlines() if l.strip()],
          [["a;b", "it's;", "x'y;"], ["z"], ["mysql"], ["back"]], "quotes and DELIMITER")
    # psql's output options: -A, -t, -F, --csv, -x, -P.
    rc, out, err = shell(db, "-A", "-t", "-F", ";", "-c", "SELECT id, name FROM customers ORDER BY id LIMIT 2")
    check(out, "1;Ada\n2;Grace\n", "-A -t -F")
    rc, out, err = shell(db, "--csv", "-c", "SELECT id, city FROM customers WHERE id = 2")
    check(out, "id,city\n2,\n", "--csv")
    rc, out, err = shell(db, "-x", "-P", "null=-", "-c", "SELECT city FROM customers WHERE id = 2")
    check(out, "-[ RECORD 1 ]\ncity | -\n\n", "-x -P")
    rc, out, err = shell(db, "-qAt", "-c", "SELECT 1, 2")
    check(out, "1|2\n", "bundled switches")
    # The shell's database may use half the machine's memory, as a server's:
    # more than the 16 MB a script's gets.
    rc, out, err = shell(os.path.join(WORK, "roomy"), "-qAt", "-c", "CREATE TABLE big (id int, pad text)",
                         "-c", "INSERT INTO big SELECT g, repeat('x', 100) FROM generate_series(1, 300000) g",
                         "-c", "SELECT count(*) FROM big")
    check((rc, out, err), (0, "300000\n", ""), "room for data")
    # Meta-commands that are not.
    rc, out, err = shell(db, "-q", stdin="\\nope\nSELECT 1 AS still;\n")
    contains(err, "invalid command \\nope\nTry \\? for help.", "an unknown meta-command")
    contains(out, "still", "after an unknown meta-command")
    rc, out, err = shell(db, "-c", "\\?")
    contains(out, "\\timing [on|off]", "\\?")
    rc, out, err = shell(db, "-c", "\\h select")
    contains(out, "Command:     SELECT", "\\h")
    # -1: all or nothing.
    bad = os.path.join(WORK, "bad.sql")
    with open(bad, "w") as f:
        f.write("INSERT INTO customers VALUES (9, 'Nine', NULL);\nSELECT nope;\n")
    rc, out, err = shell(db, "-q", "-1", "-v", "ON_ERROR_STOP=1", "-f", bad)
    rc2, out2, err2 = shell(db, "-q", "-t", "-c", "SELECT count(*) FROM customers WHERE id = 9")
    check((rc, out2.strip()), (3, "0"), "-1 rolled back")
    # The CLI's own script mode is as it was: tab-separated.
    p = subprocess.run([PROGRAM, "--database", db, "-e", "SELECT id, name FROM customers WHERE id = 1"],
                       capture_output=True, text=True)
    check(p.stdout, "id\tname\n1\tAda\n", "dsadb -e")
    # A dump, restored through the shell.
    dump = subprocess.run([PROGRAM, "--database", db, "--dump"], capture_output=True, text=True).stdout
    with open(os.path.join(WORK, "dump.sql"), "w") as f:
        f.write(dump)
    copy = os.path.join(WORK, "restored")
    rc, out, err = shell(copy, "-q", "-v", "ON_ERROR_STOP=1", "-f", os.path.join(WORK, "dump.sql"))
    check((rc, err), (0, ""), "a dump restored")
    again = subprocess.run([PROGRAM, "--database", copy, "--dump"], capture_output=True, text=True).stdout
    check(again, dump, "the restored dump")
    # pg_dump's output loads through the shell as through dsadb -e.
    sample = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pg_dump_sample.sql")
    by_shell, by_cli = os.path.join(WORK, "pg_shell"), os.path.join(WORK, "pg_cli")
    rc, out, err = shell(by_shell, "-q", "-v", "ON_ERROR_STOP=1", "-f", sample)
    check((rc, err), (0, ""), "pg_dump's output through the shell")
    with open(sample) as f:
        subprocess.run([PROGRAM, "--database", by_cli], stdin=f, capture_output=True)
    dumped = [subprocess.run([PROGRAM, "--database", d, "--dump"], capture_output=True, text=True).stdout
              for d in (by_shell, by_cli)]
    check(dumped[0], dumped[1], "pg_dump's output: the same database")
    # \d on an embedded database.
    rc, out, err = shell(db, "-c", "\\d customers")
    check(out, "             Table \"public.customers\"\n Column |  Type   | Collation | Nullable | Default \n"
               "--------+---------+-----------+----------+---------\n id     | integer |           | not null | \n"
               " name   | text    |           | not null | \n city   | text    |           |          | 'Rome'\n"
               "Indexes:\n    \"customers_pkey\" PRIMARY KEY, btree (id)\n"
               "    \"customers_name_key\" UNIQUE CONSTRAINT, btree (name)\n\n", "\\d")
    rc, out, err = shell(db, "-c", "\\d nope")
    check((rc, err), (0, "Did not find any relation named \"nope\".\n"), "\\d of nothing")


# ---- the terminal --------------------------------------------------------------------------------

def terminal():
    db = os.path.join(WORK, "terminal")
    history = os.path.join(WORK, "history")
    env = environment(DSADB_HISTORY=history, NO_COLOR="1")
    shell(db, "-q", stdin="CREATE TABLE customers (id int PRIMARY KEY, name text);\n"
                          "INSERT INTO customers VALUES (1, 'Ada'), (2, 'Grace');\n")
    t = Terminal([db], env)
    t.expect("dsadb: the database in %s/\nType \"help\" for help.\n\n" % db)
    t.expect("terminal=# ")
    # Continuation prompts say what is open.
    for typed, prompt in (("SELECT 'x", "terminal'# "), ("' AS q, (1 +", "terminal(# "), ("2) /* note", "terminal*# "),
                          ("*/ AS three, $$a", "terminal$# "), ("$$ AS d", "terminal-# ")):
        t.line(typed)
        t.expect(prompt)
    t.line(";")
    seen = t.expect("(1 row)")
    contains(seen, " x+|     3 | a+\n   |       | \n(1 row)", "a multi-line statement")
    t.expect("terminal=# ")
    # In a transaction: *; Ctrl-C drops what is typed.
    t.line("BEGIN;")
    t.expect("terminal=*# ")
    t.line("SELECT 'never")
    t.expect("terminal'*# ")
    t.send("\x03")
    t.expect("^C")
    t.expect("terminal=*# ")
    t.line("ROLLBACK;")
    t.expect("terminal=# ")
    # Editing keys: Home, End, Left, Ctrl-A, Ctrl-K, Ctrl-U, Ctrl-W.
    t.send("ELECT 7 AS sev;\x1b[H")
    t.send("S\x1b[F\r")
    t.expect(" sev \n-----\n   7\n")
    t.send("SELECT 8 AS oops\x17\x17\x17\x17\x01\x0b")
    t.send("SELECT 9 AS nine;\r")
    t.expect("   9\n")
    t.send("garbage\x15SELECT 10 AS ten;\r")
    t.expect(" ten \n-----\n  10\n")
    # Tab: keywords, tables, columns, meta-commands.
    t.send("sel\t")
    t.expect("select ")
    t.send("nam\t")
    t.expect("name ")
    t.send("from cust\t")
    t.expect("customers ")
    t.send("order by 1;\r")
    t.expect(" Grace\n(2 rows)")
    t.send("\\tim\t")
    t.expect("\\timing ")
    t.send("\x15")
    # Ctrl-R finds an older statement; Enter runs it.
    t.send("\x12AS nine")
    t.expect("(reverse-i-search)`AS nine': SELECT 9 AS nine;")
    t.send("\r")
    t.expect("   9\n")
    # Bracketed paste: several lines, run on Enter.
    t.send("\x1b[200~SELECT 11 AS a;\nSELECT 12 AS b;\x1b[201~\r")
    t.expect(" a  \n----\n 11\n(1 row)")
    t.expect(" b  \n----\n 12\n(1 row)")
    # Ctrl-D: \q, and the history is kept.
    t.expect("terminal=# ")
    t.send("\x04")
    t.expect("\\q")
    check(t.finish(), 0, "Ctrl-D")
    with open(history) as f:
        kept = f.read()
    contains(kept, "SELECT 'x\\n' AS q, (1 +\\n2) /* note\\n*/ AS three, $$a\\n$$ AS d\\n;", "a multi-line entry")
    check(oct(os.stat(history).st_mode & 0o777), "0o600", "the history's mode")
    # The next session recalls the statement whole.
    t = Terminal([db], env)
    t.expect("terminal=# ")
    t.send("\x1b[A")
    t.expect("SELECT 12 AS b;")
    t.send("\x15SELECT 1;\r")
    t.expect("(1 row)")
    # \e: the buffer in $EDITOR; what it leaves runs.
    editor = os.path.join(WORK, "editor.sh")
    with open(editor, "w") as f:
        f.write("#!/bin/sh\nprintf 'SELECT 99 AS edited;\\n' > \"$1\"\n")
    os.chmod(editor, 0o755)
    t.line("\\setenv EDITOR %s" % editor)
    t.line("\\e")
    t.expect(" edited \n--------\n     99\n")
    # The pager for what does not fit; colors off with NO_COLOR.
    t.line("\\setenv PAGER 'sed s/^/paged:/'")
    t.line("SELECT generate_series(1, 60) AS n;")
    t.expect("paged:(60 rows)")
    lacks(t.raw.decode("utf-8", "replace"), "\x1b[1;34m", "NO_COLOR")
    # Ctrl-C stops a long statement; the shell goes on.
    t.run_long("SELECT count(*) FROM generate_series(1, 3000) a, generate_series(1, 3000) b, generate_series(1, 3000) c;")
    t.send("\x03")
    t.expect("57014: canceling statement due to user request")
    t.line("SELECT 'alive' AS s;")
    t.expect("alive")
    t.line("\\q")
    check(t.finish(), 0, "\\q")
    # Colors: keywords highlighted as they are typed.
    t = Terminal([db], environment(DSADB_HISTORY=history))
    t.expect("terminal=# ")
    t.send("SELECT 1;\r")
    t.expect("(1 row)")
    contains(t.raw.decode("utf-8", "replace"), "\x1b[1;34mSELECT", "keywords in color")
    t.send("quit\r")
    check(t.finish(), 0, "quit")


# ---- connected -----------------------------------------------------------------------------------

def connected():
    server = Server()
    try:
        rc, out, err = shell(*server.args(), "-q", stdin="CREATE TABLE t (id int PRIMARY KEY, label text);\n"
                                                         "INSERT INTO t VALUES (1, 'one'), (2, NULL);\n"
                                                         "SELECT * FROM t ORDER BY id;\n")
        check((rc, err, out), (0, "", " id | label \n----+-------\n  1 | one\n  2 | \n(2 rows)\n\n"), "connected")
        url = "postgresql://tester@127.0.0.1:%d/db?sslmode=disable&application_name=shelltest" % server.port
        rc, out, err = shell(url, "-c", "\\conninfo", "-c", "SELECT count(*) AS n FROM t")
        contains(out, "You are connected to database \"db\" as user \"tester\" on host \"127.0.0.1\" at port \"%d\"."
                 % server.port, "a URL")
        contains(out, " n \n---\n 2\n", "a URL's query")
        rc, out, err = shell("host=127.0.0.1 port=%d user=tester dbname=db" % server.port, "-c", "SELECT 3 AS three")
        contains(out, "     3\n", "key=value pairs")
        if not TCP:
            rc, out, err = shell("-h", server.socket_dir, "-p", str(server.port), "-U", "tester", "-c", "\\conninfo")
            contains(out, "via socket in \"%s\"" % server.socket_dir, "a Unix socket")
        # Errors with the server's position; the session goes on.
        rc, out, err = shell(*server.args(), stdin="SELECT label FROM t WHERE nme = 1;\nSELECT 5 AS five;\n")
        contains(err, "ERROR:  42703: unknown column\nLINE 1: SELECT label FROM t WHERE nme = 1;\n" +
                 " " * len("LINE 1: SELECT label FROM t WHERE ") + "^\n", "the server's caret")
        contains(out, "five", "after an error")
        # COPY both ways and \copy through the protocol.
        csv = os.path.join(WORK, "remote.csv")
        with open(csv, "w") as f:
            f.write("3,three\n4,four\n")
        rc, out, err = shell(*server.args(), stdin="""COPY t FROM STDIN;
5\tfive
\\.
\\copy t from '%s' csv
COPY (SELECT id FROM t ORDER BY id) TO STDOUT;
""" % csv)
        check((err, out), ("", "COPY 1\nCOPY 2\n1\n2\n3\n4\n5\nCOPY 5\n"), "remote COPY")
        # Notifications.
        rc, out, err = shell(*server.args(), "-q", stdin="LISTEN ch;\nNOTIFY ch, 'hello';\n")
        contains(out, "Asynchronous notification \"ch\" with payload \"hello\" received from server process with PID",
                 "a notification")
        # \c: another database, another user.
        rc, out, err = shell(*server.args(), "-c", "\\c other someone", "-c", "\\conninfo")
        contains(out, "You are now connected to database \"other\" as user \"someone\"", "\\c")
        # Ctrl-C cancels on the server.
        if have_pty():
            cancel_on_server(Terminal(server.args()))
        # The server gone: the statement fails, a reset is tried.
        p = subprocess.Popen([PROGRAM, "-X"] + server.args(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True, env=environment())
        p.stdin.write("SELECT 1 AS before;\n")
        p.stdin.flush()
        time.sleep(0.5)
        server.stop()
        p.stdin.write("SELECT 2 AS after;\n")
        out, err = p.communicate(timeout=30)
        contains(out, "before", "before the server went")
        contains(err, "The connection to the server was lost. Attempting reset: Failed.", "a lost connection")
    finally:
        server.stop()
    # Passwords: SCRAM, md5, cleartext; PGPASSWORD, .pgpass, a wrong one.
    owner_dir = os.path.join(WORK, "logins")
    made = subprocess.run([PROGRAM, "--database", owner_dir, "-e",
                           "CREATE USER alice PASSWORD 'wonder'; CREATE USER bob; ALTER USER bob PASSWORD 'md5%s'"
                           % hashlib.md5(b"builderbob").hexdigest()], capture_output=True, text=True)
    check(made.stderr, "", "the logins")
    for method, user, password in (("scram-sha-256", "alice", "wonder"), ("password", "alice", "wonder"),
                                   ("password", "bob", "builder")):
        server = Server(["--auth", method], directory=owner_dir)
        try:
            rc, out, err = shell(*server.args(user), "-c", "SELECT current_user AS who",
                                 env=environment(PGPASSWORD=password))
            check((rc, out.splitlines()[2:3]), (0, [" " + user]), method)
            rc, out, err = shell(*server.args(user), "-w", "-c", "SELECT 1", env=environment(PGPASSWORD="wrong"))
            check(rc, 2, method + ", wrong")
            contains(err, "dsadb: error:", method + ", the message")
            rc, out, err = shell(*server.args(user), "-w", "-c", "SELECT 1")
            check(rc, 2, method + ", none")
        finally:
            server.stop()
    server = Server(["--auth", "scram-sha-256"], directory=owner_dir)
    try:
        home = os.path.join(WORK, "home")
        pgpass = os.path.join(home, ".pgpass")
        with open(pgpass, "w") as f:
            f.write("# comment\n127.0.0.1:%d:*:alice:wonder\n" % server.port)
        os.chmod(pgpass, 0o600)
        rc, out, err = shell(*server.args("alice"), "-w", "-c", "SELECT 7 AS seven")
        check((rc, "seven" in out), (0, True), ".pgpass")
        os.chmod(pgpass, 0o644)
        rc, out, err = shell(*server.args("alice"), "-w", "-c", "SELECT 7 AS seven")
        check(rc, 2, ".pgpass readable by others is not used")
        contains(err, "has group or world access", ".pgpass's warning")
        os.unlink(pgpass)
        # A password typed at the prompt.
        if have_pty():
            t = Terminal(server.args("alice"))
            t.expect("Password for user alice: ")
            t.line("wonder")
            t.expect("db=> ")
            t.line("\\q")
            check(t.finish(), 0, "a password typed")
    finally:
        server.stop()
    md5_challenge()
    tls()


def cancel_on_server(t):
    t.expect("db=")
    t.run_long("SELECT count(*) FROM generate_series(1, 3000) a, generate_series(1, 3000) b, generate_series(1, 3000) c;")
    t.send("\x03")
    t.expect("57014")
    t.line("SELECT 'still here' AS s;")
    t.expect("still here")
    t.line("\\q")
    check(t.finish(), 0, "after a cancel")


def md5_challenge():
    """The md5 method's challenge, from a server of a few lines here (dsadb's
    server answers md5 with SCRAM, as PostgreSQL does for SCRAM passwords)."""
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(4)
    port = listener.getsockname()[1]
    seen = []

    def message(kind, body):
        return kind + struct.pack("!I", len(body) + 4) + body

    def serve():
        for _ in range(2):
            conn, _ = listener.accept()
            with conn:
                def read(n):
                    data = b""
                    while len(data) < n:
                        chunk = conn.recv(n - len(data))
                        if not chunk:
                            raise EOFError
                        data += chunk
                    return data
                try:
                    length, code = struct.unpack("!II", read(8))
                    if code == 80877103:                    # SSLRequest: not here.
                        conn.sendall(b"N")
                        length, code = struct.unpack("!II", read(8))
                    fields = read(length - 8).split(b"\0")
                    user = fields[fields.index(b"user") + 1].decode()
                    salt = b"\x01\x02\x03\x04"
                    conn.sendall(message(b"R", struct.pack("!I", 5) + salt))
                    kind = read(1)
                    body = read(struct.unpack("!I", read(4))[0] - 4)
                    inner = hashlib.md5(b"secret" + user.encode()).hexdigest().encode()
                    want = b"md5" + hashlib.md5(inner + salt).hexdigest().encode() + b"\0"
                    seen.append(kind == b"p" and body == want)
                    if body != want:
                        conn.sendall(message(b"E", b"SFATAL\0C28P01\0Mpassword authentication failed\0\0"))
                        continue
                    conn.sendall(message(b"R", struct.pack("!I", 0)) +
                                 message(b"S", b"server_version\0" + b"16.0\0") +
                                 message(b"K", struct.pack("!II", 7, 9)) + message(b"Z", b"I"))
                    while True:
                        kind = read(1)
                        body = read(struct.unpack("!I", read(4))[0] - 4)
                        if kind == b"X":
                            break
                        conn.sendall(message(b"T", struct.pack("!H", 1) + b"ok\0" + struct.pack("!IhIhih", 0, 0, 25, -1, -1, 0)) +
                                     message(b"D", struct.pack("!HI", 1, 3) + b"yes") +
                                     message(b"C", b"SELECT 1\0") + message(b"Z", b"I"))
                except (EOFError, OSError):
                    pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    rc, out, err = shell("-h", "127.0.0.1", "-p", str(port), "-U", "carol", "-d", "db", "-c", "SELECT 1",
                         env=environment(PGPASSWORD="secret"))
    check((rc, out), (0, " ok  \n-----\n yes\n(1 row)\n\n"), "md5")
    rc, out, err = shell("-h", "127.0.0.1", "-p", str(port), "-U", "carol", "-d", "db", "-c", "SELECT 1",
                         env=environment(PGPASSWORD="wrong"))
    check((rc, "password authentication failed" in err), (2, True), "md5, wrong")
    thread.join(10)
    listener.close()
    check(seen, [True, False], "md5's answers")


def tls():
    if not shutil.which("openssl"):
        return
    work = tempfile.mkdtemp(prefix="dsadb-tls-", dir=WORK)
    cert, key = os.path.join(work, "cert.pem"), os.path.join(work, "key.pem")
    made = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
                           "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                          capture_output=True)
    if made.returncode != 0:
        return
    built = subprocess.run([PROGRAM, "-h", "127.0.0.1", "-p", "1", "sslmode=require", "-c", "SELECT 1"],
                           capture_output=True, text=True)
    if "lacks" in built.stderr:
        return                          # A build without TLS.
    server = Server(["--tls-cert", cert, "--tls-key", key])
    try:
        base = "host=localhost port=%d user=tester dbname=db" % server.port
        rc, out, err = shell(base + " sslmode=require", "-c", "\\conninfo")
        contains(out, "SSL connection (protocol: TLS", "sslmode=require")
        rc, out, err = shell(base + " sslmode=disable", "-c", "\\conninfo")
        lacks(out, "SSL connection", "sslmode=disable")
        rc, out, err = shell(base + " sslmode=verify-full sslrootcert=" + cert, "-c", "SELECT 'verified' AS v")
        check((rc, "verified" in out), (0, True), "verify-full")
        rc, out, err = shell("host=127.0.0.1 port=%d user=tester sslmode=verify-full sslrootcert=%s" % (server.port, cert),
                             "-c", "SELECT 1")
        check(rc, 2, "verify-full, the wrong name")
    finally:
        server.stop()
    server = Server()
    try:
        rc, out, err = shell("host=127.0.0.1 port=%d user=tester sslmode=require" % server.port, "-c", "SELECT 1")
        check((rc, "does not support TLS" in err), (2, True), "require without TLS")
    finally:
        server.stop()


# ---- psql -----------------------------------------------------------------------------------

LIKE_PSQL_SETUP = r"""
DROP VIEW IF EXISTS v;
DROP TABLE IF EXISTS f;
CREATE TABLE f (id int PRIMARY KEY, label text, price numeric(8,2), ok boolean, ratio double precision, born date,
                tags int[], big bigint);
INSERT INTO f VALUES (1, 'one', 1.5, true, 0.25, '2024-01-02', ARRAY[1,2,3], 9000000000);
INSERT INTO f VALUES (2, NULL, 22.25, false, NULL, NULL, NULL, -1);
INSERT INTO f VALUES (3, 'three
lines
here', 3, NULL, 1e10, '1999-12-31', NULL, 0);
INSERT INTO f VALUES (4, 'tab	in', 4, true, -0.5, '2000-02-29', ARRAY[NULL, 5]::int[], 42);
INSERT INTO f VALUES (5, 'ünïcödé 中文 wide', 5, true, 3.14159, '2020-06-01', ARRAY[7], 7);
INSERT INTO f VALUES (6, '', 6, false, 100, '2021-01-01', ARRAY[8,9], 8);
CREATE VIEW v AS SELECT id, label FROM f WHERE ok;
CREATE INDEX IF NOT EXISTS f_born ON f (born);
"""

LIKE_PSQL = r"""
SELECT * FROM f ORDER BY id;
SELECT id, label FROM f WHERE id > 100;
SELECT 'x' AS "long column header name", 2 AS b;
\x
SELECT * FROM f ORDER BY id;
SELECT id FROM f WHERE id > 100;
\pset border 0
SELECT id, label FROM f ORDER BY id;
\pset border 2
SELECT id, label FROM f ORDER BY id;
\x
\pset border 0
SELECT id, label, price FROM f ORDER BY id;
\pset border 2
SELECT id, label, price FROM f ORDER BY id;
\pset border 1
\pset null '(null)'
SELECT id, label, ratio FROM f ORDER BY id;
\pset null ''
\t
SELECT id, label FROM f ORDER BY id;
\x
SELECT id, label FROM f ORDER BY id;
\x
\t
\a
SELECT id, label, price FROM f ORDER BY id;
\x
SELECT id, label FROM f WHERE id < 3 ORDER BY id;
\x
\a
\pset format csv
SELECT id, label, price, ok FROM f ORDER BY id;
\pset format aligned
\C 'A Title'
SELECT id, price FROM f ORDER BY id;
\C
\pset footer off
SELECT id FROM f ORDER BY id;
\pset footer on
INSERT INTO f VALUES (7, 'seven', 7, true, 7, '2007-07-07', NULL, 7) RETURNING id, label;
UPDATE f SET price = price + 1 WHERE id > 5;
DELETE FROM f WHERE id = 7;
BEGIN;
SELECT 1 AS inside;
COMMIT;
\echo some text
\d f
\d+ f
\dt
\dt+
\di
\dv
\d v
\d+ v
\dn
\df
\du
\l
\dt nope*
\d nope
SELECT * FROM nope;
SELECT id FROM f WHERE nme = 1;
SELECT 1 +;
"""


def like_psql():
    psql = shutil.which("psql")
    if not psql:
        return 0
    server = Server()
    try:
        def run(command):
            setup = subprocess.run([PROGRAM, "-X", "-q"] + server.args(), input=LIKE_PSQL_SETUP, capture_output=True,
                                   text=True, env=environment())
            check(setup.stderr, "", "the setup")
            p = subprocess.run(command, input=LIKE_PSQL, capture_output=True, text=True,
                               env=environment(PGPASSWORD=""), timeout=120)
            return p.stdout, p.stderr
        ours = run([PROGRAM, "-X", "-q", "-v", "VERBOSITY=default"] + server.args())
        theirs = run([psql, "-X", "-q"] + server.args())
        for got, want, what in zip(ours, theirs, ("output", "errors")):
            if got != want:
                import difflib
                print("\n".join(difflib.unified_diff(want.splitlines(), got.splitlines(), "psql", "dsadb",
                                                     lineterm="")))
            check(got, want, "the same as psql: " + what)
        return 1
    finally:
        server.stop()


def real_postgresql():
    """PostgreSQL itself, where its server is installed and the tests do
    not run as root (initdb refuses root): the same output as psql's on a
    UTF-8 database, SCRAM, the md5 challenge and a plain password through
    pg_hba.conf, TLS, Ctrl-C cancelling pg_sleep, and the prompt of a
    failed transaction."""
    import glob
    initdb = shutil.which("initdb") or next(iter(sorted(glob.glob("/usr/lib/postgresql/*/bin/initdb"))[::-1]), None)
    if not initdb:
        return "PostgreSQL's server missing: not run against it"
    if os.geteuid() == 0:
        return "PostgreSQL found, but initdb refuses root: not run against it"
    bindir = os.path.dirname(initdb)
    data = os.path.join(WORK, "pgdata")
    made = subprocess.run([initdb, "-D", data, "-A", "trust", "-U", "postgres", "-E", "UTF8", "--locale=C"],
                          capture_output=True, text=True)
    check(made.returncode, 0, "initdb: " + made.stderr[-500:])
    port = free_port()
    ssl = subprocess.run([os.path.join(bindir, "postgres"), "-D", data, "-C", "ssl_library"],
                         capture_output=True, text=True)
    has_ssl = ssl.returncode != 0 or bool(ssl.stdout.strip())
    if not has_ssl:
        print("PostgreSQL built without TLS, skipping its certificate check")
    tls = has_ssl and shutil.which("openssl") and subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout",
                          os.path.join(data, "server.key"), "-out", os.path.join(data, "server.crt"), "-days", "2",
                          "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                         capture_output=True).returncode == 0
    with open(os.path.join(data, "postgresql.conf"), "a") as f:
        f.write("port = %d\nunix_socket_directories = '%s'\nlisten_addresses = '127.0.0.1'\n" % (port, "" if TCP else WORK))
        if tls:
            os.chmod(os.path.join(data, "server.key"), 0o600)
            f.write("ssl = on\nssl_cert_file = 'server.crt'\nssl_key_file = 'server.key'\n")
    with open(os.path.join(data, "pg_hba.conf"), "w") as f:
        f.write("local all all trust\nhost all scram_user 127.0.0.1/32 scram-sha-256\n"
                "host all md5_user 127.0.0.1/32 md5\nhost all pw_user 127.0.0.1/32 password\n"
                "host all all 127.0.0.1/32 trust\n")
    started = subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-l", os.path.join(WORK, "pg.log"), "-w",
                              "start"], capture_output=True, text=True)
    check(started.returncode, 0, "pg_ctl start")
    local = ["-h", "127.0.0.1" if TCP else WORK, "-p", str(port), "-U", "postgres"]
    try:
        rc, out, err = shell(*local, "-d", "postgres", "-q", stdin="""
CREATE ROLE scram_user LOGIN PASSWORD 'scrampw';
SET password_encryption = 'md5';
CREATE ROLE md5_user LOGIN PASSWORD 'md5pw';
CREATE ROLE pw_user LOGIN PASSWORD 'plainpw';
CREATE DATABASE shop ENCODING 'UTF8' TEMPLATE template0;
""")
        check((rc, err), (0, ""), "PostgreSQL's roles")
        for user, password in (("scram_user", "scrampw"), ("md5_user", "md5pw"), ("pw_user", "plainpw")):
            rc, out, err = shell("-h", "127.0.0.1", "-p", str(port), "-U", user, "-d", "shop", "-At",
                                 "-c", "SELECT current_user", env=environment(PGPASSWORD=password))
            check((rc, out), (0, user + "\n"), ("PostgreSQL, " + user, err))
            rc, out, err = shell("-h", "127.0.0.1", "-p", str(port), "-U", user, "-d", "shop", "-w", "-c", "SELECT 1",
                                 env=environment(PGPASSWORD="wrong"))
            check((rc, "password authentication failed" in err), (2, True), "PostgreSQL, a wrong password for " + user)
        if tls:
            rc, out, err = shell("host=localhost port=%d user=postgres dbname=shop sslmode=verify-full sslrootcert=%s"
                                 % (port, os.path.join(data, "server.crt")), "-c", "\\conninfo")
            contains(out, "SSL connection (protocol: TLS", "PostgreSQL over TLS")
        if have_pty():
            t = Terminal(local + ["-d", "shop"])
            t.expect("shop=# ")
            t.line("BEGIN;")
            t.expect("shop=*# ")
            t.line("SELECT nope;")
            t.expect("shop=!# ")
            t.line("ROLLBACK;")
            t.expect("shop=# ")
            t.run_long("SELECT pg_sleep(60);")
            t.send("\x03")
            t.expect("57014: canceling statement due to user request")
            t.line("\\q")
            check(t.finish(), 0, "PostgreSQL's statement cancelled")
        if shutil.which("psql"):
            def run(command):
                setup = subprocess.run([PROGRAM, "-X", "-q"] + local + ["-d", "shop"], input=LIKE_PSQL_SETUP,
                                       capture_output=True, text=True, env=environment())
                check([l for l in setup.stderr.splitlines() if not l.startswith("NOTICE")], [], "the setup")
                p = subprocess.run(command, input=LIKE_PSQL, capture_output=True, text=True, env=environment(),
                                   timeout=120)
                return p.stdout, p.stderr
            ours = run([PROGRAM, "-X", "-q", "-v", "VERBOSITY=default"] + local + ["-d", "shop"])
            theirs = run([shutil.which("psql"), "-X", "-q"] + local + ["-d", "shop"])
            for got, want, what in zip(ours, theirs, ("output", "errors")):
                check(got, want, "the same as psql on PostgreSQL: " + what)
    finally:
        subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
    return None


def have_pty():
    try:
        master, slave = pty.openpty()
    except OSError:
        return False
    os.close(master)
    os.close(slave)
    return True


def main():
    global PROGRAM, WORK
    PROGRAM = os.path.abspath(sys.argv[1])
    WORK = tempfile.mkdtemp(prefix="dsadb-shell-")
    os.makedirs(os.path.join(WORK, "home"))
    notes = []
    try:
        scripts()
        if have_pty():
            terminal()
        else:
            notes.append("no pseudo-terminal: the terminal's checks skipped")
        connected()
        if not like_psql():
            notes.append("psql missing: not compared with it")
        note = real_postgresql()
        if note:
            notes.append(note)
    finally:
        shutil.rmtree(WORK, ignore_errors=True)
    print("shell: %d checks passed%s" % (CHECKS[0], "".join(" (%s)" % n for n in notes)))


if __name__ == "__main__":
    main()
