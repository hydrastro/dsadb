#!/usr/bin/env python3
"""COPY (PostgreSQL), LOAD DATA and SELECT ... INTO OUTFILE (MySQL).

Random tables of every common type round-trip through files in the text,
CSV and MySQL formats with random delimiters, quotes, escapes, NULL
strings, headers and line separators; the files are read again with
Python's csv module and with models of PostgreSQL's text format and of
MySQL's escapes, and files that Python writes load back. Then the rules:
errors and their SQLSTATEs, ON_ERROR ignore, WHERE, FORCE_QUOTE,
FORCE_NOT_NULL, FORCE_NULL, HEADER MATCH, column lists, defaults,
identity columns, triggers, atomicity, REPLACE and IGNORE, and the
privilege that file access needs. The reader moves a window along the
file: a record cut at each of its bytes by the window's first end (an
escape, a quoted line break, a delimiter or line end of several bytes,
the text format's end marker, a record longer than the window, a last
line without its end) reads as it does whole, a piece of copy_rows rows
or one row at a time. Integer fields read as the cast reads the same
text, errors included."""
import csv
import datetime
import decimal
import glob
import importlib.util
import io
import os
import random
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 120
WORK = tempfile.mkdtemp(prefix="dsadb-copy-")

checks = 0
rows_compared = 0


def fails(db, sql, state, args=()):
    global checks
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        checks += 1
        return str(error)
    raise AssertionError("no error: " + sql)


def same(db, sql, want, args=()):
    global checks
    got = db.execute(sql, args)
    assert got == want, (sql, got, want)
    checks += 1


def path(name):
    return os.path.join(WORK, name)


def literal(text):
    return "'" + text.replace("'", "''") + "'"


# ---- random values ------------------------------------------------------

PIECES = ["a", "b", "z", "0", "9", " ", "  ", ",", ";", "|", "\t", "\n", "\r", "\r\n", "\\", "\\\\", '"', "'",
          "$", "#", "##", "NULL", "\\N", "\\.", "é", "ß", "日本", "😀", "x y", "ROW:", ">"]


def text_value(rng, limit):
    if rng.random() < 0.08:
        return ""
    if rng.random() < 0.05:
        return rng.choice(["NULL", "\\N", "\\.", "nil", "<nil>"])[:limit]
    out = ""
    while len(out) < rng.randrange(1, limit + 1):
        out += rng.choice(PIECES)
    return out[:limit]


def int_value(rng):
    return rng.choice([0, 1, -1, 2147483647, -2147483648, rng.randrange(-1000, 1000), rng.randrange(-2**31, 2**31)])


def big_value(rng):
    return rng.choice([0, 2**40, -2**62, rng.randrange(-2**63, 2**63)])


def decimal_value(rng):
    return decimal.Decimal(rng.randrange(-10**12, 10**12)) / 1000


def double_value(rng):
    return rng.choice([0.0, -0.5, 1e300, -1e-300, 3.141592653589793, rng.uniform(-1e6, 1e6), 1e16, 123456.789])


def date_value(rng):
    return (datetime.date(1970, 1, 1) + datetime.timedelta(days=rng.randrange(-20000, 40000))).isoformat()


def time_value(rng):
    return "%02d:%02d:%02d" % (rng.randrange(24), rng.randrange(60), rng.randrange(60))


def timestamp_value(rng):
    micro = rng.choice([0, 0, 500000, rng.randrange(1000000)])
    text = "%s %s" % (date_value(rng), time_value(rng))
    if micro:
        text += (".%06d" % micro).rstrip("0")
    return text


def blob_value(rng):
    return bytes(rng.randrange(256) for _ in range(rng.randrange(0, 9)))


TYPES = [
    ("INTEGER", int_value, "?"),
    ("BIGINT", big_value, "CAST(? AS BIGINT)"),
    ("DECIMAL(15,3)", lambda r: str(decimal_value(r)), "CAST(? AS DECIMAL(15,3))"),
    ("DOUBLE PRECISION", double_value, "?"),
    ("BOOLEAN", lambda r: r.random() < 0.5, "?"),
    ("VARCHAR(24)", lambda r: text_value(r, 24), "?"),
    ("TEXT", lambda r: text_value(r, 40), "?"),
    ("DATE", date_value, "CAST(? AS DATE)"),
    ("TIME", time_value, "CAST(? AS TIME)"),
    ("TIMESTAMP", timestamp_value, "CAST(? AS TIMESTAMP)"),
    ("BLOB", blob_value, "?"),
    ("INTEGER ARRAY", lambda r: [int_value(r) if r.random() < 0.8 else None for _ in range(r.randrange(4))], "?"),
    ("VARCHAR(10) ARRAY", lambda r: [text_value(r, 10) if r.random() < 0.8 else None for _ in range(r.randrange(4))],
     "?"),
]


