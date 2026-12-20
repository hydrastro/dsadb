"""Binary strings (BINARY, VARBINARY, BLOB) against SQLite's BLOBs and a model.

Random tables of octet strings (NUL octets, high octets, empty strings and
NULLs included) are written to both engines through parameters and read
back with comparisons, ranges, IN lists, grouping, DISTINCT, joins, set
operations, correlated subqueries, octet lengths, substrings, positions
and hex; random writes, a binary primary key with upserts, sorts that
spill, the live log, snapshots and the paged reader are checked against
the same model. Store assignment, CAST and the type rules are checked
against the standard's rules.
"""
import glob
import importlib.util
import os
import random
import sqlite3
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


def expect_error(db, sql, params, status, fragment=""):
    try:
        db.execute(sql, params)
    except dsadb.Error as error:
        assert error.status == status, (sql, error.status, str(error))
        assert fragment in str(error), (sql, str(error))
        return
    raise AssertionError("no error: " + sql)


def octets(rng, short=False):
    """Octet strings that make ordering interesting: shared prefixes, NULs,
    high octets, the empty string."""
    choice = rng.random()
    if choice < 0.08:
        return b""
    alphabet = [0, 1, 0x7F, 0x80, 0xFE, 0xFF, 0x41, 0x61]
    length = rng.randint(1, 3 if short else 9)
    if choice < 0.6:
        return bytes(rng.choice(alphabet) for _ in range(length))
    return bytes(rng.randrange(256) for _ in range(length))


def value(rng):
    return None if rng.random() < 0.1 else octets(rng)


def same(sql, ours, lite, params=()):
    got = ours.execute(sql[0], params)
    expected = [tuple(row) for row in lite.execute(sql[1], params).fetchall()]
    assert got == expected, (sql, params, got[:5], expected[:5])


def reads(ours, lite, rng, count):
    rows = lite.execute("SELECT b FROM t WHERE b IS NOT NULL").fetchall()
    known = [r[0] for r in rows] or [b"\x00"]
    pick = lambda: rng.choice(known) if rng.random() < 0.7 else octets(rng)
    checks = 0
    queries = [
        (("SELECT id, b FROM t ORDER BY b, id",) * 2, ()),
        (("SELECT id, b FROM t ORDER BY b DESC, id LIMIT 7",) * 2, ()),
        (("SELECT b, COUNT(*) FROM t GROUP BY b ORDER BY b",) * 2, ()),
        (("SELECT DISTINCT b FROM t ORDER BY b",) * 2, ()),
        (("SELECT MIN(b), MAX(b), COUNT(b), COUNT(DISTINCT b) FROM t",) * 2, ()),
        (("SELECT x.id, y.id FROM t x JOIN t y ON x.b = y.b ORDER BY 1, 2",) * 2, ()),
        (("SELECT id FROM t WHERE b IS NULL ORDER BY id",) * 2, ()),
        (("SELECT id, OCTET_LENGTH(b) FROM t ORDER BY id", "SELECT id, length(b) FROM t ORDER BY id"), ()),
        (("SELECT id, HEX(b) FROM t WHERE b IS NOT NULL ORDER BY id",
          "SELECT id, hex(b) FROM t WHERE b IS NOT NULL ORDER BY id"), ()),
        (("SELECT b FROM t UNION SELECT b FROM u ORDER BY 1",) * 2, ()),
        (("SELECT b FROM t INTERSECT SELECT b FROM u ORDER BY 1",) * 2, ()),
        (("SELECT b FROM t EXCEPT SELECT b FROM u ORDER BY 1",) * 2, ()),
        (("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.b = t.b) ORDER BY id",) * 2, ()),
        (("SELECT id FROM t WHERE b NOT IN (SELECT b FROM u WHERE b IS NOT NULL) ORDER BY id",) * 2, ()),
        (("SELECT t.id, u.id FROM t LEFT JOIN u ON u.b = t.b ORDER BY 1, 2",) * 2, ()),
    ]
    for (sql, params) in queries:
        same(sql, ours, lite, params)
        checks += 1
    for _ in range(count):
        kind = rng.randrange(8)
        if kind == 0:
            op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
            sql = "SELECT id FROM t WHERE b %s ? ORDER BY id" % op
            same((sql, sql), ours, lite, (pick(),))
        elif kind == 1:
            low, high = sorted([pick(), pick()])
            sql = "SELECT id FROM t WHERE b BETWEEN ? AND ? ORDER BY id"
            same((sql, sql), ours, lite, (low, high))
        elif kind == 2:
            sql = "SELECT id FROM t WHERE b IN (?, ?, ?) ORDER BY id"
            same((sql, sql), ours, lite, (pick(), pick(), pick()))
        elif kind == 3:
            start, length = rng.randint(1, 6), rng.randint(0, 5)
            same(("SELECT id, SUBSTRING(b FROM ? FOR ?) FROM t ORDER BY id",
                  # SQLite's substr of an empty BLOB is NULL.
                  "SELECT id, CASE WHEN length(b) = 0 THEN X'' ELSE substr(b, ?, ?) END FROM t ORDER BY id"),
                 ours, lite, (start, length))
        elif kind == 4:
            needle = pick()[:rng.randint(0, 2)]
            same(("SELECT id, POSITION(? IN b) FROM t ORDER BY id",
                  "SELECT id, instr(b, ?) FROM t ORDER BY id"), ours, lite, (needle,))
        elif kind == 5:
            same(("SELECT b, COUNT(*) FROM t WHERE b >= ? GROUP BY b HAVING COUNT(*) > 0 ORDER BY 2 DESC, 1",) * 2,
                 ours, lite, (pick(),))
        elif kind == 6:
            # Concatenation against the model: SQLite's || makes text.
            suffix = pick()
            got = ours.execute("SELECT id, b || ? FROM t ORDER BY id", (suffix,))
            expected = [(i, None if b is None else b + suffix)
                        for i, b in lite.execute("SELECT id, b FROM t ORDER BY id")]
            assert got == expected, ("||", suffix)
        else:
            n = rng.randint(0, 4)
            got = ours.execute("SELECT id, LEFT(b, ?), RIGHT(b, ?) FROM t WHERE b IS NOT NULL ORDER BY id", (n, n))
            expected = [(i, b[:n], b[max(0, len(b) - n):] if n else b"")
                        for i, b in lite.execute("SELECT id, b FROM t WHERE b IS NOT NULL ORDER BY id")]
            assert got == expected, ("LEFT/RIGHT", n)
        checks += 1
    return checks


