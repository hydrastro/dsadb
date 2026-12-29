#!/usr/bin/env python3
"""dsadb --dump: the dump of a database makes the same database.

Random rounds: random tables (show_create.py's: column types, collations,
defaults, identity and generated columns, keys, checks, foreign keys and
indexes) filled with random rows, views over them, a function and a
sequence part used; the dump is loaded into a new database by the command
line tool, and the new database's rows equal the old one's and its dump
equals the first, text for text. Then one database with an object of every
kind (roles, schemas, collations, domains and enumerated types, sequences,
every column type, identity, generated, system-versioned and period
tables, partitions, foreign tables, routines, modules, views, materialized
views, triggers, assertions, row-level security, privileges and comments)
dumped, loaded and dumped again, and its behaviour checked after loading.

Usage: dump.py DSADB_MODULE.so DSADB_CLI [ROUNDS]
"""
import importlib.util
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def reload(dsadb, cli, work, text, name):
    """The dump loaded by dsadb into a snapshot, opened."""
    script = os.path.join(work, name + ".sql")
    snap = os.path.join(work, name + ".db")
    with open(script, "w", encoding="utf-8", errors="surrogateescape") as f:
        f.write(text)
    with open(script, "rb") as f:
        done = subprocess.run([cli, "--save", snap], stdin=f, capture_output=True)
    if done.returncode != 0:
        raise AssertionError(("loading the dump failed", done.stderr.decode(errors="replace"),
                              done.stdout.decode(errors="replace")[-2000:], script))
    return dsadb.connect(load=snap)


def tables_of(db):
    return [tuple(r) for r in db.execute("SELECT table_schema, table_name FROM information_schema.tables "
                                         "WHERE table_type = 'BASE TABLE' ORDER BY 1, 2")]


def contents(db, table):
    if isinstance(table, str):
        table = ("public", table)
    width = len(db.execute("SELECT column_name FROM information_schema.columns WHERE table_schema = ? AND "
                           "table_name = ?", table))
    order = ", ".join(str(i + 1) for i in range(width))
    return db.execute('SELECT * FROM "%s"."%s" ORDER BY %s' % (table[0], table[1], order))


def rand_text(rng, limit):
    alphabet = "abcXYZ ,;'\"\\\n\t%_éü€😀"
    return "".join(rng.choice(alphabet) for _ in range(rng.randint(0, limit)))


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


def value_of(rng, kind):
    if rng.random() < 0.15:
        return "NULL"
    if kind == "INTEGER":
        return str(rng.randint(-999, 100000))
    if kind == "SMALLINT":
        return str(rng.randint(-999, 999))
    if kind == "BIGINT":
        return str(rng.randint(-999, 9 * 10 ** 18))
    if kind.startswith("DECIMAL"):
        return "%d.%02d" % (rng.randint(-999, 9999999), rng.randint(0, 99))
    if kind == "DOUBLE PRECISION":
        return repr(rng.uniform(-1, 1) * 10 ** rng.randint(-20, 20))
    if kind == "BOOLEAN":
        return rng.choice(["TRUE", "FALSE"])
    if kind.startswith("VARCHAR"):
        return quoted(rand_text(rng, 20))
    if kind.startswith("CHAR"):
        return quoted(rand_text(rng, 4).rstrip(" "))
    if kind == "TEXT":
        return quoted(rand_text(rng, 40))
    if kind == "DATE":
        return "DATE '%04d-%02d-%02d'" % (rng.randint(1, 9999), rng.randint(1, 12), rng.randint(1, 28))
    if kind.startswith("TIME("):
        return "TIME '%02d:%02d:%02d'" % (rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59))
    if kind == "TIMESTAMP(3)":
        return "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d.%03d'" % (
            rng.randint(1900, 2100), rng.randint(1, 12), rng.randint(1, 28), rng.randint(0, 23),
            rng.randint(0, 59), rng.randint(0, 59), rng.randint(0, 999))
    if kind.startswith("TIMESTAMP(6) WITH"):
        return "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d.%06d%s%02d:%02d'" % (
            rng.randint(1900, 2100), rng.randint(1, 12), rng.randint(1, 28), rng.randint(0, 23),
            rng.randint(0, 59), rng.randint(0, 59), rng.randint(0, 999999), rng.choice("+-"),
            rng.randint(0, 13), rng.choice([0, 30, 45]))
    if kind.startswith("INTERVAL DAY"):
        return "INTERVAL '%s%d %02d:%02d:%02d.%06d' DAY TO SECOND" % (
            rng.choice(["", "-"]), rng.randint(0, 999), rng.randint(0, 23), rng.randint(0, 59),
            rng.randint(0, 59), rng.randint(0, 999999))
    if kind.startswith("INTERVAL YEAR"):
        return "INTERVAL '%s%d-%d' YEAR TO MONTH" % (rng.choice(["", "-"]), rng.randint(0, 999), rng.randint(0, 11))
    if kind.startswith("VARBINARY"):
        return "X'" + "".join("%02X" % rng.randint(0, 255) for _ in range(rng.randint(0, 8))) + "'"
    if kind == "BLOB":
        return "X'" + "".join("%02X" % rng.randint(0, 255) for _ in range(rng.randint(0, 40))) + "'"
    if kind.endswith("ARRAY[4]"):
        return "ARRAY[%s]" % ", ".join(rng.choice(["NULL", str(rng.randint(-50, 50))])
                                       for _ in range(rng.randint(0, 4)))
    raise AssertionError(kind)