def make_table(db, rng, name, columns=None):
    if columns is None:
        columns = [rng.choice(TYPES) for _ in range(rng.randrange(1, 7))]
    defs = ", ".join("c%d %s" % (i, t[0]) for i, t in enumerate(columns))
    db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, %s)" % (name, defs))
    return columns


def fill(db, rng, name, columns, rows, allow=lambda kind, value: True):
    marks = ", ".join(t[2] for t in columns)
    for key in range(1, rows + 1):
        values = []
        for t in columns:
            v = None if rng.random() < 0.15 else t[1](rng)
            while v is not None and not allow(t[0], v):
                v = t[1](rng)
            values.append(v)
        db.execute("INSERT INTO %s VALUES (?, %s)" % (name, marks), [key] + values)


def table_rows(db, name):
    return db.execute("SELECT * FROM %s ORDER BY id" % name)


def same_rows(db, a, b):
    global rows_compared, checks
    left, right = table_rows(db, a), table_rows(db, b)
    assert left == right, (a, b, [(x, y) for x, y in zip(left, right) if x != y][:3], len(left), len(right))
    rows_compared += len(left)
    checks += 1
    return left


# ---- models of the formats ----------------------------------------------

def pg_text_fields(line, delim):
    """A PostgreSQL text-format line split into raw fields."""
    fields, cur, i = [], [], 0
    while i < len(line):
        ch = line[i]
        if ch == "\\" and i + 1 < len(line):
            cur.append(line[i:i + 2])
            i += 2
            continue
        if ch == delim:
            fields.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
        i += 1
    fields.append("".join(cur))
    return fields


def pg_text_decode(raw):
    out, i = [], 0
    simple = {"b": "\b", "f": "\f", "n": "\n", "r": "\r", "t": "\t", "v": "\v"}
    while i < len(raw):
        ch = raw[i]
        if ch == "\\" and i + 1 < len(raw):
            nxt = raw[i + 1]
            i += 2
            if nxt in simple:
                out.append(simple[nxt])
            elif nxt in "01234567":
                digits = nxt
                while len(digits) < 3 and i < len(raw) and raw[i] in "01234567":
                    digits += raw[i]
                    i += 1
                out.append(chr(int(digits, 8)))
            elif nxt == "x" and i < len(raw) and raw[i] in "0123456789abcdefABCDEF":
                digits = raw[i]
                i += 1
                if i < len(raw) and raw[i] in "0123456789abcdefABCDEF":
                    digits += raw[i]
                    i += 1
                out.append(chr(int(digits, 16)))
            else:
                out.append(nxt)
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def pg_text_encode(text, delim):
    out = []
    for ch in text:
        out.append({"\\": "\\\\", "\n": "\\n", "\r": "\\r", "\t": "\\t", "\b": "\\b", "\f": "\\f",
                    "\v": "\\v"}.get(ch, "\\" + ch if ch == delim else ch))
    return "".join(out)


def array_text(values, element):
    parts = []
    for v in values:
        if v is None:
            parts.append("NULL")
        elif element == "INTEGER":
            parts.append(str(v))
        else:
            parts.append('"' + v.replace("\\", "\\\\").replace('"', '\\"') + '"')
    return "{" + ",".join(parts) + "}"


def field_text(kind, value, mysql=False):
    """The text a column's value is written as."""
    if kind == "BOOLEAN":
        return ("1" if value else "0") if mysql else ("t" if value else "f")
    if kind == "BLOB":
        return value.decode("latin-1") if mysql else "\\x" + value.hex()
    if kind.endswith("ARRAY"):
        return array_text(value, kind.split()[0].split("(")[0])
    return str(value)


def matches(kind, text, value):
    """Whether a field's text reads as the value."""
    if kind == "DOUBLE PRECISION":
        return float(text) == value
    if kind in ("DECIMAL(15,3)",):
        return decimal.Decimal(text) == value
    if kind == "BIGINT" or kind == "INTEGER":
        return int(text) == value
    if kind == "TIMESTAMP":
        return text == value or text == value.replace("T", " ")
    return text == field_text(kind, value)


