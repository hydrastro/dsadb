#!/usr/bin/env python3
"""SQL/MED foreign tables over files (PostgreSQL's file_fdw), against a model.

Random rounds: a file of random rows (numbers, text with delimiters, quotes,
backslashes and line breaks, NULLs, empty strings) written in text or CSV
with random options (header, delimiter, NULL string, quote), read through a
foreign table: every column, filters, aggregates, a join with a base table,
a view over the foreign table and an INSERT ... SELECT from it are compared
with the rows written. The file then changes and is read again, by the same
statements. Writes are refused (0A000). Then fixed cases: the options'
errors, servers, wrappers and user mappings, DROP ... CASCADE, ALTER FOREIGN
TABLE ... OPTIONS, RENAME, ROLLBACK, SHOW CREATE TABLE, information_schema,
DROP SCHEMA ... CASCADE, and a live database reopened.

Usage: foreign_tables.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import shutil
import sys
import tempfile


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def raises(dsadb, db, sql, state):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        CHECKS[0] += 1
        assert state is None or e.sqlstate == state, (sql, str(e), e.sqlstate, state)
        return str(e)
    raise AssertionError("expected an error: " + sql)


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


WORDS = ["alpha", "beta", "x,y", "a\tb", 'say "hi"', "back\\slash", "line\nbreak", "", " pad ", "ünï", "NULL",
         "\\N", "semi;colon", "pipe|bar"]


def random_text(rng):
    if rng.random() < 0.5:
        return rng.choice(WORDS)
    return "".join(rng.choice("abc ,;|\"'\\\t\n") for _ in range(rng.randint(0, 6)))


def random_row(rng, i):
    n = None if rng.random() < 0.15 else rng.randint(-10 ** 6, 10 ** 6)
    t = None if rng.random() < 0.15 else random_text(rng)
    return (i, n, t)


def text_field(value, delimiter, null):
    if value is None:
        return null
    out = []
    for ch in str(value):
        if ch == "\\":
            out.append("\\\\")
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t" and delimiter != "\t":
            out.append("\t")
        elif ch == delimiter:
            out.append("\\" + ch)
        elif ch == "\t":
            out.append("\\t")
        else:
            out.append(ch)
    return "".join(out)


def csv_field(value, delimiter, null, quote):
    if value is None:
        return null
    s = str(value)
    if (s == "" or s == null or delimiter in s or quote in s or "\n" in s or "\r" in s or
            s != s.strip() or s.startswith("\\.")):
        return quote + s.replace(quote, quote + quote) + quote
    return s


def write_file(path, rows, opts):
    lines = []
    if opts["header"]:
        lines.append(opts["delimiter"].join(["id", "n", "t"]))
    for row in rows:
        if opts["format"] == "text":
            lines.append(opts["delimiter"].join(text_field(v, opts["delimiter"], opts["null"]) for v in row))
        else:
            lines.append(opts["delimiter"].join(csv_field(v, opts["delimiter"], opts["null"], opts["quote"])
                                                for v in row))
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write("".join(line + "\n" for line in lines))


def random_options(rng):
    fmt = rng.choice(["text", "csv"])
    opts = {"format": fmt, "header": rng.random() < 0.5}
    opts["delimiter"] = rng.choice(["\t", ",", ";", "|"] if fmt == "text" else [",", ";", "|", "\t"])
    if fmt == "text":
        opts["null"] = rng.choice(["\\N", "NULL", "<null>"])
        opts["quote"] = None
    else:
        opts["null"] = rng.choice(["", "NULL", "<null>"])
        opts["quote"] = rng.choice(['"', "'"])
    return opts


def option_map(path, opts):
    """The table's options as SQL literals, the defaults left out."""
    out = [("filename", quoted(path)), ("format", quoted(opts["format"]))]
    if opts["header"]:
        out.append(("header", "'true'"))
    if opts["delimiter"] != ("\t" if opts["format"] == "text" else ","):
        out.append(("delimiter", "E'\\t'" if opts["delimiter"] == "\t" else quoted(opts["delimiter"])))
    if opts["null"] != ("\\N" if opts["format"] == "text" else ""):
        out.append(("null", quoted(opts["null"])))
    if opts["quote"] not in (None, '"'):
        out.append(("quote", quoted(opts["quote"])))
    return out