def rounds(dsadb, cli, generator, count, work):
    rng = random.Random(20261213)
    for r in range(count):
        db = dsadb.connect()
        names, parents, kinds, foreign = [], [], {}, {}
        for k in range(rng.randint(1, 5)):
            name = "t%d" % k
            statements, keyed = generator.make_table(rng, name, parents)
            try:
                for statement in statements:
                    db.execute(statement)
            except dsadb.Error:
                db.execute("DROP TABLE IF EXISTS \"%s\" CASCADE" % name)
                continue
            names.append(name)
            if keyed:
                parents.append(name)
            create = statements[0]
            kinds[name] = {}
            known = sorted((t for t, _ in generator.TYPES), key=len, reverse=True)
            for m in re.finditer(r'"(c\d+)" ', create):
                rest = create[m.end():]
                kinds[name][m.group(1)] = next(t for t in known if rest.startswith(t))
            m = re.search(r'FOREIGN KEY \("(c\d+)"\) REFERENCES "(t\d+)"', create)
            if m:
                foreign[name] = (m.group(1), m.group(2))
        for name in names:
            for _ in range(rng.randint(0, 25)):
                cols = list(kinds[name])
                values = [value_of(rng, kinds[name][c]) for c in cols]
                if name in foreign:
                    col, parent = foreign[name]
                    ids = [x[0] for x in db.execute('SELECT "id" FROM "%s"' % parent)]
                    values[cols.index(col)] = str(rng.choice(ids)) if ids and rng.random() < 0.7 else "NULL"
                if rng.random() < 0.5 and "id" in [x[0] for x in db.execute(
                        "SELECT column_name FROM information_schema.columns WHERE table_name = ? AND "
                        "is_identity = 'NO' AND column_name = 'id'", (name,))]:
                    cols.append("id")
                    values.append(str(rng.randint(1, 10 ** 6)))
                sql = 'INSERT INTO "%s" (%s) VALUES (%s)' % (name, ", ".join('"%s"' % c for c in cols),
                                                            ", ".join(values))
                try:
                    db.execute(sql)
                except dsadb.Error:
                    pass
            if rng.random() < 0.4 and kinds[name]:
                col = rng.choice(list(kinds[name]))
                db.execute('CREATE VIEW "v_%s" AS SELECT * FROM "%s" WHERE "%s" IS NOT NULL' % (name, name, col))
                if rng.random() < 0.5:
                    db.execute('CREATE VIEW "w_%s" AS SELECT count(*) AS n FROM "v_%s"' % (name, name))
        if names and rng.random() < 0.5:
            db.execute('CREATE FUNCTION "rows_of"() RETURNS BIGINT RETURN (SELECT count(*) FROM "%s")' % names[0])
        db.execute("CREATE SEQUENCE s%d START WITH %d INCREMENT BY %d MINVALUE -100 MAXVALUE 100000"
                   % (r, rng.randint(-5, 5), rng.choice([1, 2, -1, 7])))
        for _ in range(rng.randint(0, 3)):
            db.execute("SELECT NEXT VALUE FOR s%d" % r)
        text = db.dump()
        again = reload(dsadb, cli, work, text, "round%d" % r)
        for name in tables_of(db):
            check(contents(again, name), contents(db, name), (r, name))
        second = again.dump()
        check(second, text, (r, "dump of the dump"))
        check(again.execute("SELECT NEXT VALUE FOR s%d" % r), db.execute("SELECT NEXT VALUE FOR s%d" % r),
              (r, "sequence"))
        db.close()
        again.close()