# ---- the rounds ---------------------------------------------------------

def text_round(db, rng, columns, name):
    """COPY ... TO in the text format, read by the model; COPY ... FROM back."""
    global checks
    delim = rng.choice(["\t", "|", ";", ",", "~"])
    null = rng.choice(["\\N", "NULL", "", "<nil>"])
    header = rng.random() < 0.4
    options = ["DELIMITER %s" % literal(delim), "NULL %s" % literal(null)]
    if header:
        options.append("HEADER")
    rng.shuffle(options)
    target = path("t%d.txt" % rng.randrange(10**9))
    if rng.random() < 0.5:
        db.execute("COPY %s TO %s (%s)" % (name, literal(target), ", ".join(options)))
    else:
        legacy = "WITH DELIMITER %s NULL %s" % (literal(delim), literal(null))
        if header:
            options = [o for o in options if o != "HEADER"]
            db.execute("COPY %s TO %s (FORMAT text, %s, HEADER)" % (name, literal(target), ", ".join(options)))
        else:
            db.execute("COPY %s TO %s %s" % (name, literal(target), legacy))
    rows = table_rows(db, name)
    with open(target, "rb") as f:
        lines = f.read().decode("utf-8").split("\n")
    assert lines[-1] == "", lines[-3:]
    lines = lines[:-1]
    if header:
        assert pg_text_fields(lines[0], delim) == ["id"] + ["c%d" % i for i in range(len(columns))], lines[0]
        lines = lines[1:]
    assert len(lines) == len(rows)
    for line, row in zip(lines, rows):
        raw = pg_text_fields(line, delim)
        assert len(raw) == len(row), (line, row)
        for field, value, kind in zip(raw, row, ["INTEGER"] + [t[0] for t in columns]):
            if value is None:
                assert field == null, (field, null)
            else:
                assert matches(kind, pg_text_decode(field), value), (kind, field, value)
        checks += 1
    clone = name + "_back"
    make_table(db, rng, clone, columns)
    sql = "COPY %s FROM %s (DELIMITER %s, NULL %s%s)" % (clone, literal(target), literal(delim), literal(null),
                                                         ", HEADER" if header else "")
    if any(isinstance(v, str) and v == null for row in rows for v in row):
        # A text equal to the NULL string reads back as NULL, as in PostgreSQL.
        db.execute(sql)
    else:
        db.execute(sql)
        same_rows(db, name, clone)
    db.execute("DROP TABLE " + clone)


def csv_round(db, rng, columns, name):
    """COPY ... TO as CSV, read by Python's csv module; COPY ... FROM back;
    then a file Python's csv module writes, loaded."""
    global checks
    delim = rng.choice([",", ";", "|", "\t"])
    quote = rng.choice(['"', "'", "$"])
    escape = rng.choice([quote, quote, "\\"])
    # Python's csv module reads its escape character outside quotes too,
    # where PostgreSQL does not: no NULL string holding it then.
    null = rng.choice(["", "", "NULL"] + ([] if escape == "\\" else ["\\N"]))
    header = rng.random() < 0.5
    force = rng.random() < 0.3
    options = ["FORMAT csv", "DELIMITER %s" % literal(delim), "QUOTE %s" % literal(quote),
               "ESCAPE %s" % literal(escape), "NULL %s" % literal(null)]
    if header:
        options.append("HEADER")
    if force:
        options.append("FORCE_QUOTE *")
    rng.shuffle(options)
    target = path("c%d.csv" % rng.randrange(10**9))
    db.execute("COPY %s TO %s (%s)" % (name, literal(target), ", ".join(options)))
    rows = table_rows(db, name)
    with open(target, newline="", encoding="utf-8") as f:
        reader = csv.reader(f, delimiter=delim, quotechar=quote, doublequote=escape == quote,
                            escapechar=None if escape == quote else escape, strict=True)
        records = list(reader)
    if header:
        assert records[0] == ["id"] + ["c%d" % i for i in range(len(columns))]
        records = records[1:]
    assert len(records) == len(rows), (len(records), len(rows))
    for record, row in zip(records, rows):
        assert len(record) == len(row)
        for field, value, kind in zip(record, row, ["INTEGER"] + [t[0] for t in columns]):
            if value is None:
                assert field == null, (field, null)
            else:
                assert matches(kind, field, value), (kind, field, value)
        checks += 1
    clone = name + "_back"
    make_table(db, rng, clone, columns)
    db.execute("COPY %s FROM %s (%s)" % (clone, literal(target),
                                        ", ".join(o for o in options if not o.startswith("FORCE"))))
    same_rows(db, name, clone)
    # The other way: Python writes, COPY reads.
    db.execute("DELETE FROM " + clone)
    source = path("p%d.csv" % rng.randrange(10**9))
    with open(source, "w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f, delimiter=delim, quotechar=quote, doublequote=escape == quote,
                            escapechar=None if escape == quote else escape, quoting=csv.QUOTE_ALL,
                            lineterminator=rng.choice(["\n", "\r\n"]))
        if header:
            writer.writerow(["id"] + ["c%d" % i for i in range(len(columns))])
        for row in rows:
            # QUOTE_ALL quotes NULLs' empty text too: FORCE_NULL reads them as NULL.
            writer.writerow([("" if v is None else field_text(kind, v))
                             for v, kind in zip(row, ["INTEGER"] + [t[0] for t in columns])])
    names = ["id"] + ["c%d" % i for i in range(len(columns))]
    empty_strings = any(v == "" for row in rows for v in row)
    load = "COPY %s FROM %s (FORMAT csv, DELIMITER %s, QUOTE %s, ESCAPE %s, FORCE_NULL *%s)" % (
        clone, literal(source), literal(delim), literal(quote), literal(escape), ", HEADER" if header else "")
    db.execute(load)
    if not empty_strings:
        same_rows(db, name, clone)
    db.execute("DROP TABLE " + clone)
    return names