def writes(ours, lite, rng, count):
    for i in range(count):
        kind = rng.randrange(6)
        if kind < 3:
            row = (rng.randrange(10 ** 6), value(rng))
            sql = "INSERT INTO t VALUES (?, ?)"
        elif kind == 3:
            row = (value(rng), rng.randrange(400))
            sql = "UPDATE t SET b = ? WHERE id % 400 = ?"
        elif kind == 4:
            row = (octets(rng, True),)
            sql = "DELETE FROM t WHERE b < ?"
        else:
            row = (value(rng), value(rng))
            sql = "INSERT INTO u VALUES (%d, ?), (%d, ?)" % (i * 2 + 10 ** 7, i * 2 + 10 ** 7 + 1)
        error = None
        try:
            ours.execute(sql, row)
        except dsadb.Error as e:
            error = e
        try:
            lite.execute(sql, row)
            assert error is None, (sql, row, error)
        except sqlite3.IntegrityError:
            assert error is not None, (sql, row)


def differential(rng, rounds):
    reads_done = 0
    for _ in range(rounds):
        ours = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
        lite = sqlite3.connect(":memory:", isolation_level=None)
        width = rng.choice(["VARBINARY(9)", "BLOB", "BINARY VARYING(12)", "BYTEA"])
        ours.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, b %s)" % width)
        ours.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, b BLOB)")
        lite.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB)")
        lite.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, b BLOB)")
        if rng.random() < 0.5:
            ours.execute("CREATE INDEX t_b ON t (b)")
        writes(ours, lite, rng, rng.randint(20, 120))
        reads_done += reads(ours, lite, rng, 25)
        ours.close()
        lite.close()
    return reads_done