def options_sql(path, opts):
    return ", ".join(name + " " + value for name, value in option_map(path, opts))


def alter_sql(old, new):
    """ALTER FOREIGN TABLE's OPTIONS from one set of options to another."""
    before, after = dict(old), dict(new)
    parts = ["DROP " + name for name, _ in old if name not in after]
    parts += ["SET %s %s" % (name, value) for name, value in new if name in before and before[name] != value]
    parts += ["ADD %s %s" % (name, value) for name, value in new if name not in before]
    return ", ".join(parts)


def readable(rows, opts):
    """The rows the reader gives back: in text, a value written as the NULL
    string reads as NULL (CSV quotes it)."""
    out = []
    for row in rows:
        if opts["format"] == "text":
            row = tuple(None if v is not None and text_field(v, opts["delimiter"], opts["null"]) == opts["null"]
                        else v for v in row)
        out.append(row)
    return sorted(out)


def rounds(dsadb, count, work):
    rng = random.Random(20261212)
    db = dsadb.connect()
    db.execute("CREATE EXTENSION file_fdw")
    db.execute("CREATE SERVER files FOREIGN DATA WRAPPER file_fdw")
    db.execute("CREATE TABLE base (id INTEGER PRIMARY KEY, label VARCHAR(20))")
    db.execute("INSERT INTO base VALUES " + ", ".join("(%d, 'b%d')" % (i, i) for i in range(0, 60, 3)))
    db.execute("CREATE TABLE copied (id INTEGER, n BIGINT, t TEXT)")
    for r in range(count):
        path = os.path.join(work, "round%d.dat" % r)
        opts = random_options(rng)
        rows = [random_row(rng, i) for i in range(rng.randint(0, 40))]
        write_file(path, rows, opts)
        name = "f%d" % r
        db.execute("CREATE FOREIGN TABLE %s (id INTEGER, n BIGINT, t TEXT) SERVER files OPTIONS (%s)"
                   % (name, options_sql(path, opts)))
        db.execute("CREATE VIEW v%d AS SELECT id, t FROM %s WHERE n > 0" % (r, name))
        for step in range(3):
            want = readable(rows, opts)
            context = (r, step, opts)
            check(db.execute("SELECT id, n, t FROM %s ORDER BY id" % name), want, context)
            check(db.execute("SELECT count(*), count(n), count(t) FROM %s" % name),
                  [(len(want), sum(1 for x in want if x[1] is not None),
                    sum(1 for x in want if x[2] is not None))], context)
            total = sum(x[1] for x in want if x[1] is not None) if any(x[1] is not None for x in want) else None
            check(db.execute("SELECT sum(n) FROM %s" % name), [(total,)], context)
            check(db.execute("SELECT id FROM %s WHERE t IS NULL ORDER BY id" % name),
                  [(x[0],) for x in want if x[2] is None], context)
            check(db.execute("SELECT f.id, b.label FROM %s f JOIN base b ON b.id = f.id ORDER BY f.id" % name),
                  [(x[0], "b%d" % x[0]) for x in want if x[0] % 3 == 0 and x[0] < 60], context)
            check(db.execute("SELECT id, t FROM v%d ORDER BY id" % r),
                  [(x[0], x[2]) for x in want if x[1] is not None and x[1] > 0], context)
            db.execute("DELETE FROM copied")
            db.execute("INSERT INTO copied SELECT * FROM %s" % name)
            check(db.execute("SELECT * FROM copied ORDER BY id"), want, context)
            for sql in ("INSERT INTO %s VALUES (1, 1, 'x')", "UPDATE %s SET n = 1", "DELETE FROM %s",
                        "TRUNCATE %s"):
                raises(dsadb, db, sql % name, "0A000")
            # The file changes: the same statements read it again.
            rows = [random_row(rng, i) for i in range(rng.randint(0, 40))]
            write_file(path, rows, opts)
        db.execute("DROP VIEW v%d" % r)
        if rng.random() < 0.4:
            db.execute("DROP FOREIGN TABLE %s" % name)
            continue
        # Another file, other options: ALTER FOREIGN TABLE ... OPTIONS.
        for change in range(2):
            new_opts = random_options(rng)
            other = path + ".%d" % change
            rows = [random_row(rng, i) for i in range(rng.randint(0, 20))]
            write_file(other, rows, new_opts)
            sql = alter_sql(option_map(path, opts), option_map(other, new_opts))
            db.execute("ALTER FOREIGN TABLE %s OPTIONS (%s)" % (name, sql))
            path, opts = other, new_opts
            check(db.execute("SELECT id, n, t FROM %s ORDER BY id" % name), readable(rows, opts),
                  (r, "altered", change, sql))
        db.execute("DROP FOREIGN TABLE %s" % name)
    db.close()