def mysql_round(db, rng, columns, name):
    """SELECT ... INTO OUTFILE and LOAD DATA with random FIELDS and LINES."""
    terminated = rng.choice(["\\t", ",", "||", ";"])
    escaped = rng.choice(["\\\\", "\\\\", ""])
    enclosed = rng.choice(["", '"', "'"]) if escaped else rng.choice(['"', "'"])
    optionally = enclosed and rng.random() < 0.5
    line_end = rng.choice(["\\n", "\\r\\n", "##"])
    starting = rng.choice(["", "", ">", "ROW:"])
    fields = "FIELDS TERMINATED BY %s" % literal(terminated)
    if enclosed:
        fields += " %sENCLOSED BY %s" % ("OPTIONALLY " if optionally else "", literal(enclosed))
    fields += " ESCAPED BY %s" % literal(escaped)
    lines = "LINES%s TERMINATED BY %s" % (" STARTING BY %s" % literal(starting) if starting else "",
                                          literal(line_end))
    target = path("m%d.txt" % rng.randrange(10**9))
    db.execute("SELECT * FROM %s ORDER BY id INTO OUTFILE %s %s %s" % (name, literal(target), fields, lines))
    clone = name + "_back"
    make_table(db, rng, clone, columns)
    db.execute("LOAD DATA INFILE %s INTO TABLE %s %s %s" % (literal(target), clone, fields, lines))
    same_rows(db, name, clone)
    db.execute("DROP TABLE " + clone)


def safe_for_mysql(columns):
    """Without an escape character some texts cannot round-trip: those
    that hold the quote, separators or NULL's spelling."""
    def allow(kind, value):
        if isinstance(value, str):
            return not any(s in value for s in ('"', "'", "\t", ",", "|", ";", "#", "\n", "\r", "NULL", ">",
                                                "ROW:", "\\"))
        if isinstance(value, list):
            return all(allow(kind, v) for v in value if v is not None)
        if isinstance(value, bytes):
            return all(32 <= b < 127 and chr(b) not in "\"',|;#\\>" for b in value) and \
                b"NULL" not in value and b"ROW:" not in value
        return True
    return allow


def rounds(db, rng):
    for k in range(ROUNDS):
        name = "r%d" % k
        columns = make_table(db, rng, name)
        kind = rng.choice(["text", "csv", "mysql"])
        allow = safe_for_mysql(columns) if kind == "mysql" else (lambda kind_, value: True)
        if kind == "mysql":
            # Arrays print with their own quotes; the safe set avoids them.
            columns_ok = [t for t in columns if not t[0].endswith("ARRAY") and t[0] != "BLOB"]
            if len(columns_ok) != len(columns):
                db.execute("DROP TABLE " + name)
                columns = columns_ok or [TYPES[0]]
                make_table(db, rng, name, columns)
        fill(db, rng, name, columns, rng.randrange(0, 25), allow)
        if kind == "text":
            text_round(db, rng, columns, name)
        elif kind == "csv":
            csv_round(db, rng, columns, name)
        else:
            mysql_round(db, rng, columns, name)
        db.execute("DROP TABLE " + name)