FIXED = r"""
CREATE ROLE reader;
CREATE ROLE writer;
CREATE USER alice;
GRANT reader TO alice;
GRANT writer TO alice WITH ADMIN OPTION;
CREATE SCHEMA sales;
CREATE SCHEMA owned AUTHORIZATION alice;
CREATE COLLATION folded FROM "NOCASE";
CREATE DOMAIN positive AS INTEGER DEFAULT 1 CHECK (VALUE > 0);
CREATE DOMAIN short_text AS VARCHAR(10) COLLATE folded;
CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
CREATE SEQUENCE counter START WITH 10 INCREMENT BY 5;
SELECT NEXT VALUE FOR counter;
SELECT NEXT VALUE FOR counter;
CREATE SEQUENCE spent AS SMALLINT START WITH 1 MAXVALUE 2;
SELECT NEXT VALUE FOR spent;
SELECT NEXT VALUE FOR spent;
CREATE SEQUENCE ring START WITH 1 MAXVALUE 3 CYCLE;
SELECT NEXT VALUE FOR ring;
SELECT NEXT VALUE FOR ring;
SELECT NEXT VALUE FOR ring;
CREATE SEQUENCE sales.numbers START WITH 100;
CREATE TABLE everything (
  id INTEGER PRIMARY KEY,
  small SMALLINT, big BIGINT, exact DECIMAL(12, 4), approx DOUBLE PRECISION, flag BOOLEAN,
  name VARCHAR(30) COLLATE NOCASE, fixed CHAR(5), body TEXT, day DATE, at TIME(3), stamp TIMESTAMP(6),
  zoned TIMESTAMP(6) WITH TIME ZONE, zoned_time TIME(0) WITH TIME ZONE,
  span INTERVAL DAY TO SECOND(6), months INTERVAL YEAR TO MONTH, short_span INTERVAL HOUR TO MINUTE,
  bytes VARBINARY(16), blob BLOB, ints INTEGER ARRAY[5], words VARCHAR(10) ARRAY, bag INTEGER MULTISET,
  embedding VECTOR(3), doc JSON, uid UUID, how mood, amount positive, tag short_text,
  made TIMESTAMP(0) DEFAULT LOCALTIMESTAMP
);
INSERT INTO everything (id, small, big, exact, approx, flag, name, fixed, body, day, at, stamp, zoned, zoned_time,
  span, months, short_span, bytes, blob, ints, words, bag, embedding, doc, uid, how, amount, tag, made) VALUES
(1, -32768, -9223372036854775808, -12345678.1234, 0.30000000000000004, TRUE, 'Ünïcode ''quoted''', 'ab',
 'line one
line two	tab \ backslash', DATE '0001-01-01', TIME '23:59:59.999', TIMESTAMP '2024-02-29 12:00:00.000001',
 TIMESTAMP '2024-06-01 08:30:00+05:45', TIME WITH TIME ZONE '10:00:00-03:30',
 INTERVAL '-3 04:05:06.789' DAY TO SECOND, INTERVAL '-1-11' YEAR TO MONTH, INTERVAL '12:34' HOUR TO MINUTE,
 X'00FF7F', X'', ARRAY[1, NULL, -3], ARRAY['a''b', NULL, ''], MULTISET[2, 2, NULL],
 '[0.5, -1, 1e-7]', '{"k": [1, 2, {"n": null}]}', '123e4567-e89b-12d3-a456-426614174000', 'happy', 42, 'MiXeD',
 TIMESTAMP '2000-01-01 00:00:00'),
(2, 7, 9223372036854775807, 0.0001, -1.5e300, FALSE, '', '', '', DATE '9999-12-31', TIME '00:00:00',
 TIMESTAMP '1970-01-01 00:00:00', TIMESTAMP '1970-01-01 00:00:00+00:00', TIME WITH TIME ZONE '00:00:00+14:00',
 INTERVAL '0 00:00:00' DAY TO SECOND, INTERVAL '0-0' YEAR TO MONTH, INTERVAL '-0:01' HOUR TO MINUTE,
 X'', X'0001020304', ARRAY[]::INTEGER ARRAY, ARRAY[]::VARCHAR(10) ARRAY, MULTISET[], '[1,2,3]', '[]',
 '00000000-0000-0000-0000-000000000000', 'sad', 1, '',
 TIMESTAMP '2000-01-01 00:00:00'),
(3, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
 NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
CREATE TABLE sales.orders (
  id INTEGER GENERATED ALWAYS AS IDENTITY (START WITH 100 INCREMENT BY 10) PRIMARY KEY,
  customer VARCHAR(20) NOT NULL,
  total DECIMAL(10, 2) CHECK (total >= 0),
  doubled DECIMAL(11, 2) GENERATED ALWAYS AS (total * 2),
  CONSTRAINT one_order UNIQUE (customer, total)
);
INSERT INTO sales.orders (customer, total) VALUES ('ann', 10), ('bob', 0), ('cy', 99.99);
CREATE TABLE sales.lines (
  order_id INTEGER REFERENCES sales.orders (id) ON DELETE CASCADE,
  line INTEGER, qty INTEGER DEFAULT 1,
  PRIMARY KEY (order_id, line)
);
INSERT INTO sales.lines VALUES (100, 1, 2), (100, 2, 1), (110, 1, 5);
CREATE TABLE tree (id INTEGER PRIMARY KEY, parent INTEGER REFERENCES tree (id) DEFERRABLE INITIALLY DEFERRED);
INSERT INTO tree VALUES (1, NULL), (2, 1), (3, 2);
CREATE TABLE husband (id INTEGER PRIMARY KEY, wife INTEGER);
CREATE TABLE wife (id INTEGER PRIMARY KEY, husband INTEGER REFERENCES husband (id));
ALTER TABLE husband ADD CONSTRAINT married FOREIGN KEY (wife) REFERENCES wife (id);
INSERT INTO husband VALUES (1, NULL);
INSERT INTO wife VALUES (1, 1);
UPDATE husband SET wife = 1 WHERE id = 1;
CREATE TABLE keyed (id INTEGER GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, label TEXT);
INSERT INTO keyed (label) VALUES ('a'), ('b');
INSERT INTO keyed VALUES (50, 'explicit');
CREATE UNIQUE INDEX keyed_label ON keyed (label);
CREATE SEQUENCE ticket_numbers START WITH 500;
CREATE TABLE tickets (no INTEGER DEFAULT nextval('ticket_numbers') NOT NULL, label VARCHAR(20) DEFAULT 'x'::character varying,
  tags TEXT ARRAY DEFAULT '{}'::text[]);
INSERT INTO tickets (label) VALUES ('a'), ('b');
ALTER SEQUENCE ticket_numbers OWNED BY tickets.no;
CREATE TABLE late_identity (id BIGINT NOT NULL, v TEXT);
ALTER TABLE late_identity ALTER COLUMN id ADD GENERATED ALWAYS AS IDENTITY (START WITH 3);
INSERT INTO late_identity (v) VALUES ('p'), ('q');
CREATE SCHEMA moved;
ALTER SCHEMA moved OWNER TO reader;
CREATE INDEX everything_name ON everything (name);
CREATE TABLE history (id INTEGER PRIMARY KEY, v INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START,
  e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING;
INSERT INTO history (id, v) VALUES (1, 1);
UPDATE history SET v = 2 WHERE id = 1;
CREATE TABLE booking (room INTEGER, start_day DATE, end_day DATE, PERIOD FOR stay (start_day, end_day),
  UNIQUE (room, stay WITHOUT OVERLAPS));
INSERT INTO booking VALUES (1, DATE '2024-01-01', DATE '2024-01-05');
CREATE TABLE events (id INTEGER, at DATE NOT NULL, body TEXT) PARTITION BY RANGE (at);
CREATE TABLE events_2024 PARTITION OF events FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE events_rest PARTITION OF events DEFAULT;
INSERT INTO events VALUES (1, DATE '2024-05-01', 'in'), (2, DATE '2030-01-01', 'rest');
CREATE TABLE colors (id INTEGER, color TEXT) PARTITION BY LIST (color);
CREATE TABLE warm PARTITION OF colors FOR VALUES IN ('red', 'orange');
CREATE TABLE other_colors PARTITION OF colors FOR VALUES IN ('blue', NULL);
INSERT INTO colors VALUES (1, 'red'), (2, NULL);
CREATE TABLE ranged (k INTEGER, v TEXT) PARTITION BY RANGE (k) (PARTITION p0 VALUES LESS THAN (10),
  PARTITION p1 VALUES LESS THAN MAXVALUE);
INSERT INTO ranged VALUES (5, 'low'), (50, 'high');
CREATE EXTENSION file_fdw;
CREATE SERVER files FOREIGN DATA WRAPPER file_fdw OPTIONS (purpose 'tests');
CREATE USER MAPPING FOR PUBLIC SERVER files OPTIONS (user 'x');
CREATE FOREIGN TABLE outside (id INTEGER, name TEXT) SERVER files OPTIONS (filename '/nonexistent.csv', format 'csv');
CREATE FUNCTION twice(x INTEGER) RETURNS INTEGER RETURN x * 2;
CREATE FUNCTION twice(x TEXT) RETURNS TEXT RETURN x || x;
CREATE FUNCTION order_count() RETURNS BIGINT RETURN (SELECT count(*) FROM sales.orders);
CREATE FUNCTION greeting(who TEXT, word TEXT DEFAULT 'hi', n INTEGER = order_count()) RETURNS TEXT
  RETURN word || ' ' || who || n;
CREATE PROCEDURE add_order(IN who VARCHAR(20), IN amount DECIMAL(10, 2))
  BEGIN ATOMIC INSERT INTO sales.orders (customer, total) VALUES (who, amount); END;
CREATE MODULE tools PROCEDURE tools_noop() BEGIN END; FUNCTION tools_one() RETURNS INTEGER RETURN 1; END MODULE;
CREATE VIEW big_orders AS SELECT customer, total FROM sales.orders WHERE total > 5 WITH CHECK OPTION;
CREATE VIEW biggest AS SELECT max(total) AS top FROM big_orders;
CREATE VIEW counted AS SELECT order_count() AS n;
CREATE MATERIALIZED VIEW order_totals AS SELECT customer, sum(total) AS spent FROM sales.orders GROUP BY customer;
CREATE TABLE audit (what TEXT, n INTEGER);
CREATE TRIGGER second_trigger AFTER INSERT ON keyed FOR EACH ROW
  BEGIN ATOMIC INSERT INTO audit VALUES ('second', NEW.id); END;
CREATE TRIGGER first_trigger AFTER INSERT ON keyed FOR EACH ROW
  BEGIN ATOMIC INSERT INTO audit VALUES ('first', NEW.id); END;
CREATE ASSERTION few_orders CHECK ((SELECT count(*) FROM sales.orders) < 1000);
CREATE ASSERTION later CHECK (NOT EXISTS (SELECT * FROM tree WHERE id = parent)) DEFERRABLE INITIALLY DEFERRED;
CREATE TABLE docs (id INTEGER PRIMARY KEY, owner VARCHAR(20), secret BOOLEAN);
INSERT INTO docs VALUES (1, 'alice', FALSE), (2, 'bob', FALSE), (3, 'alice', TRUE);
ALTER TABLE docs ENABLE ROW LEVEL SECURITY;
ALTER TABLE docs FORCE ROW LEVEL SECURITY;
CREATE POLICY mine ON docs USING (owner = CURRENT_USER);
CREATE POLICY open_ones ON docs AS RESTRICTIVE FOR SELECT TO alice, reader USING (NOT secret);
CREATE POLICY add_mine ON docs FOR INSERT WITH CHECK (owner = CURRENT_USER);
GRANT SELECT, INSERT ON docs TO alice;
GRANT SELECT (customer) ON sales.orders TO reader WITH GRANT OPTION;
GRANT USAGE ON SEQUENCE counter TO writer;
GRANT USAGE ON DOMAIN positive TO PUBLIC;
GRANT EXECUTE ON FUNCTION twice TO alice;
GRANT SELECT ON big_orders TO reader;
COMMENT ON TABLE everything IS 'every type';
COMMENT ON COLUMN everything.body IS 'it''s text';
COMMENT ON VIEW big_orders IS 'over five';
COMMENT ON MATERIALIZED VIEW order_totals IS 'refreshed';
COMMENT ON SCHEMA sales IS 'the shop';
COMMENT ON SEQUENCE counter IS 'counts';
COMMENT ON FUNCTION order_count IS 'how many';
COMMENT ON TRIGGER first_trigger IS 'runs';
COMMENT ON DOMAIN positive IS 'above zero';
COMMENT ON TYPE mood IS 'feelings';
GRANT USAGE ON TYPE mood TO PUBLIC;
CREATE TABLE people_ci (id INTEGER PRIMARY KEY, email citext UNIQUE);
INSERT INTO people_ci VALUES (1, 'Ann@X.com');
COMMENT ON INDEX keyed_label IS 'labels are unique';
CREATE TABLE once (id INTEGER PRIMARY KEY, tag TEXT);
CREATE UNIQUE INDEX once_tag ON once (tag) NULLS NOT DISTINCT;
INSERT INTO once VALUES (1, NULL);
CREATE FUNCTION upto(n INTEGER) RETURNS TABLE (k INTEGER) BEGIN
  DECLARE i INTEGER DEFAULT 0; WHILE i < n DO SET i = i + 1; SET k = i; RETURN NEXT; END WHILE; END;
CREATE TABLE stock (id INTEGER PRIMARY KEY, qty INTEGER);
INSERT INTO stock VALUES (1, 10);
CREATE FUNCTION take(k int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN UPDATE stock SET qty = qty - 1 WHERE id = k;
  RETURN (SELECT qty FROM stock WHERE id = k); END $$;
CREATE FUNCTION peek(k int) RETURNS int STABLE STRICT LANGUAGE plpgsql AS $$ BEGIN RETURN (SELECT qty FROM stock
  WHERE id = k); END $$;
CREATE FUNCTION restock(k int, n int) RETURNS int LANGUAGE sql AS $$ UPDATE stock SET qty = qty + n WHERE id = k;
  SELECT qty FROM stock WHERE id = k $$;
GRANT USAGE ON SCHEMA sales TO reader;
GRANT CREATE ON SCHEMA sales TO writer WITH GRANT OPTION;
ALTER DEFAULT PRIVILEGES IN SCHEMA sales GRANT SELECT ON TABLES TO reader;
ALTER DEFAULT PRIVILEGES FOR ROLE writer GRANT USAGE ON SEQUENCES TO PUBLIC;
CREATE TABLE sales.returns (id INTEGER);
CREATE TEMPORARY TABLE scratch (x INTEGER);
INSERT INTO scratch VALUES (1);
"""