def fixed(dsadb, work):
    db = dsadb.connect()
    csv = os.path.join(work, "people.csv")
    with open(csv, "w") as f:
        f.write("id,name,score\n1,alice,10\n2,bob,\n3,\"c,d\",30\n")
    text = os.path.join(work, "people.txt")
    with open(text, "w") as f:
        f.write("1\talice\t10\n2\tbob\t\\N\n")

    # Wrappers and servers.
    raises(dsadb, db, "CREATE SERVER s FOREIGN DATA WRAPPER file_fdw", "42704")
    db.execute("CREATE FOREIGN DATA WRAPPER file_fdw HANDLER file_fdw_handler VALIDATOR file_fdw_validator")
    raises(dsadb, db, "CREATE FOREIGN DATA WRAPPER file_fdw", "42710")
    db.execute("CREATE EXTENSION IF NOT EXISTS file_fdw")
    db.execute("CREATE SERVER files FOREIGN DATA WRAPPER file_fdw OPTIONS (comment 'local files')")
    raises(dsadb, db, "CREATE SERVER files FOREIGN DATA WRAPPER file_fdw", "42710")
    db.execute("CREATE SERVER IF NOT EXISTS files FOREIGN DATA WRAPPER file_fdw")
    raises(dsadb, db, "CREATE SERVER s2 FOREIGN DATA WRAPPER nosuch", "42704")
    db.execute("ALTER SERVER files OPTIONS (SET comment 'files here', ADD owner 'me')")
    raises(dsadb, db, "ALTER SERVER files OPTIONS (ADD owner 'again')", "42710")
    raises(dsadb, db, "ALTER SERVER files OPTIONS (DROP nosuch)", "42704")
    raises(dsadb, db, "ALTER SERVER nosuch OPTIONS (ADD a 'b')", "42704")

    # Tables: options checked when made.
    db.execute("CREATE FOREIGN TABLE people (id INTEGER, name TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s, format 'csv', header 'true')" % quoted(csv))
    check(db.execute("SELECT * FROM people ORDER BY id"), [(1, "alice", 10), (2, "bob", None), (3, "c,d", 30)],
          "csv")
    check(db.execute("SELECT count(*), sum(score) FROM people"), [(3, 40)], "aggregates")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER nosuch OPTIONS (filename '/x')", "42704")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files", "HV002")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (filename '/x', format 'bogus')",
           "22023")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (filename '/x', bogus 'x')",
           "HV00D")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (filename '/x', header 'maybe')",
           "22023")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (filename '/x', delimiter '::')",
           "22023")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (filename '/x', filename '/y')",
           "42710")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER) SERVER files OPTIONS (program 'cat /x')", "0A000")
    raises(dsadb, db, "CREATE FOREIGN TABLE f (id INTEGER PRIMARY KEY) SERVER files OPTIONS (filename '/x')",
           "42809")
    raises(dsadb, db, "CREATE FOREIGN TABLE f AS SELECT 1", "0A000")
    db.execute("CREATE FOREIGN TABLE missing (id INTEGER) SERVER files OPTIONS (filename %s)"
               % quoted(os.path.join(work, "nosuch.csv")))
    raises(dsadb, db, "SELECT * FROM missing", None)
    db.execute("CREATE FOREIGN TABLE plain (id INTEGER, name TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s)" % quoted(text))
    check(db.execute("SELECT * FROM plain ORDER BY id"), [(1, "alice", 10), (2, "bob", None)], "text default")
    db.execute("CREATE FOREIGN TABLE short (id INTEGER, name TEXT) SERVER files OPTIONS (filename %s)"
               % quoted(text))
    raises(dsadb, db, "SELECT * FROM short", "22P04")
    db.execute("CREATE FOREIGN TABLE matched (id INTEGER, name TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s, format 'csv', header 'match')" % quoted(csv))
    check(db.execute("SELECT name FROM matched WHERE score IS NULL"), [("bob",)], "header match")
    db.execute("CREATE FOREIGN TABLE mismatched (id INTEGER, who TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s, format 'csv', header 'match')" % quoted(csv))
    raises(dsadb, db, "SELECT * FROM mismatched", "22P04")

    # Writes are refused; DROP TABLE and DROP FOREIGN TABLE keep to their kind.
    for sql, state in (("INSERT INTO people VALUES (4, 'x', 1)", "0A000"),
                       ("UPDATE people SET score = 1", "0A000"),
                       ("DELETE FROM people", "0A000"),
                       ("TRUNCATE people", "0A000"),
                       ("COPY people FROM %s (FORMAT csv, HEADER true)" % quoted(csv), "0A000"),
                       ("MERGE INTO people p USING (SELECT 1 AS id) s ON p.id = s.id "
                        "WHEN MATCHED THEN DELETE", "0A000"),
                       ("DROP TABLE people", "42809")):
        raises(dsadb, db, sql, state)
    db.execute("CREATE TABLE regular (id INTEGER)")
    raises(dsadb, db, "DROP FOREIGN TABLE regular", "42809")
    raises(dsadb, db, "ALTER FOREIGN TABLE regular OPTIONS (ADD filename '/x')", "42809")
    db.execute("DROP FOREIGN TABLE IF EXISTS nosuch")

    # SHOW CREATE TABLE, information_schema.
    ddl = db.execute("SHOW CREATE TABLE people")[0][1]
    check(ddl.startswith('CREATE FOREIGN TABLE "people"') and 'SERVER "files"' in ddl and
          "\"header\" 'true'" in ddl, True, ddl)
    check(db.execute("SELECT table_type, is_insertable_into FROM information_schema.tables "
                     "WHERE table_name = 'people'"), [("FOREIGN", "NO")], "information_schema")

    # Views, joins, subqueries, prepared statements and the file changing.
    db.execute("CREATE VIEW scored AS SELECT name FROM people WHERE score > 5")
    check(db.execute("SELECT * FROM scored ORDER BY name"), [("alice",), ("c,d",)], "view")
    check(db.execute("SELECT a.id, b.id FROM people a JOIN people b ON a.id < b.id ORDER BY 1, 2"),
          [(1, 2), (1, 3), (2, 3)], "self join")
    check(db.execute("SELECT id FROM plain WHERE id IN (SELECT id FROM people WHERE score > 15)"), [], "subquery")
    stmt = "SELECT count(*) FROM people WHERE score >= ?"
    check(db.execute(stmt, (10,)), [(2,)], "prepared")
    with open(csv, "w") as f:
        f.write("id,name,score\n1,alice,10\n2,bob,20\n3,carol,30\n4,dan,40\n")
    check(db.execute(stmt, (10,)), [(4,)], "prepared, file changed")
    check(db.execute("SELECT * FROM scored ORDER BY name"), [("alice",), ("bob",), ("carol",), ("dan",)],
          "view, file changed")

    # ALTER FOREIGN TABLE: options, columns, a new name.
    db.execute("ALTER FOREIGN TABLE plain OPTIONS (SET filename %s, ADD format 'csv', ADD header 'true')"
               % quoted(csv))
    check(db.execute("SELECT count(*) FROM plain"), [(4,)], "altered options")
    raises(dsadb, db, "ALTER FOREIGN TABLE plain OPTIONS (ADD filename '/x')", "42710")
    raises(dsadb, db, "ALTER FOREIGN TABLE plain OPTIONS (DROP nosuch)", "42704")
    raises(dsadb, db, "ALTER FOREIGN TABLE plain OPTIONS (SET format 'bogus')", "22023")
    check(db.execute("SELECT count(*) FROM plain"), [(4,)], "options unchanged after an error")
    db.execute("ALTER FOREIGN TABLE plain RENAME TO plain2")
    check(db.execute("SELECT max(score) FROM plain2"), [(40,)], "renamed")
    raises(dsadb, db, "SELECT * FROM plain", None)
    raises(dsadb, db, "INSERT INTO plain2 VALUES (9, 'x', 9)", "0A000")
    db.execute("ALTER TABLE plain2 ADD COLUMN extra TEXT")
    raises(dsadb, db, "SELECT * FROM plain2", "22P04")
    db.execute("ALTER TABLE plain2 DROP COLUMN extra")
    check(db.execute("SELECT count(*) FROM plain2"), [(4,)], "column dropped")

    # ROLLBACK takes back a foreign table, a server and an option change.
    db.execute("BEGIN")
    db.execute("CREATE SERVER more FOREIGN DATA WRAPPER file_fdw")
    db.execute("CREATE FOREIGN TABLE later (id INTEGER) SERVER more OPTIONS (filename '/x')")
    db.execute("ALTER FOREIGN TABLE people OPTIONS (SET filename '/nowhere')")
    db.execute("ROLLBACK")
    raises(dsadb, db, "SELECT * FROM later", None)
    raises(dsadb, db, "CREATE FOREIGN TABLE later (id INTEGER) SERVER more OPTIONS (filename '/x')", "42704")
    check(db.execute("SELECT count(*) FROM people"), [(4,)], "rolled back options")

    # User mappings.
    db.execute("CREATE USER MAPPING FOR CURRENT_USER SERVER files OPTIONS (user 'me', password 'secret')")
    raises(dsadb, db, "CREATE USER MAPPING FOR CURRENT_USER SERVER files", "42710")
    db.execute("CREATE USER MAPPING IF NOT EXISTS FOR CURRENT_USER SERVER files")
    db.execute("ALTER USER MAPPING FOR CURRENT_USER SERVER files OPTIONS (SET password 'other')")
    db.execute("CREATE USER MAPPING FOR PUBLIC SERVER files")
    raises(dsadb, db, "CREATE USER MAPPING FOR PUBLIC SERVER nosuch", "42704")
    db.execute("DROP USER MAPPING FOR PUBLIC SERVER files")
    raises(dsadb, db, "DROP USER MAPPING FOR PUBLIC SERVER files", "42704")
    db.execute("DROP USER MAPPING IF EXISTS FOR PUBLIC SERVER files")

    # Another wrapper's tables are made, not read.
    db.execute("CREATE FOREIGN DATA WRAPPER remote")
    db.execute("CREATE SERVER far FOREIGN DATA WRAPPER remote OPTIONS (host 'db.example', port '5432')")
    db.execute("CREATE FOREIGN TABLE away (id INTEGER) SERVER far OPTIONS (table_name 'elsewhere')")
    raises(dsadb, db, "SELECT * FROM away", "55000")
    raises(dsadb, db, "DROP FOREIGN DATA WRAPPER remote", "2BP01")
    db.execute("DROP FOREIGN DATA WRAPPER remote CASCADE")
    raises(dsadb, db, "SELECT * FROM away", None)

    # DROP FOREIGN TABLE a, b: all or nothing.
    db.execute("CREATE FOREIGN TABLE d1 (id INTEGER) SERVER files OPTIONS (filename '/x')")
    db.execute("CREATE FOREIGN TABLE d2 (id INTEGER) SERVER files OPTIONS (filename '/x')")
    raises(dsadb, db, "DROP FOREIGN TABLE d1, regular", "42809")
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name IN ('d1', 'd2')"), [(2,)],
          "list refused whole")
    db.execute("DROP FOREIGN TABLE d1, d2")
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name IN ('d1', 'd2')"), [(0,)],
          "list dropped")
    db.execute("CREATE TABLE r1 (x INTEGER)")
    db.execute("CREATE TABLE r2 (x INTEGER)")
    db.execute("DROP TABLE IF EXISTS r1, nosuch, r2")
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name IN ('r1', 'r2')"), [(0,)],
          "table list")

    # Only the owner reads files through new foreign tables.
    db.execute("CREATE USER visitor")
    db.execute("GRANT SELECT ON people TO visitor")
    db.execute("CREATE SCHEMA own AUTHORIZATION visitor")
    db.execute("SET SESSION AUTHORIZATION visitor")
    db.execute("CREATE TABLE own.notes (x INTEGER)")
    raises(dsadb, db, "CREATE FOREIGN TABLE own.mine (id INTEGER) SERVER files OPTIONS (filename '/etc/hostname')",
           "42501")
    check(db.execute("SELECT count(*) FROM people"), [(4,)], "granted read")
    raises(dsadb, db, "CREATE SERVER mine FOREIGN DATA WRAPPER file_fdw", "42501")
    raises(dsadb, db, "SELECT * FROM matched", "42501")
    raises(dsadb, db, "ALTER FOREIGN TABLE people OPTIONS (SET filename '/etc/hostname')", "42501")
    raises(dsadb, db, "CREATE FOREIGN TABLE mine (id INTEGER) SERVER files OPTIONS (filename '/etc/hostname')",
           "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")

    # DROP SERVER: RESTRICT refuses, CASCADE takes the tables and their views.
    raises(dsadb, db, "DROP SERVER files", "2BP01")
    raises(dsadb, db, "DROP EXTENSION file_fdw", "2BP01")
    db.execute("DROP SERVER files CASCADE")
    raises(dsadb, db, "SELECT * FROM people", None)
    raises(dsadb, db, "SELECT * FROM scored", None)
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_type = 'FOREIGN'"), [(0,)],
          "all dropped")
    db.execute("DROP EXTENSION file_fdw")
    raises(dsadb, db, "DROP EXTENSION file_fdw", "42704")
    db.execute("DROP EXTENSION IF EXISTS file_fdw")

    # In a schema: DROP SCHEMA ... CASCADE takes the foreign table.
    db.execute("CREATE EXTENSION file_fdw")
    db.execute("CREATE SERVER files FOREIGN DATA WRAPPER file_fdw")
    db.execute("CREATE SCHEMA imports")
    db.execute("CREATE FOREIGN TABLE imports.people (id INTEGER, name TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s, format 'csv', header 'true')" % quoted(csv))
    check(db.execute("SELECT count(*) FROM imports.people"), [(4,)], "schema")
    db.execute("DROP SCHEMA imports CASCADE")
    db.execute("CREATE TABLE people (id INTEGER)")
    db.execute("INSERT INTO people VALUES (7)")
    check(db.execute("SELECT * FROM people"), [(7,)], "a base table of the name")
    db.close()

    # A live database keeps them.
    live = os.path.join(work, "live")
    db = dsadb.connect(live=live)
    db.execute("CREATE EXTENSION file_fdw")
    db.execute("CREATE SERVER files FOREIGN DATA WRAPPER file_fdw")
    db.execute("CREATE FOREIGN TABLE people (id INTEGER, name TEXT, score INTEGER) SERVER files "
               "OPTIONS (filename %s, format 'csv', header 'true')" % quoted(csv))
    db.close()
    snap = os.path.join(work, "snap.db")
    db = dsadb.connect(live=live)
    check(db.execute("SELECT sum(score) FROM people"), [(100,)], "reopened")
    raises(dsadb, db, "INSERT INTO people VALUES (5, 'e', 50)", "0A000")
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        check(opened.execute("SELECT count(*) FROM people"), [(4,)], "snapshot")
        opened.close()


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    work = tempfile.mkdtemp(prefix="dsadb-fdw-")
    try:
        rounds(dsadb, count, work)
        fixed(dsadb, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("foreign tables: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