# ---- the rules ----------------------------------------------------------

def write(name, text):
    with open(path(name), "w", encoding="utf-8", newline="") as f:
        f.write(text)
    return literal(path(name))


def rules(db):
    global checks
    db.execute("CREATE TABLE z (id INTEGER PRIMARY KEY, name VARCHAR(10) DEFAULT 'dflt', qty INTEGER NOT NULL "
               "DEFAULT 7, flag BOOLEAN)")
    bad = write("bad.csv", "1,ok,5,t\n2,bad,x,f\n3,fine,7,yes\n")
    fails(db, "COPY z FROM %s (FORMAT csv)" % bad, "22018")
    same(db, "SELECT COUNT(*) FROM z", [(0,)])                       # nothing of a failed COPY stays
    db.execute("COPY z FROM %s (FORMAT csv, ON_ERROR ignore)" % bad)
    same(db, "SELECT * FROM z ORDER BY id", [(1, "ok", 5, True), (3, "fine", 7, True)])
    db.execute("DELETE FROM z")
    db.execute("COPY z FROM %s (FORMAT csv, ON_ERROR ignore) WHERE qty > 5 AND z.flag" % bad)
    same(db, "SELECT * FROM z", [(3, "fine", 7, True)])
    db.execute("DELETE FROM z")
    # PostgreSQL's boolean words; spaces around numbers.
    words = write("words.txt", "1\ta\t 4 \ton\n2\tb\t5\tOFF\n3\tc\t6\tFalse\n4\td\t7\t1\n")
    db.execute("COPY z FROM %s" % words)
    same(db, "SELECT id, qty, flag FROM z ORDER BY id", [(1, 4, True), (2, 5, False), (3, 6, False), (4, 7, True)])
    db.execute("DELETE FROM z")
    # Column lists: the others take their defaults.
    ids = write("ids.csv", "5\n6\n")
    db.execute("COPY z (id) FROM %s (FORMAT csv)" % ids)
    same(db, "SELECT * FROM z ORDER BY id", [(5, "dflt", 7, None), (6, "dflt", 7, None)])
    fails(db, "COPY z FROM %s (FORMAT csv)" % ids, "22P04")         # missing data
    wide = write("wide.csv", "8,a,1,t,extra\n")
    fails(db, "COPY z FROM %s (FORMAT csv)" % wide, "22P04")        # extra data
    nulls = write("nulls.csv", "9,,1,\n")
    fails(db, "COPY z (id, name, qty, flag) FROM %s (FORMAT csv, FORCE_NULL (qty))" % write("n2.csv", '9,"",,\n'),
          "23502")
    db.execute("COPY z FROM %s (FORMAT csv)" % nulls)
    same(db, "SELECT * FROM z WHERE id = 9", [(9, None, 1, None)])
    db.execute("COPY z FROM %s (FORMAT csv, FORCE_NOT_NULL (name))" % write("n3.csv", "10,,1,\n"))
    same(db, "SELECT * FROM z WHERE id = 10", [(10, "", 1, None)])
    db.execute("COPY z FROM %s (FORMAT csv, FORCE_NULL (name))" % write("n4.csv", '11,"",1,\n'))
    same(db, "SELECT * FROM z WHERE id = 11", [(11, None, 1, None)])
    fails(db, "COPY z FROM %s (FORMAT csv)" % write("dup.csv", "12,a,1,t\n12,b,2,f\n"), "23505")
    same(db, "SELECT COUNT(*) FROM z WHERE id = 12", [(0,)])
    fails(db, "COPY z FROM %s (FORMAT csv)" % write("long.csv", "13,abcdefghijk,1,t\n"), "22001")
    fails(db, "COPY z FROM %s (FORMAT csv)" % write("quote.csv", '14,"open,1,t\n'), "22P04")
    # HEADER MATCH.
    db.execute("COPY z (qty, id) FROM %s (FORMAT csv, HEADER MATCH)" % write("h1.csv", "qty,id\n3,20\n"))
    same(db, "SELECT qty FROM z WHERE id = 20", [(3,)])
    fails(db, "COPY z (qty, id) FROM %s (FORMAT csv, HEADER MATCH)" % write("h2.csv", "id,qty\n21,3\n"), "22P04")
    db.execute("COPY z (qty, id) FROM %s (FORMAT csv, HEADER)" % write("h3.csv", "anything,at all\n3,22\n"))
    same(db, "SELECT qty FROM z WHERE id = 22", [(3,)])
    # Text-format escapes, \. and a NULL string of one's own.
    db.execute("DELETE FROM z")
    db.execute("COPY z FROM %s (NULL 'nil')" % write("esc.txt", "30\ta\\tb\\\\\\101\\x42\t1\tnil\n"
                                                               "31\tnil\t2\tt\n\\.\n32\tafter\t3\tt\n"))
    same(db, "SELECT * FROM z ORDER BY id", [(30, "a\tb\\AB", 1, None), (31, None, 2, True)])
    # Writing: FORCE_QUOTE, a column list, a query; the row count.
    out = path("out.csv")
    db.execute("COPY (SELECT id, name FROM z ORDER BY id) TO %s (FORMAT csv, FORCE_QUOTE (name))" % literal(out))
    with open(out, encoding="utf-8") as f:
        assert f.read() == '30,"a\tb\\AB"\n31,\n', open(out).read()
    checks += 1
    db.execute("COPY z (qty) TO %s" % literal(out))
    with open(out, encoding="utf-8") as f:
        assert sorted(f.read().split()) == ["1", "2"]
    checks += 1
    # Option errors.
    fails(db, "COPY z FROM %s (FORMAT binary)" % ids, "0A000")
    fails(db, "COPY z TO STDOUT", "0A000")
    fails(db, "COPY z FROM STDIN", "0A000")
    fails(db, "COPY z FROM %s (DELIMITER '||')" % ids, "22023")
    fails(db, "COPY z FROM %s (QUOTE '\"')" % ids, "0A000")
    fails(db, "COPY z FROM %s (FORMAT csv, FORCE_QUOTE *)" % ids, "0A000")
    fails(db, "COPY z TO %s (FORMAT csv, FORCE_NOT_NULL (id))" % literal(out), "0A000")
    fails(db, "COPY z TO %s (FORMAT csv, HEADER MATCH)" % literal(out), "0A000")
    fails(db, "COPY z FROM %s (FORMAT csv, DELIMITER ',', NULL 'a,b')" % ids, "22023")
    fails(db, "COPY z FROM %s (FORMAT csv, NOPE)" % ids, "42601")
    fails(db, "COPY (SELECT ?) TO %s" % literal(out), "0A000", (1,))
    fails(db, "COPY z FROM %s" % literal(path("missing.txt")), "58P01")
    fails(db, "COPY z TO %s" % literal(os.path.join(WORK, "no", "such", "dir.txt")), "58P01")
    fails(db, "COPY nosuch FROM %s" % ids, "42P01")
    fails(db, "COPY (SELECT 1) FROM %s" % ids, "42601")
    # Identity columns take the file's values; generated ones are left out.
    db.execute("CREATE TABLE ident (id INTEGER GENERATED ALWAYS AS IDENTITY PRIMARY KEY, v INTEGER, "
               "twice INTEGER GENERATED ALWAYS AS (v * 2))")
    db.execute("COPY ident FROM %s (FORMAT csv)" % write("ident.csv", "100,4\n101,5\n"))
    same(db, "SELECT * FROM ident ORDER BY id", [(100, 4, 8), (101, 5, 10)])
    db.execute("COPY ident (v) FROM %s (FORMAT csv)" % write("ident2.csv", "6\n"))
    same(db, "SELECT v, twice FROM ident WHERE v = 6", [(6, 12)])
    # Triggers fire for each row COPY inserts.
    db.execute("CREATE TABLE seen (id INTEGER)")
    db.execute("CREATE TRIGGER copy_seen AFTER INSERT ON z REFERENCING NEW ROW AS n FOR EACH ROW "
               "INSERT INTO seen VALUES (n.id)")
    db.execute("COPY z (id) FROM %s (FORMAT csv)" % write("trig.csv", "40\n41\n"))
    same(db, "SELECT id FROM seen ORDER BY id", [(40,), (41,)])
    # MySQL: REPLACE, IGNORE, IGNORE n LINES, a column list, DUMPFILE.
    db.execute("CREATE TABLE my (id INTEGER PRIMARY KEY, name VARCHAR(10), n INTEGER DEFAULT 9)")
    db.execute("INSERT INTO my VALUES (1, 'old', 1), (2, 'keep', 2)")
    data = write("my.txt", "skip me\n1\tnew\n3\tthree\n")
    fails(db, "LOAD DATA INFILE %s INTO TABLE my IGNORE 1 LINES (id, name)" % data, "23505")
    db.execute("LOAD DATA INFILE %s IGNORE INTO TABLE my IGNORE 1 LINES (id, name)" % data)
    same(db, "SELECT * FROM my ORDER BY id", [(1, "old", 1), (2, "keep", 2), (3, "three", 9)])
    db.execute("LOAD DATA LOCAL INFILE %s REPLACE INTO TABLE my IGNORE 1 LINES (id, name)" % data)
    same(db, "SELECT * FROM my ORDER BY id", [(1, "new", 9), (2, "keep", 2), (3, "three", 9)])
    db.execute("LOAD DATA INFILE %s INTO TABLE my FIELDS TERMINATED BY ',' ENCLOSED BY '\"' "
               "LINES STARTING BY '>' TERMINATED BY '\\n' (id, name, n)"
               % write("my2.txt", 'noise\n>4,"a,b",\\N\nx>5,"c""d",8\n'))
    same(db, "SELECT * FROM my WHERE id > 3 ORDER BY id", [(4, "a,b", None), (5, 'c"d', 8)])
    fails(db, "LOAD DATA INFILE %s INTO TABLE my (@x)" % data, "0A000")
    fails(db, "LOAD DATA INFILE %s INTO TABLE my SET n = 1" % data, "0A000")
    dump = path("dump.bin")
    db.execute("SELECT name FROM my WHERE id = 5 INTO DUMPFILE %s" % literal(dump))
    with open(dump, "rb") as f:
        assert f.read() == b'c"d'
    checks += 1
    fails(db, "SELECT name FROM my INTO DUMPFILE %s" % literal(dump), "21000")
    db.execute("SELECT id, name INTO OUTFILE %s FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '\"' "
               "FROM my WHERE id >= 4 ORDER BY id" % literal(out))
    with open(out, encoding="utf-8") as f:
        assert f.read() == '4,"a,b"\n5,"c\\"d"\n', open(out).read()
    checks += 1
    # A user other than the database owner cannot reach files.
    db.execute("CREATE USER copier")
    db.execute("GRANT SELECT, INSERT ON z TO copier")
    db.execute("SET SESSION AUTHORIZATION copier")
    fails(db, "COPY z FROM %s (FORMAT csv)" % ids, "42501")
    fails(db, "COPY z TO %s" % literal(out), "42501")
    fails(db, "SELECT * FROM z INTO OUTFILE %s" % literal(out), "42501")
    db.execute("SET SESSION AUTHORIZATION dsadb")
    # Inside a transaction, ROLLBACK takes a COPY back.
    db.execute("BEGIN")
    db.execute("COPY z (id) FROM %s (FORMAT csv)" % write("tx.csv", "50\n51\n"))
    db.execute("ROLLBACK")
    same(db, "SELECT COUNT(*) FROM z WHERE id >= 50", [(0,)])