def keyed(rng, folder):
    """A binary primary key with upserts, against SQLite, then the live
    log, a snapshot and the paged reader."""
    live = os.path.join(folder, "keyed")
    snap = os.path.join(folder, "keyed.snap")
    ours = dsadb.connect(live=live)
    lite = sqlite3.connect(":memory:", isolation_level=None)
    ours.execute("CREATE TABLE k (b VARBINARY(4) PRIMARY KEY, v INTEGER, f BINARY(3), l BLOB)")
    ours.execute("CREATE UNIQUE INDEX k_f ON k (f)")
    lite.execute("CREATE TABLE k (b BLOB PRIMARY KEY, v INTEGER, f BLOB, l BLOB)")
    lite.execute("CREATE UNIQUE INDEX k_f ON k (f)")
    statements = 0
    for i in range(1500):
        b = octets(rng, True)
        f = bytes(rng.randrange(4) for _ in range(3))
        l = None if rng.random() < 0.2 else os.urandom(rng.randrange(0, 70))
        kind = rng.randrange(4)
        if kind < 2:
            sql = ("INSERT INTO k VALUES (?, ?, ?, ?) ON CONFLICT (b) DO UPDATE SET v = k.v + EXCLUDED.v, "
                   "l = EXCLUDED.l")
            params = (b, i, f, l)
        elif kind == 2:
            sql, params = "UPDATE k SET l = ?, v = v + 1 WHERE b > ?", (l, b)
        else:
            sql, params = "DELETE FROM k WHERE b = ? OR f = ?", (b, f)
        error = None
        try:
            ours.execute(sql, params)
        except dsadb.Error as e:
            error = e
        try:
            lite.execute(sql, params)
            assert error is None, (sql, params, error)
        except sqlite3.IntegrityError:
            assert error is not None, (sql, params)
        statements += 1
        if i % 300 == 299:
            ours.execute("CHECKPOINT")
    expected = [tuple(r) for r in lite.execute("SELECT b, v, f, l FROM k ORDER BY b")]
    # BINARY(3) values come back as stored: three octets each.
    assert ours.execute("SELECT b, v, f, l FROM k ORDER BY b") == expected
    ours.save(snap)
    ours.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        assert opened.execute("SELECT b, v, f, l FROM k ORDER BY b") == expected
        for b, v, f, l in expected[:40]:
            assert opened.execute("SELECT v FROM k WHERE b = ?", (b,)) == [(v,)]
            assert opened.execute("SELECT b FROM k WHERE f = ?", (f,)) == [(b,)]
        assert opened.execute("SELECT COUNT(*) FROM k x JOIN k y ON x.l = y.l")[0][0] == \
            lite.execute("SELECT COUNT(*) FROM k x JOIN k y ON x.l = y.l").fetchone()[0]
        opened.integrity_check()
        opened.close()
    lite.close()
    return statements