def fixed(dsadb, cli, work):
    # The statements, run through the command line tool's own reader.
    script = os.path.join(work, "fixed.sql")
    snap = os.path.join(work, "fixed.db")
    with open(script, "w", encoding="utf-8") as f:
        f.write(FIXED)
    with open(script, "rb") as f:
        done = subprocess.run([cli, "--save", snap], stdin=f, capture_output=True)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    db = dsadb.connect(load=snap)
    text = db.dump()
    for needle in ("CREATE ROLE \"reader\"", "GRANT \"writer\" TO \"alice\" WITH ADMIN OPTION",
                   "CREATE SCHEMA \"owned\" AUTHORIZATION \"alice\"", "CREATE COLLATION \"folded\"",
                   "CREATE DOMAIN \"positive\"", "CREATE TYPE \"mood\" AS ENUM", "CREATE SEQUENCE \"counter\"",
                   "PARTITION OF \"events\"", "CREATE FOREIGN TABLE \"outside\"", "CREATE MODULE \"tools\"",
                   "CREATE MATERIALIZED VIEW \"order_totals\"", "REFRESH MATERIALIZED VIEW \"order_totals\"",
                   "CREATE ASSERTION \"later\"", "FORCE ROW LEVEL SECURITY", "AS RESTRICTIVE FOR SELECT",
                   "WITH GRANT OPTION", "COMMENT ON INDEX \"keyed_label\"", "OVERRIDING SYSTEM VALUE",
                   "SELECT SETVAL('spent', 2, TRUE)", 'DEFAULT NEXT VALUE FOR "ticket_numbers"',
                   'ALTER SEQUENCE "ticket_numbers" OWNED BY "tickets"."no"', 'CREATE SCHEMA "moved" AUTHORIZATION "reader"',
                   'DEFAULT CAST(ARRAY[] AS TEXT ARRAY)', "word TEXT DEFAULT 'hi', n INTEGER = order_count()",
                   'CREATE UNIQUE INDEX "once_tag" ON "once" ("tag") NULLS NOT DISTINCT',
                   'COMMENT ON TYPE "mood" IS', 'GRANT USAGE ON TYPE "mood" TO PUBLIC', '"email" TEXT COLLATE NOCASE',
                   'GRANT USAGE ON SCHEMA "sales" TO "reader"', 'GRANT CREATE ON SCHEMA "sales" TO "writer" WITH GRANT',
                   'ALTER DEFAULT PRIVILEGES FOR ROLE "dsadb" IN SCHEMA "sales" GRANT SELECT ON TABLES TO "reader"',
                   'ALTER DEFAULT PRIVILEGES FOR ROLE "writer" GRANT USAGE ON SEQUENCES TO PUBLIC',
                   'GRANT SELECT ON TABLE "sales"."returns" TO "reader"'):
        check(needle in text, True, needle)
    check("scratch" in text, False, "temporary tables are left out")
    again = reload(dsadb, cli, work, text, "fixed-again")
    second = again.dump()
    if second != text:
        import difflib
        diff = "\n".join(difflib.unified_diff(text.splitlines(), second.splitlines(), lineterm="", n=1))
        raise AssertionError("the dump of the loaded dump differs:\n" + diff[:6000])
    CHECKS[0] += 1
    for table in tables_of(db):
        if table[1] == "history":
            # The rows' ROW START is when they were loaded.
            check(again.execute("SELECT id, v FROM history"), [(1, 2)], table)
            continue
        check(contents(again, table), contents(db, table), table)
    # Behaviour after loading: sequences, identities, triggers, policies,
    # privileges, partitions, assertions.
    for sql in ("SELECT NEXT VALUE FOR counter", "SELECT NEXT VALUE FOR ring", "SELECT NEXT VALUE FOR sales.numbers"):
        check(again.execute(sql), db.execute(sql), sql)
    for conn in (db, again):
        try:
            conn.execute("SELECT NEXT VALUE FOR spent")
            raise AssertionError("spent sequence handed out a value")
        except dsadb.Error:
            pass
    for conn in (db, again):
        conn.execute("INSERT INTO sales.orders (customer, total) VALUES ('dee', 1)")
        conn.execute("INSERT INTO keyed (label) VALUES ('c')")
        conn.execute("INSERT INTO tickets (label) VALUES ('c')")
        conn.execute("INSERT INTO late_identity (v) VALUES ('r')")
    check(again.execute("SELECT * FROM tickets ORDER BY no"), db.execute("SELECT * FROM tickets ORDER BY no"),
          "sequence default continues")
    check(again.execute("SELECT * FROM late_identity ORDER BY id"), [(3, "p"), (4, "q"), (5, "r")],
          "added identity continues")
    check(again.execute("SELECT * FROM sales.orders ORDER BY id"), db.execute("SELECT * FROM sales.orders ORDER BY id"),
          "identity continues")
    check(again.execute("SELECT * FROM keyed ORDER BY id"), db.execute("SELECT * FROM keyed ORDER BY id"),
          "identity by default continues")
    check(again.execute("SELECT * FROM audit"), db.execute("SELECT * FROM audit"), "triggers in order")
    check(again.execute("SELECT * FROM order_totals ORDER BY 1"), db.execute("SELECT * FROM order_totals ORDER BY 1"),
          "materialized view rows")
    check(again.execute("SELECT * FROM events_2024"), [(1, "2024-05-01", "in")], "partition")
    check(again.execute("SELECT twice(4), twice('ab'), order_count()"), db.execute("SELECT twice(4), twice('ab'), order_count()"),
          "routines")
    sql = "SELECT greeting('x'), greeting(word => 'yo', who => 'z'), greeting('w', n => 0)"
    check(again.execute(sql), db.execute(sql), "defaults and named arguments")
    check(again.execute("SELECT * FROM upto(3)"), [(1,), (2,), (3,)], "a table function's SQL/PSM body")
    # PL/pgSQL and LANGUAGE sql functions that change data, with their volatility.
    sql = "SELECT take(1), peek(1), restock(1, 5), peek(NULL)"
    check(again.execute(sql), db.execute(sql), "functions that change data")
    check(again.execute("SELECT proname, provolatile FROM pg_proc WHERE proname IN ('take', 'peek', 'restock') "
                        "ORDER BY 1"), [("peek", "s"), ("restock", "v"), ("take", "v")], "volatility")
    try:
        again.execute("INSERT INTO once VALUES (2, NULL)")
        raise AssertionError("NULLS NOT DISTINCT lost")
    except dsadb.Error:
        pass
    for conn in (db, again):
        conn.execute("SET SESSION AUTHORIZATION alice")
    check(again.execute("SELECT id FROM docs ORDER BY id"), db.execute("SELECT id FROM docs ORDER BY id"), "policies")
    for conn in (db, again):
        try:
            conn.execute("SELECT * FROM everything")
            raise AssertionError("alice reads everything")
        except dsadb.Error as e:
            check(e.sqlstate, "42501", "privileges")
        conn.execute("SET SESSION AUTHORIZATION DEFAULT")
    try:
        again.execute("INSERT INTO tree VALUES (9, 9)")
        raise AssertionError("assertion not checked")
    except dsadb.Error:
        CHECKS[0] += 1
    check(again.execute("SELECT comment FROM information_schema.comments WHERE object_name = 'everything' "
                        "AND column_name IS NULL"), [("every type",)], "comments")
    db.close()
    again.close()


def main():
    dsadb = load(sys.argv[1])
    cli = sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 30
    generator = load(os.path.join(os.path.dirname(os.path.abspath(__file__)), "show_create.py"), "show_create")
    work = tempfile.mkdtemp(prefix="dsadb-dump-")
    try:
        rounds(dsadb, cli, generator, count, work)
        fixed(dsadb, cli, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("dump checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