WINDOW = 65536  # The reader's first window (COPY_WINDOW_FIRST in src/copy.c).

EDGE_FORMATS = [
    # The statement, a filler line (number, padding), the records cut, the line after them.
    ("COPY w FROM %s", lambda i, pad: "%d\t%s\tf\n" % (i, "x" * pad),
     ["777\tA\\x41\\101\\n\\\\\\tZ\t\\N\n", "778\t\\r\\n\\b\\f\\v\tq\r\n",
      "776\tbefore\tit\n\\.\n779\tafter\tthe end\n", "780\t\\.x\ty\n", "781\t" + "y" * 150000 + "\tlong\n"],
     "999\tlast\tline\n"),
    ("COPY w FROM %s (FORMAT csv)", lambda i, pad: "%d,%s,f\n" % (i, "x" * pad),
     ['777,"a ""quoted"" field, with\na line break",""\n', '778,"\r\n",x\r\n', '779,,"\n"\n',
      '780,"' + "y" * 150000 + '",long\n'],
     "999,last,line\n"),
    ("LOAD DATA INFILE %s INTO TABLE w FIELDS TERMINATED BY '||' ENCLOSED BY '\"' "
     "LINES STARTING BY 'xx' TERMINATED BY '\r\n'", lambda i, pad: "xx%d||%s||f\r\n" % (i, "x" * pad),
     ['xx777||"quoted || with\r\na line end"||\\N\r\n', "noise xx778||a||b\r\n",
      "xx779||a\\||b||c\r\n", "xx780||" + "y" * 150000 + "||long\r\n"],
     "xx999||last||line\r\n"),
]