def rules():
    """Store assignment, CAST, literals and type rules."""
    db = dsadb.connect()
    checks = 0
    db.execute("CREATE TABLE r (f BINARY(4), v VARBINARY(3), l BLOB(1K), d VARBINARY(2) DEFAULT X'0A0B')")
    db.execute("INSERT INTO r (f, v, l) VALUES (X'01', X'010203', X'')")
    # BINARY(n) pads with X'00'; excess X'00' octets are cut; others fail.
    assert db.execute("SELECT f, v, l, d FROM r") == [(b"\x01\x00\x00\x00", b"\x01\x02\x03", b"", b"\x0a\x0b")]
    db.execute("INSERT INTO r (f, v) VALUES (X'0102030400', X'01000000')")
    assert db.execute("SELECT f, v FROM r WHERE f = X'01020304'") == [(b"\x01\x02\x03\x04", b"\x01\x00\x00")]
    expect_error(db, "INSERT INTO r (v) VALUES (X'01020304')", (), "CONSTRAINT", "VARBINARY length limit")
    expect_error(db, "INSERT INTO r (f) VALUES (X'0102030405')", (), "CONSTRAINT", "BINARY length limit")
    # A quoted string reads as PostgreSQL's bytea input (pg_compat.py has
    # its forms); a text value stays a type error.
    db.execute("INSERT INTO r (v) VALUES ('abc'), ('\\x0a0b')")
    assert db.execute("SELECT v FROM r WHERE v IN ('abc', '\\x0a0b') ORDER BY v") == [(b"\n\x0b",), (b"abc",)]
    db.execute("DELETE FROM r WHERE v IN (X'616263', X'0A0B')")
    expect_error(db, "INSERT INTO r (v) VALUES (?)", ("abc",), "TYPE")
    expect_error(db, "INSERT INTO r (v) VALUES (CAST('abc' AS TEXT))", (), "TYPE")
    db.execute("INSERT INTO r (v) VALUES (?)", (b"ab",))
    checks += 7
    literals = [("X''", b""), ("X'00'", b"\x00"), ("x'aBcD'", b"\xab\xcd"), ("X'01 02  03'", b"\x01\x02\x03"),
                ("X'01'\n'02'", b"\x01\x02")]
    for sql, expected in literals:
        assert db.execute("SELECT " + sql) == [(expected,)], sql
        checks += 1
    for bad in ["X'0'", "X'GG'", "X'0 1'"]:
        expect_error(db, "SELECT " + bad, (), "SYNTAX", "hexadecimal")
        checks += 1
    scalars = [
        ("SELECT CAST(X'010203' AS BINARY(2)), CAST(X'01' AS BINARY(3)), CAST(X'01' AS VARBINARY(5))",
         [(b"\x01\x02", b"\x01\x00\x00", b"\x01")]),
        ("SELECT CAST('hé' AS VARBINARY(9)), CAST(X'68C3A9' AS VARCHAR(5)), CAST(X'41' AS TEXT)",
         [(b"h\xc3\xa9", "hé", "A")]),
        ("SELECT X'01' || X'' || X'FF', CONCAT(X'01', NULL, X'02'), X'01' || NULL",
         [(b"\x01\xff", b"\x01\x02", None)]),
        ("SELECT OCTET_LENGTH(X'000102'), CHAR_LENGTH(X'0001'), BIT_LENGTH(X'01'), POSITION(X'02' IN X'010203')",
         [(3, 2, 8, 2)]),
        ("SELECT SUBSTRING(X'0102030405' FROM 2 FOR 3), SUBSTRING(X'0102' FROM 0 FOR 2), SUBSTRING(X'01' FROM 5)",
         [(b"\x02\x03\x04", b"\x01", b"")]),
        ("SELECT OVERLAY(X'010203' PLACING X'FFFF' FROM 2 FOR 1), OVERLAY(X'0102' PLACING X'AA' FROM 3)",
         [(b"\x01\xff\xff\x03", b"\x01\x02\xaa")]),
        ("SELECT TRIM(X'0000AB00'), TRIM(LEADING FROM X'00AB00'), TRIM(TRAILING X'FF' FROM X'FFABFF'), "
         "LTRIM(X'0102AB', X'0201'), RTRIM(X'AB0102', X'01'), BTRIM(X'01AB01', X'01')",
         [(b"\xab", b"\xab\x00", b"\xff\xab", b"\xab", b"\xab\x01\x02", b"\xab")]),
        ("SELECT HEX(X'00FF10'), TYPEOF(X'01'), COALESCE(NULL, X'01'), NULLIF(X'01', X'01')",
         [("00FF10", "binary", b"\x01", None)]),
        ("SELECT X'01' < X'0100', X'FF' > X'FE00', X'' < X'00', X'01' IN (X'02', X'01'), "
         "X'05' BETWEEN X'01' AND X'09', X'01' IS DISTINCT FROM NULL",
         [(True, True, True, True, True, True)]),
        ("SELECT CASE X'01' WHEN X'02' THEN 'a' WHEN X'01' THEN 'b' END, LEFT(X'010203', 2), RIGHT(X'010203', 1)",
         [("b", b"\x01\x02", b"\x03")]),
    ]
    for sql, expected in scalars:
        got = db.execute(sql)
        assert got == expected, (sql, got, expected)
        checks += 1
    for sql in ["SELECT X'01' = CAST('a' AS TEXT)", "SELECT UPPER(X'01')", "SELECT X'01' LIKE X'01'",
                "SELECT X'01' + 1", "SELECT CAST(X'01' AS INTEGER)", "SELECT CAST(1 AS VARBINARY(4))",
                "SELECT X'01' || 'a'", "SELECT SUM(b) FROM (VALUES (X'01')) AS v (b)", "SELECT CAST(X'01' AS DATE)",
                "SELECT COALESCE(X'01', CAST('a' AS TEXT))"]:
        expect_error(db, sql, (), "TYPE")
        checks += 1
    # A quoted string beside a binary string: PostgreSQL's bytea input.
    assert db.execute("SELECT X'01' = 'a', X'61' = 'a', X'61' = '\\x61', COALESCE(X'01', 'a')") == \
        [(False, True, True, b"\x01")]
    checks += 1
    # ENCODE and DECODE: hex and base64, against Python's codecs.
    import base64
    rng = random.Random(7)
    for n in list(range(0, 12)) + [100, 1000, 4099]:
        raw = bytes(rng.randrange(256) for _ in range(n))
        text = base64.b64encode(raw).decode()
        wrapped = "\n".join(text[i:i + 76] for i in range(0, len(text), 76))
        got = db.execute("SELECT ENCODE(?, 'base64'), ENCODE(?, 'Hex'), DECODE(?, 'base64'), DECODE(?, 'HEX')",
                         (raw, raw, wrapped, raw.hex().upper()))
        assert got == [(text, raw.hex(), raw, raw)], n
        checks += 1
    for bad in ["a", "ab=c", "a===", "abc", "ab==ab==", "@@@@", "ab=", "===="]:
        expect_error(db, "SELECT DECODE(?, 'base64')", (bad,), "RANGE", "invalid encoded")
    expect_error(db, "SELECT DECODE('0g', 'hex')", (), "RANGE", "invalid encoded")
    expect_error(db, "SELECT ENCODE(X'01', 'rot13')", (), "RANGE", "unknown encoding")
    expect_error(db, "SELECT ENCODE('abc', 'hex')", (), "TYPE")
    assert db.execute("SELECT ENCODE(NULL, 'hex'), DECODE('', 'base64'), ENCODE(X'', 'base64')") == [(None, b"", "")]
    checks += 12
    expect_error(db, "SELECT CAST(X'FF' AS TEXT)", (), "TYPE", "UTF-8")
    expect_error(db, "SELECT TRIM(X'0102' FROM X'01')", (), "RANGE", "one octet")
    types = db.execute("SELECT column_name, data_type, character_maximum_length, column_default "
                       "FROM information_schema.columns WHERE table_name = 'r' ORDER BY ordinal_position")
    assert types == [("f", "binary", 4, None), ("v", "binary varying", 3, None),
                     ("l", "binary large object", None, None), ("d", "binary varying", 2, "X'0A0B'")], types
    # Changing a column's type converts its octets as CAST would.
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, s VARCHAR(5), b VARBINARY(5))")
    db.execute("INSERT INTO c VALUES (1, 'ab', X'6364'), (2, NULL, X'FF')")
    db.execute("ALTER TABLE c ALTER COLUMN s SET DATA TYPE VARBINARY(4)")
    assert db.execute("SELECT s FROM c ORDER BY id") == [(b"ab",), (None,)]
    expect_error(db, "ALTER TABLE c ALTER COLUMN b SET DATA TYPE TEXT", (), "TYPE", "UTF-8")
    db.execute("DELETE FROM c WHERE id = 2")
    db.execute("ALTER TABLE c ALTER COLUMN b SET DATA TYPE TEXT")
    assert db.execute("SELECT b FROM c") == [("cd",)]
    checks += 6
    # A domain over a binary type, a CHECK on octets and a binary generated column.
    db.execute("CREATE DOMAIN digest AS BINARY(4) CHECK (VALUE <> X'00000000')")
    db.execute("CREATE TABLE g (id INTEGER PRIMARY KEY, d digest, p VARBINARY(8) CHECK (OCTET_LENGTH(p) > 1), "
               "h VARBINARY(16) GENERATED ALWAYS AS (p || p))")
    db.execute("INSERT INTO g (id, d, p) VALUES (1, X'01', X'0102')")
    expect_error(db, "INSERT INTO g (id, d, p) VALUES (2, X'00', X'0102')", (), "CONSTRAINT", "digest")
    expect_error(db, "INSERT INTO g (id, d, p) VALUES (3, X'01', X'01')", (), "CONSTRAINT", "g_p_check")
    assert db.execute("SELECT d, h FROM g") == [(b"\x01\x00\x00\x00", b"\x01\x02\x01\x02")]
    checks += 3
    db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "1212")))
    rounds = int(os.environ.get("DSADB_BINARY_ROUNDS", "40"))
    with tempfile.TemporaryDirectory() as folder:
        compared = differential(rng, rounds)
        keyed_statements = keyed(rng, folder)
    checks = rules()
    print("binary strings: %d queries compared with SQLite over %d tables, %d keyed statements "
          "(upserts, live, snapshot, paged), %d rule checks" % (compared, rounds, keyed_statements, checks))


if __name__ == "__main__":
    main()