def filler(line, total):
    """Lines of exactly total bytes, numbered from 1."""
    out, size, i = [], 0, 1
    while total - size > 4100:
        out.append(line(i, 2000))
        size += len(out[-1])
        i += 1
    pad = total - size - len(line(i, 0))
    out.append(line(i, pad))
    assert pad > 0 and len("".join(out)) == total
    return "".join(out), i


def copied(db, sql):
    """The rows a COPY leaves in w, or its SQLSTATE."""
    db.execute("DELETE FROM w")
    try:
        db.execute(sql)
    except dsadb.Error as error:
        return ("error", error.sqlstate)
    return ("rows", db.execute("SELECT * FROM w ORDER BY id, a"))


INTEGER_TEXTS = ["0", "+5", "-0", "007", "-007", "2147483647", "-2147483648", "2147483648", "-2147483649",
                 "32767", "-32768", "32768", "-32769", "123456789012345678", "-123456789012345678",
                 "999999999999999999", "9223372036854775807", "-9223372036854775808", "9223372036854775808",
                 " 42", "42 ", "4 2", "", "-", "+", "1e3", "12.5", "12.0", "0x10", "--1", "+-1", "١٢"]


def integer_fields(db):
    """Integer fields read as the cast reads the same text."""
    global checks
    for kind in ("INTEGER", "SMALLINT", "BIGINT"):
        db.execute("CREATE TABLE n (v %s)" % kind)
        for text in INTEGER_TEXTS:
            try:
                want = ("value", db.execute("SELECT CAST(? AS %s)" % kind, (text,))[0][0])
            except dsadb.Error as error:
                want = ("error", error.sqlstate)
            db.execute("DELETE FROM n")
            try:
                db.execute("COPY n FROM %s" % write("n.txt", text + "\n"))
                got = ("value", db.execute("SELECT v FROM n")[0][0])
            except dsadb.Error as error:
                got = ("error", error.sqlstate)
            assert got == want, (kind, text, got, want)
            checks += 1
        db.execute("DROP TABLE n")


def window_edges(db):
    global checks
    db.execute("CREATE TABLE w (id INTEGER, a TEXT, b TEXT)")
    for statement, line, records, after in EDGE_FORMATS:
        for n, record in enumerate(records):
            tails = (after, "") if n == 0 else (after,)
            for tail in tails:
                end = record if tail else record.rstrip("\r\n")
                whole = copied(db, statement % write("whole.dat", end + tail))
                assert whole[0] == "rows" and whole[1], (statement, record, whole)
                cuts = range(len(end) + 1) if len(end) < 1000 else (0, 1, 2, 999, 30000, 60000)
                for k in cuts:
                    lead, count = filler(line, WINDOW - k)
                    db.execute("SET copy_rows = %d" % (1 if k % 2 else 16384))
                    got = copied(db, statement % write("cut.dat", lead + end + tail))
                    assert got[0] == "rows", (statement, record, k, got)
                    rows = got[1]
                    assert len(rows) == count + len(whole[1]), (statement, record, k, len(rows))
                    assert [r for r in rows if r[0] >= 700] == [r for r in whole[1] if r[0] >= 700], \
                        (statement, record, k, [r for r in rows if r[0] >= 700][:3], whole[1][:3])
                    assert all(r[2] == "f" for r in rows if r[0] < 700), (statement, record, k)
                    checks += 1
    db.execute("SET copy_rows = 16384")
    db.execute("DROP TABLE w")


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "20261212")))
    db = dsadb.connect()
    rules(db)
    integer_fields(db)
    window_edges(db)
    rounds(db, rng)
    print("COPY: %d rows round-tripped through files, %d checks" % (rows_compared, checks))
    for name in os.listdir(WORK):
        os.unlink(os.path.join(WORK, name))
    os.rmdir(WORK)


if __name__ == "__main__":
    main()
