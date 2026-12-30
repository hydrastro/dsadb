#!/usr/bin/env python3
"""dsadb --serve: PostgreSQL's protocol, checked with psycopg and psql.

Simple and extended queries, every type in text and binary, parameters
($n, typed and untyped), prepared statements, command tags, errors with
their SQLSTATE, failed transaction blocks, multi-statement queries as one
transaction, COPY FROM STDIN and TO STDOUT, server-side cursors, the
reports drivers read, sessions of their own (SET,
search_path), a transaction block holding the database while others
wait, disconnects and the idle-in-transaction timeout, group commit of
concurrent writers that survives a restart, and psql and pgbench when
installed.

Usage: server.py DSADB_CLI
"""
import datetime
import decimal
import logging
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
from postgres_fixture import TCP, endpoint
import threading
import time

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, directory=None, extra=()):
        self.port = free_port()
        self.socket_dir = tempfile.mkdtemp(prefix="dsadb-sock-")
        args = [program]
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

    def dsn(self, **extra):
        text = "host=127.0.0.1 port=%d user=tester dbname=db" % self.port
        for k, v in extra.items():
            text += " %s=%s" % (k, v)
        return text

    def stop(self):
        self.process.terminate()
        _, err = self.process.communicate(timeout=20)
        shutil.rmtree(self.socket_dir, ignore_errors=True)
        check(self.process.returncode, 0, err)
        return err


def like_escapes(psycopg, server):
    """A session of the server escapes LIKE with a backslash by default, as
    PostgreSQL does (Django's and Rails' escaped patterns rely on it), in
    the interpreter, the fast filters, index ranges and parameters;
    ESCAPE '' turns it off, and a pattern ending in the escape is 22025."""
    conn = psycopg.connect(server.dsn(), autocommit=True)
    q = lambda sql, *args: conn.execute(sql, args or None).fetchall()
    check(q("SELECT 'pg_monitor' LIKE 'pg\\_%', 'pgxmonitor' LIKE 'pg\\_%', '50%' LIKE '%\\%', "
            "'50x' LIKE '%\\%', 'a_b' LIKE 'a\\_b' ESCAPE '', 'A_B' ILIKE 'a\\_b'"),
          [(True, False, True, False, False, True)], "LIKE's backslash")
    conn.execute("CREATE TABLE like_t (name TEXT PRIMARY KEY, other TEXT)")
    conn.execute("INSERT INTO like_t VALUES ('a_1', 'a_1'), ('ab1', 'ab1'), ('a%2', 'a%2'), ('b\\x', 'b\\x')")
    for column in ("name", "other"):
        check(q("SELECT name FROM like_t WHERE %s LIKE 'a\\_%%' ORDER BY 1" % column), [("a_1",)], (column, "_"))
        check(q("SELECT name FROM like_t WHERE %s LIKE %%s ORDER BY 1" % column, "a\\%%"), [("a%2",)],
              (column, "a parameter"))
        check(q("SELECT name FROM like_t WHERE %s LIKE 'b\\\\%%' ORDER BY 1" % column), [("b\\x",)],
              (column, "an escaped backslash"))
        check(q("SELECT count(*) FROM like_t WHERE %s LIKE 'a%%'" % column), [(3,)], (column, "a prefix"))
    # Django's contains lookup, escaped as its PostgreSQL backend writes it.
    check(q("SELECT name FROM like_t WHERE name LIKE '%%' || REPLACE(REPLACE(REPLACE(%s, E'\\\\', "
            "E'\\\\\\\\'), E'%%', E'\\\\%%'), E'_', E'\\\\_') || '%%' ORDER BY 1", "%"), [("a%2",)],
          "Django's escaped contains")
    try:
        q("SELECT 'x' LIKE 'x\\'")
        check("matched", "an error", "a trailing escape")
    except psycopg.Error as e:
        check(e.sqlstate, "22025", "a trailing escape")
    conn.execute("DROP TABLE like_t")
    conn.close()


def null_order(psycopg, server, program):
    """A server sorts NULLs above every value, as PostgreSQL does: last
    ascending, first descending, in ORDER BY, windows and ordered
    aggregates; SET default_null_order or --set changes it."""
    conn = psycopg.connect(server.dsn(), autocommit=True)
    q = lambda sql: conn.execute(sql).fetchall()
    check(q("SHOW default_null_order"), [("nulls_last_on_asc_first_on_desc",)], "a server's NULL order")
    conn.execute("CREATE TABLE null_t (id INTEGER, s TEXT)")
    conn.execute("INSERT INTO null_t VALUES (1, NULL), (2, 'b'), (3, 'a')")
    check(q("SELECT id FROM null_t ORDER BY s"), [(3,), (2,), (1,)], "NULLs last ascending")
    check(q("SELECT id FROM null_t ORDER BY s DESC"), [(1,), (2,), (3,)], "NULLs first descending")
    check(q("SELECT array_agg(id ORDER BY s), string_agg(id::text, ',' ORDER BY s DESC) FROM null_t"),
          [([3, 2, 1], "1,2,3")], "ordered aggregates")
    check(q("SELECT id, rank() OVER (ORDER BY s) FROM null_t ORDER BY id"), [(1, 3), (2, 2), (3, 1)], "a window")
    conn.execute("SET default_null_order = nulls_first_on_asc_last_on_desc")
    check(q("SELECT id FROM null_t ORDER BY s"), [(1,), (3,), (2,)], "SET")
    conn.execute("DROP TABLE null_t")
    conn.close()
    other = Server(program, extra=("--set", "default_null_order=nulls_first"))
    try:
        conn = psycopg.connect(other.dsn(), autocommit=True)
        check(conn.execute("SHOW default_null_order").fetchall(), [("nulls_first",)], "--set")
        conn.close()
    finally:
        other.stop()


def timestamptz_reading(psycopg, server):
    """A server reads timestamptz as PostgreSQL does (timestamptz_model):
    an instant shown, cast, extracted, truncated, formatted and moved by
    days in the session's zone, through daylight saving; AT TIME ZONE is
    PostgreSQL's; typed literals are named as their type. SET
    timestamptz_model = standard gives SQL's reading back."""
    conn = psycopg.connect(server.dsn(), autocommit=True)
    q = lambda sql: conn.execute(sql).fetchall()
    check(q("SHOW timestamptz_model"), [("postgresql",)], "a server's timestamptz model")
    check(q("SHOW at_time_zone"), [("postgresql",)], "a server's AT TIME ZONE")
    conn.execute("SET TIME ZONE 'Europe/Rome'")
    check(q("SELECT CAST(TIMESTAMPTZ '2030-07-02 03:04:05+00' AS TEXT), "
            "CAST(date_trunc('day', TIMESTAMPTZ '2030-03-31 12:00:00+00') AS TEXT), "
            "CAST(TIMESTAMPTZ '2030-03-30 12:00:00+01' + INTERVAL '1 day' AS TEXT), "
            "to_char(TIMESTAMPTZ '2030-01-02 23:04:05+00', 'YYYY-MM-DD HH24:MI')"),
          [("2030-07-02 05:04:05+02", "2030-03-31 00:00:00+01", "2030-03-31 12:00:00+02", "2030-01-03 00:04")],
          "the session's zone, through daylight saving")
    check(q("SELECT CAST(extract(hour FROM TIMESTAMPTZ '2026-01-01 23:30:00+00') AS INTEGER), "
            "CAST(extract(timezone FROM TIMESTAMPTZ '2030-01-02 00:00:00+00') AS INTEGER), "
            "CAST(pg_typeof(now() AT TIME ZONE 'UTC') AS TEXT), date_part('day', DATE '2030-01-02')"),
          [(0, 3600, "timestamp without time zone", 2.0)], "extract, AT TIME ZONE and date_part")
    names = [d.name for d in conn.execute("SELECT DATE '2020-01-01', TIMESTAMPTZ '2020-01-01 00:00:00+00', "
                                          "INTERVAL '1' DAY, TEXT 'x', JSONB '{}'").description]
    check(names, ["date", "timestamptz", "interval", "text", "jsonb"], "typed literals named as their types")
    conn.execute("SET timestamptz_model = standard")
    check(q("SELECT CAST(TIMESTAMPTZ '2030-07-02 03:04:05+00' AS TEXT)"), [("2030-07-02 03:04:05+00:00",)],
          "SQL's reading")
    conn.execute("SET timestamptz_model = postgresql")
    conn.execute("SET TIME ZONE 'UTC'")
    conn.close()


def wire_types(psycopg, server):
    """RowDescription types columns as PostgreSQL does: int2 for SMALLINT
    (and its MIN and MAX), int8 for COUNT, integer SUMs, ROW_NUMBER, RANK
    and DENSE_RANK, varchar and bpchar with their lengths, numeric with its
    precision and scale (none when unconstrained); binary results take
    those widths."""
    conn = psycopg.connect(server.dsn(), autocommit=True)
    conn.execute("CREATE TABLE wire_t (i INTEGER, s SMALLINT, v VARCHAR(20), ch CHAR(3), n NUMERIC(10,2), u NUMERIC)")
    conn.execute("INSERT INTO wire_t VALUES (1, 2, 'x', 'ab', 1.5, 2.25), (-5, -7, 'z', 'c', -2.75, 3)")
    want = [("i", 23, 4, None), ("s", 21, 2, None), ("v", 1043, None, 20), ("ch", 1042, None, 3),
            ("n", 1700, None, (10, 2)), ("u", 1700, None, None), ("count", 20, 8, None), ("sum", 20, 8, None),
            ("max", 21, 2, None), ("row_number", 20, 8, None), ("rank", 20, 8, None), ("sum", 20, 8, None)]
    sql = ("SELECT i, s, v, ch, n, u, count(*) OVER (), sum(i) OVER (), max(s) OVER (), row_number() OVER (ORDER BY i), "
           "rank() OVER (ORDER BY i), sum(s) OVER () FROM wire_t ORDER BY i")
    for binary in (False, True):
        cur = conn.cursor(binary=binary)
        cur.execute(sql)
        got = []
        for d in cur.description:
            extra = d.display_size if d.type_code in (1042, 1043) else \
                (d.precision, d.scale) if d.type_code == 1700 and d.precision is not None else None
            got.append((d.name, d.type_code, d.internal_size if d.type_code in (20, 21, 23) else None, extra))
        check(got, want, ("RowDescription", binary))
        check(cur.fetchall(), [(-5, -7, "z", "c  ", decimal.Decimal("-2.75"), decimal.Decimal("3"), 2, -4, 2, 1, 1, -5),
                               (1, 2, "x", "ab ", decimal.Decimal("1.50"), decimal.Decimal("2.25"), 2, -4, 2, 2, 2, -5)],
              ("values", binary))
    cur = conn.cursor(binary=True)
    cur.execute("SELECT count(*), sum(i), min(s), max(s) FROM wire_t")
    check(cur.fetchall(), [(2, -4, -7, 2)], "binary aggregates")
    check([d.type_code for d in cur.description], [20, 20, 21, 21], "aggregate types")
    # SMALLINT's operators keep it, as PostgreSQL's int2 ones; beside an
    # INTEGER it is INTEGER; past its range it fails.
    sql = ("SELECT s + s, -s, abs(s), s * 2::smallint, s + 1, coalesce(s, s), CASE WHEN i > 0 THEN s ELSE -s END "
           "FROM wire_t ORDER BY i")
    for binary in (False, True):
        cur = conn.cursor(binary=binary)
        cur.execute(sql)
        check([(d.type_code, d.internal_size) for d in cur.description], [(21, 2)] * 4 + [(23, 4)] + [(21, 2)] * 2,
              ("SMALLINT expressions", binary))
        check(cur.fetchall(), [(-14, 7, 7, -14, -6, -7, 7), (4, -2, 2, 4, 3, 2, 2)], ("their values", binary))
    try:
        conn.execute("SELECT s * 30000::smallint FROM wire_t")
        check("ran", "an error", "SMALLINT past its range")
    except psycopg.Error as e:
        check((e.sqlstate, e.diag.message_primary), ("22003", "smallint out of range"), "SMALLINT past its range")
    conn.execute("DROP TABLE wire_t")
    conn.close()


def text_kept_types(psycopg, server):
    """uuid, json, inet, cidr, macaddr and macaddr8 columns and their arrays
    are described with PostgreSQL's types, so psycopg reads UUID, dict and
    ipaddress objects; binary results and parameters take PostgreSQL's
    binary forms (16 bytes for a uuid, family, mask and address for inet
    and cidr, 6 or 8 bytes for a MAC address)."""
    import ipaddress
    import uuid
    from psycopg.types.json import Json
    conn = psycopg.connect(server.dsn(), autocommit=True)
    conn.execute("CREATE TABLE kept_t (u uuid, j json, i inet, n cidr, m macaddr, m8 macaddr8, us uuid[], ns inet[])")
    conn.execute("INSERT INTO kept_t VALUES ('A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11', '{\"a\": [1, 2]}', "
                 "'192.168.1.5/24', '10.1.0.0/16', '08-00-2B-01-02-03', '08:00:2b:01:02:03:04:05', "
                 "'{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11}', '{::1}')")
    conn.execute("INSERT INTO kept_t (u, j, i, n) VALUES (%s, %s, %s, %s)",
                 (uuid.UUID("b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"), Json({"b": 2}), ipaddress.ip_interface("::1/128"),
                  ipaddress.ip_network("2001:db8::/32")))
    first = (uuid.UUID("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"), {"a": [1, 2]},
             ipaddress.ip_interface("192.168.1.5/24"), ipaddress.ip_network("10.1.0.0/16"))
    second = (uuid.UUID("b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"), {"b": 2}, ipaddress.ip_address("::1"),
              ipaddress.ip_network("2001:db8::/32"))
    cur = conn.execute("SELECT u, j, i, n, m, m8, us, ns FROM kept_t ORDER BY u")
    check([d.type_code for d in cur.description], [2950, 114, 869, 650, 829, 774, 2951, 1041], "text types")
    check(cur.fetchall(), [first + ("08:00:2b:01:02:03", "08:00:2b:01:02:03:04:05",
                                    [uuid.UUID("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11")], [ipaddress.ip_address("::1")]),
                           second + (None, None, None, None)], "their values")
    cur = conn.cursor(binary=True)
    cur.execute("SELECT u, j, i, n, m, m8 FROM kept_t ORDER BY u")
    check(cur.fetchall(), [first + (b"\x08\x00\x2b\x01\x02\x03", b"\x08\x00\x2b\x01\x02\x03\x04\x05"),
                           second + (None, None)], "binary values")
    cur = conn.cursor(binary=True)
    cur.execute("SELECT count(*) FROM kept_t WHERE u = %s AND i = %s",
                (uuid.UUID("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"), ipaddress.ip_interface("192.168.1.5/24")))
    check(cur.fetchall(), [(1,)], "binary parameters")
    cur = conn.execute("SELECT gen_random_uuid(), '1.2.3.4'::inet, network('10.1.2.3/8'), '{}'::json")
    check([d.type_code for d in cur.description], [2950, 869, 650, 114], "expressions of the types")
    try:
        conn.execute("INSERT INTO kept_t (u) VALUES ('nope')")
        check("ran", "an error", "a uuid that is none")
    except psycopg.Error as e:
        check((e.sqlstate, e.diag.message_primary), ("22P02", 'invalid input syntax for type uuid: "nope"'),
              "a uuid that is none")
    conn.execute("DROP TABLE kept_t")
    conn.close()


def range_wire(psycopg, server):
    """Range columns are described with PostgreSQL's range types, so
    psycopg reads Range objects, in text and in binary (PostgreSQL's
    range_send), and binary Range parameters (range_recv) bind."""
    from psycopg.types.range import Range
    conn = psycopg.connect(server.dsn(), autocommit=True)
    conn.execute("SET TIME ZONE 'UTC'")
    conn.execute("CREATE TABLE range_t (id int, a int4range, b int8range, n numrange, d daterange, t tsrange, "
                 "z tstzrange)")
    conn.execute("INSERT INTO range_t VALUES (1, '[1,5)', '[10,20]', '[1.5,2.50)', '[2020-01-01,2020-02-01)', "
                 "'[2020-01-01 10:00,2020-01-01 11:00)', '[2020-01-01 10:00+00,)'), "
                 "(2, 'empty', '(,)', '(,3]', 'empty', 'empty', 'empty')")
    conn.execute("INSERT INTO range_t (id, a, n, d) VALUES (3, %s, %s, %s)",
                 (Range(3, 7, "[]"), Range(decimal.Decimal("1.5"), None),
                  Range(datetime.date(2021, 1, 1), datetime.date(2021, 1, 5))))
    want = [(Range(1, 5), Range(10, 21), Range(decimal.Decimal("1.5"), decimal.Decimal("2.50")),
             Range(datetime.date(2020, 1, 1), datetime.date(2020, 2, 1)),
             Range(datetime.datetime(2020, 1, 1, 10), datetime.datetime(2020, 1, 1, 11)),
             Range(datetime.datetime(2020, 1, 1, 10, tzinfo=datetime.timezone.utc), None)),
            (Range(empty=True), Range(None, None, "()"), Range(None, decimal.Decimal("3"), "(]"), Range(empty=True),
             Range(empty=True), Range(empty=True)),
            (Range(3, 8), None, Range(decimal.Decimal("1.5"), None), Range(datetime.date(2021, 1, 1),
                                                                           datetime.date(2021, 1, 5)), None, None)]
    for binary in (False, True):
        cur = conn.cursor(binary=binary)
        cur.execute("SELECT a, b, n, d, t, z FROM range_t ORDER BY id")
        check([d.type_code for d in cur.description], [3904, 3926, 3906, 3912, 3908, 3910], ("range types", binary))
        check(cur.fetchall(), want, ("ranges", binary))
    cur = conn.cursor(binary=True)
    cur.execute("SELECT id FROM range_t WHERE a && %s ORDER BY id", (Range(4, 6),))
    check(cur.fetchall(), [(1,), (3,)], "a binary range parameter")
    conn.execute("DROP TABLE range_t")
    conn.close()


def infinite_wire(psycopg, server):
    """Infinite dates and timestamps on the wire: 'infinity' and
    '-infinity' in text, the int32's ends for a date and the int64's for
    a timestamp in binary (PostgreSQL's date_send and timestamp_send,
    range bounds too), and binary parameters with those ends bind them."""
    from psycopg.adapt import Dumper, Loader

    class Raw(Loader):
        format = psycopg.pq.Format.BINARY

        def load(self, data):
            return bytes(data)

    class Text(Loader):
        def load(self, data):
            return bytes(data).decode()

    class Day:
        def __init__(self, raw):
            self.raw = raw

    class Instant(Day):
        pass

    class DayDumper(Dumper):
        format = psycopg.pq.Format.BINARY
        oid = 1082

        def dump(self, obj):
            return obj.raw

    class InstantDumper(DayDumper):
        oid = 1114

    top4, bottom4 = b"\x7f\xff\xff\xff", b"\x80\x00\x00\x00"
    top8, bottom8 = b"\x7f" + b"\xff" * 7, b"\x80" + b"\x00" * 7
    conn = psycopg.connect(server.dsn(), autocommit=True)
    for oid in (1082, 1114, 1184, 3912):
        conn.adapters.register_loader(oid, Raw)
        conn.adapters.register_loader(oid, Text)
    conn.adapters.register_dumper(Day, DayDumper)
    conn.adapters.register_dumper(Instant, InstantDumper)
    query = ("SELECT 'infinity'::date, '-infinity'::date, 'infinity'::timestamp, '-infinity'::timestamptz, "
             "daterange('2020-01-01', 'infinity')")
    cur = conn.cursor()
    cur.execute(query)
    check(cur.fetchall(), [("infinity", "-infinity", "infinity", "-infinity", "[2020-01-01,infinity)")],
          "infinity in text")
    cur = conn.cursor(binary=True)
    cur.execute(query)
    check(cur.fetchall(), [(top4, bottom4, top8, bottom8,
                            b"\x02" + b"\x00\x00\x00\x04" + struct.pack(">i", 7305) +
                            b"\x00\x00\x00\x04" + top4)], "infinity in binary")
    cur.execute("SELECT CAST(%s AS TEXT), CAST(%s AS TEXT), CAST(%s AS TEXT), CAST(%s AS TEXT)",
                (Day(top4), Day(bottom4), Instant(top8), Instant(bottom8)))
    check(cur.fetchall(), [("infinity", "-infinity", "infinity", "-infinity")], "infinite binary parameters")
    cur.execute("SELECT CAST(%s AS TEXT)", (Day(struct.pack(">i", 7305)),))
    check(cur.fetchall(), [("2020-01-01",)], "a finite binary date")
    conn.close()


def multirange_wire(psycopg, server):
    """Multirange columns are described with PostgreSQL's multirange types,
    so psycopg reads Multirange objects, in text and in binary
    (multirange_send), and binary Multirange parameters bind."""
    from psycopg.types.multirange import Multirange
    from psycopg.types.range import Range
    conn = psycopg.connect(server.dsn(), autocommit=True)
    conn.execute("SET TIME ZONE 'UTC'")
    conn.execute("CREATE TABLE mrange_t (id int, a int4multirange, n nummultirange, d datemultirange, "
                 "z tstzmultirange)")
    conn.execute("INSERT INTO mrange_t VALUES (1, '{[1,5), [7,9]}', '{[1.5,2.50)}', '{[2020-01-01,2020-02-01)}', "
                 "'{[2020-01-01 10:00+00,)}'), (2, '{}', '{(,3]}', '{}', '{}')")
    conn.execute("INSERT INTO mrange_t (id, a) VALUES (3, %s)", (Multirange([Range(3, 7, "[]"), Range(20, 30)]),))
    want = [(Multirange([Range(1, 5), Range(7, 10)]),
             Multirange([Range(decimal.Decimal("1.5"), decimal.Decimal("2.50"))]),
             Multirange([Range(datetime.date(2020, 1, 1), datetime.date(2020, 2, 1))]),
             Multirange([Range(datetime.datetime(2020, 1, 1, 10, tzinfo=datetime.timezone.utc), None)])),
            (Multirange(), Multirange([Range(None, decimal.Decimal("3"), "(]")]), Multirange(), Multirange()),
            (Multirange([Range(3, 8), Range(20, 30)]), None, None, None)]
    for binary in (False, True):
        cur = conn.cursor(binary=binary)
        cur.execute("SELECT a, n, d, z FROM mrange_t ORDER BY id")
        check([d.type_code for d in cur.description], [4451, 4532, 4535, 4534], ("multirange types", binary))
        check(cur.fetchall(), want, ("multiranges", binary))
    cur = conn.cursor(binary=True)
    cur.execute("SELECT id FROM mrange_t WHERE a && %s ORDER BY id", (Multirange([Range(4, 6), Range(25, 26)]),))
    check(cur.fetchall(), [(1,), (3,)], "a binary multirange parameter")
    conn.execute("DROP TABLE mrange_t")
    conn.close()


def error_fields(psycopg, server):
    """Integrity errors carry PostgreSQL's fields beside the message, the
    ones drivers read (psycopg's diag, pgx's PgError, node-postgres'):
    the constraint, table, schema and column, and the DETAIL with the key
    or the failing row."""
    conn = psycopg.connect(server.dsn(), autocommit=True)
    conn.execute("DROP TABLE IF EXISTS fld_c, fld_p, fld_u, fld_n")
    conn.execute("CREATE TABLE fld_u (id int PRIMARY KEY, a text UNIQUE, b int, c int, "
                 "CONSTRAINT fld_u_bc UNIQUE (b, c))")
    conn.execute("INSERT INTO fld_u VALUES (1, 'x', 1, 2)")
    conn.execute("CREATE TABLE fld_n (id int PRIMARY KEY, n text NOT NULL, k int CHECK (k > 0))")
    conn.execute("INSERT INTO fld_n VALUES (5, 'a', 5)")
    conn.execute("CREATE TABLE fld_p (id int PRIMARY KEY)")
    conn.execute("CREATE TABLE fld_c (id int PRIMARY KEY, p int REFERENCES fld_p)")
    conn.execute("INSERT INTO fld_p VALUES (1)")
    conn.execute("INSERT INTO fld_c VALUES (1, 1)")
    cases = [
        ("INSERT INTO fld_u VALUES (1, 'y', 3, 4)",
         ("23505", 'duplicate key value violates unique constraint "fld_u_pkey"', "Key (id)=(1) already exists.",
          "fld_u_pkey", "fld_u", "public", None)),
        ("INSERT INTO fld_u VALUES (2, 'x', 3, 4)",
         ("23505", 'duplicate key value violates unique constraint "fld_u_a_key"', "Key (a)=(x) already exists.",
          "fld_u_a_key", "fld_u", "public", None)),
        ("INSERT INTO fld_u VALUES (3, 'z', 1, 2)",
         ("23505", 'duplicate key value violates unique constraint "fld_u_bc"', "Key (b, c)=(1, 2) already exists.",
          "fld_u_bc", "fld_u", "public", None)),
        ("INSERT INTO fld_n VALUES (1, NULL, 1)",
         ("23502", 'null value in column "n" of relation "fld_n" violates not-null constraint',
          "Failing row contains (1, null, 1).", None, "fld_n", "public", "n")),
        ("UPDATE fld_n SET n = NULL WHERE id = 5",
         ("23502", 'null value in column "n" of relation "fld_n" violates not-null constraint',
          "Failing row contains (5, null, 5).", None, "fld_n", "public", "n")),
        ("INSERT INTO fld_n VALUES (3, 'a', -1)",
         ("23514", 'new row for relation "fld_n" violates check constraint "fld_n_k_check"',
          "Failing row contains (3, a, -1).", "fld_n_k_check", "fld_n", "public", None)),
        ("INSERT INTO fld_c VALUES (2, 9)",
         ("23503", 'insert or update on table "fld_c" violates foreign key constraint "fld_c_p_fkey"',
          'Key (p)=(9) is not present in table "fld_p".', "fld_c_p_fkey", "fld_c", "public", None)),
        ("DELETE FROM fld_p WHERE id = 1",
         ("23503", 'update or delete on table "fld_p" violates foreign key constraint "fld_c_p_fkey" on table '
          '"fld_c"', 'Key (id)=(1) is still referenced from table "fld_c".', "fld_c_p_fkey", "fld_c", "public",
          None)),
        ("ALTER TABLE fld_n ADD CONSTRAINT fld_n_big CHECK (k > 10)",
         ("23514", 'check constraint "fld_n_big" of relation "fld_n" is violated by some row', None,
          "fld_n_big", "fld_n", "public", None)),
    ]
    for sql, want in cases:
        try:
            conn.execute(sql)
            got = None
        except psycopg.Error as e:
            d = e.diag
            got = (e.sqlstate, d.message_primary, d.message_detail, d.constraint_name, d.table_name,
                   d.schema_name, d.column_name)
        check(got, want, sql)
    conn.execute("DROP TABLE fld_c, fld_p, fld_u, fld_n")
    conn.close()


def prepared_again(psycopg, server):
    """A statement prepared on the server (psycopg prepares one after a few
    runs; here at once) goes on after DDL elsewhere, prepared again as
    PostgreSQL plans a cached statement again; only a change of its
    result's columns fails it (0A000), each time, as PostgreSQL does."""
    a = psycopg.connect(server.dsn(), autocommit=True, prepare_threshold=0)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE again_t (id INTEGER PRIMARY KEY, v TEXT)")
    a.execute("INSERT INTO again_t VALUES (%s, %s), (%s, %s)", (1, "one", 2, "two"))
    q = lambda: a.execute("SELECT v FROM again_t WHERE id = %s", (1,)).fetchall()
    check(q(), [("one",)], "prepared")
    for ddl in ("CREATE TABLE again_other (x INTEGER)", "CREATE INDEX again_v ON again_t (v)",
                "CREATE SCHEMA again_s", "ALTER TABLE again_t ADD COLUMN w INTEGER", "DROP TABLE again_other"):
        b.execute(ddl)
        check(q(), [("one",)], ("after DDL elsewhere", ddl))
        a.execute("UPDATE again_t SET v = v WHERE id = %s", (2,))
    star = lambda: a.execute("SELECT * FROM again_t WHERE id = %s", (1,)).fetchall()
    check(star(), [(1, "one", None)], "a star")
    b.execute("ALTER TABLE again_t ADD COLUMN z INTEGER")
    for _ in range(2):
        try:
            star()
            check("ran", "an error", "a result that changed")
        except psycopg.Error as e:
            check((e.sqlstate, str(e).strip()), ("0A000", "cached plan must not change result type"), "changed")
    a.execute("DROP TABLE again_t")
    b.execute("DROP SCHEMA again_s")
    # A prepared statement keeps its RowDescription: each Describe still
    # gives the result formats of its Bind, and the column's new length
    # after an ALTER elsewhere.
    a.execute("CREATE TABLE again_d (id INTEGER PRIMARY KEY, v VARCHAR(40), n INTEGER)")
    a.execute("INSERT INTO again_d VALUES (1, 'one', 10)")
    for binary in (False, True, False, True, True, False):
        cur = a.cursor(binary=binary)
        cur.execute("SELECT v, n FROM again_d WHERE id = %s", (1,))
        check((cur.fetchone(), cur.pgresult.fformat(0), cur.pgresult.fformat(1)),
              (("one", 10), int(binary), int(binary)), ("described formats", binary))
        check([(col.name, col.type_code, col.display_size) for col in cur.description],
              [("v", 1043, 40), ("n", 23, None)], ("described columns", binary))
    b.execute("ALTER TABLE again_d ALTER COLUMN v TYPE VARCHAR(80)")
    cur = a.cursor()
    cur.execute("SELECT v, n FROM again_d WHERE id = %s", (1,))
    check([(col.name, col.type_code, col.display_size) for col in cur.description],
          [("v", 1043, 80), ("n", 23, None)], "described again after an ALTER")
    a.execute("DROP TABLE again_d")
    a.close()
    b.close()


def prepared_statements(psycopg, server):
    """PREPARE, DEALLOCATE and DISCARD as PostgreSQL's: the protocol's
    statements (Parse) share PREPARE's names, so DEALLOCATE name drops one
    (psycopg's cache does when it is full) and DEALLOCATE ALL and DISCARD
    ALL drop them all; $n in PREPARE's statement or a routine's body are
    theirs, not the protocol's; pg_prepared_statements lists both kinds."""
    a = psycopg.connect(server.dsn(), autocommit=True, prepare_threshold=0)
    a.execute("CREATE TABLE ps_t (id INTEGER PRIMARY KEY, v VARCHAR(40), n NUMERIC(10,2))")
    a.execute("INSERT INTO ps_t VALUES (1, 'one', 1.50), (2, 'two', 2.50)")
    # $n of PREPARE and of a routine's body, sent with the extended protocol.
    a.execute("PREPARE ps_q AS SELECT v FROM ps_t WHERE id = $1")
    check(a.execute("EXECUTE ps_q(2)").fetchall(), [("two",)], "PREPARE's $1")
    a.execute("CREATE FUNCTION ps_add(x INTEGER) RETURNS INTEGER LANGUAGE SQL RETURN $1 + 1")
    check(a.execute("SELECT ps_add(41)").fetchone(), (42,), "a routine body's $1")
    check(a.execute("SELECT v, n FROM ps_t WHERE id = %s", (1,)).fetchone(), ("one", decimal.Decimal("1.50")),
          "a parameter")
    rows = a.execute("SELECT name, statement, prepare_time IS NOT NULL, parameter_types::text, result_types::text, "
                     "from_sql FROM pg_prepared_statements ORDER BY from_sql DESC, statement").fetchall()
    check(rows[0], ("ps_q", "PREPARE ps_q AS SELECT v FROM ps_t WHERE id = $1", True, None, None, True),
          "PREPARE's statement")
    by_text = {r[1]: r for r in rows[1:]}
    check(by_text["SELECT v, n FROM ps_t WHERE id = $1"][2:],
          (True, "{smallint}", '{"character varying",numeric}', False), "a Parse's statement")
    check(by_text["CREATE TABLE ps_t (id INTEGER PRIMARY KEY, v VARCHAR(40), n NUMERIC(10,2))"][3:],
          ("{}", None, False), "a statement without columns")
    check(all(r[0].startswith("_pg3_") for r in rows[1:]), True, "the protocol's names")
    # psycopg's cache, full, DEALLOCATEs its oldest statement by name.
    a.prepared_max = 2
    for i in range(6):
        check(a.execute("SELECT %s + " + str(i), (i,)).fetchone(), (2 * i,), ("a rotating cache", i))
    # DEALLOCATE ALL: PREPARE's and the protocol's, named; its tag.
    cur = a.execute("DEALLOCATE ALL")
    check(cur.statusmessage, "DEALLOCATE ALL", "DEALLOCATE ALL's tag")
    check(a.execute("SELECT count(*) FROM pg_prepared_statements WHERE name LIKE '_pg3%%' AND "
                    "statement NOT LIKE '%%pg_prepared_statements%%'").fetchone(), (0,), "all deallocated")
    try:
        a.execute("EXECUTE ps_q(1)")
        check("ran", "deallocated", "EXECUTE after DEALLOCATE ALL")
    except psycopg.Error as e:
        check(e.sqlstate, "26000", "PREPARE's statement deallocated")
    # DISCARD ALL: statements, cursors, settings, channels and temporary
    # tables go; not inside a transaction block.
    b = psycopg.connect(server.dsn(), autocommit=True)
    b.execute("PREPARE ps_r AS SELECT 1")
    b.execute("SET deadlock_policy = no_wait")
    b.execute("CREATE TEMPORARY TABLE ps_temp (x INTEGER)")
    b.execute("LISTEN ps_channel")
    b.execute("BEGIN")
    try:
        b.execute("DISCARD ALL")
        check("ran", "refused", "DISCARD ALL in a block")
    except psycopg.Error as e:
        check(e.sqlstate, "25001", "DISCARD ALL in a block")
    b.execute("ROLLBACK")
    check(b.execute("DISCARD ALL").statusmessage, "DISCARD ALL", "DISCARD ALL's tag")
    check(b.execute("SHOW deadlock_policy").fetchone(), ("detect",), "settings reset")
    check(b.execute("SELECT count(*) FROM pg_prepared_statements").fetchone(), (0,), "statements gone")
    try:
        b.execute("SELECT * FROM ps_temp")
        check("ran", "dropped", "a temporary table after DISCARD ALL")
    except psycopg.Error as e:
        check(e.sqlstate, "42P01", "temporary tables dropped")
    a.execute("NOTIFY ps_channel, 'after'")
    check([n.payload for n in b.notifies(timeout=0.3)], [], "no channel listened to")
    for what in ("PLANS", "SEQUENCES", "TEMP"):
        check(b.execute("DISCARD " + what).statusmessage, "DISCARD " + what, ("DISCARD", what))
    a.execute("DROP FUNCTION ps_add(INTEGER)")
    a.execute("DROP TABLE ps_t")
    a.close()
    b.close()


def types_and_parameters(psycopg, server):
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    cur.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, at DATE, ok BOOLEAN, x DOUBLE PRECISION, "
                "n NUMERIC(12,3), ts TIMESTAMP, tz TIMESTAMP WITH TIME ZONE, tm TIME, big BIGINT, raw BYTEA, "
                "small SMALLINT)")
    check(cur.statusmessage, "CREATE TABLE", "tag")
    row = (1, "one", datetime.date(2024, 1, 2), True, 1.5, decimal.Decimal("-12345.678"),
           datetime.datetime(2024, 1, 2, 3, 4, 5, 250000),
           datetime.datetime(2024, 1, 2, 3, 4, 5, tzinfo=datetime.timezone.utc), datetime.time(13, 14, 15, 500),
           9000000000, b"\x00\x01\xff\\", -7)
    cur.execute("INSERT INTO t VALUES (%s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s)", row)
    check(cur.statusmessage, "INSERT 0 1", "insert tag")
    cur.execute("INSERT INTO t (id) VALUES (2)")
    conn.commit()
    for binary in (False, True):
        c = conn.cursor(binary=binary)
        c.execute("SELECT * FROM t WHERE id = %s", (1,))
        got = c.fetchone()
        check(got[:7] + got[8:], row[:7] + row[8:], ("row", binary))
        check(got[7].astimezone(datetime.timezone.utc), row[7], ("timestamptz", binary))
        c.execute("SELECT * FROM t WHERE id = %s", (2,))
        check(c.fetchone(), (2,) + (None,) * 11, ("nulls", binary))
        c.execute("SELECT %s::integer + %s, %s || 'x', %s::date + 1", (40, 2, "ab", datetime.date(2024, 2, 28)))
        check(c.fetchone(), (42, "abx", datetime.date(2024, 2, 29)), ("expressions", binary))
    # Untyped text parameters read as the column's type.
    cur.execute("SELECT id FROM t WHERE at = %s", ("2024-01-02",))
    check(cur.fetchall(), [(1,)], "untyped date")
    cur.execute("SELECT id FROM t WHERE ok = %s AND x > %s", ("true", "1.25"))
    check(cur.fetchall(), [(1,)], "untyped boolean and double")
    cur.execute("SELECT id FROM t ORDER BY id LIMIT %s OFFSET %s", (1, 1))
    check(cur.fetchall(), [(2,)], "LIMIT parameter")
    cur.execute("SELECT %s, %s, %s", (None, "x", 3))
    check(cur.fetchone(), (None, "x", 3), "NULL parameter")
    cur.executemany("INSERT INTO t (id, name) VALUES (%s, %s)", [(i, "n%d" % i) for i in range(10, 60)])
    cur.execute("UPDATE t SET name = name || '!' WHERE id >= %s", (50,))
    check(cur.statusmessage, "UPDATE 10", "update tag")
    check(cur.rowcount, 10, "rowcount")
    cur.execute("DELETE FROM t WHERE id >= 55")
    check(cur.statusmessage, "DELETE 5", "delete tag")
    cur.execute("SELECT count(*) FROM t")
    check(cur.statusmessage, "SELECT 1", "select tag")
    check(cur.fetchone(), (47,), "count")
    # Prepared statements, used again.
    for i in range(3):
        cur.execute("SELECT name FROM t WHERE id = %s", (10 + i,), prepare=True)
        check(cur.fetchone(), ("n%d" % (10 + i),), "prepared")
    # Arrays and intervals in text.
    cur.execute("SELECT ARRAY[1, 2, NULL], ARRAY['a b', 'c\"d'], INTERVAL '1-2' YEAR TO MONTH, "
                "INTERVAL '3 04:05:06.5' DAY TO SECOND")
    a, b, ym, dt = cur.fetchone()
    check((a, b), ([1, 2, None], ["a b", 'c"d']), "arrays")
    check(dt, datetime.timedelta(days=3, hours=4, minutes=5, seconds=6.5), "interval")
    # JSONB: documents as Python values, by text and binary, either way.
    from psycopg.types.json import Jsonb
    cur.execute("CREATE TABLE docs (id INTEGER PRIMARY KEY, d JSONB)")
    doc = {"b": [1, 2.5, None, True], "a": {"x": "y\u00e9"}, "n": 1e2}
    cur.execute("INSERT INTO docs VALUES (1, %s), (2, %s)", (Jsonb(doc), '[1, "two"]'))
    for binary in (False, True):
        c = conn.cursor(binary=binary)
        c.execute("SELECT d FROM docs ORDER BY id")
        check(c.fetchall(), [(doc,), ([1, "two"],)], ("jsonb", binary))
        same = {"n": 100, "a": {"x": "y\u00e9"}, "b": [1, 2.5, None, True]}
        c.execute("SELECT id FROM docs WHERE d = %s", (Jsonb(same),))
        check(c.fetchall(), [(1,)], ("jsonb parameter", binary))
        c.execute("SELECT d::text FROM docs WHERE id = 1")
        check(c.fetchone(), ('{"a": {"x": "y\u00e9"}, "b": [1, 2.5, null, true], "n": 100.0}',),
              ("jsonb text", binary))
        # PostgreSQL's operators and functions, parameters typed by them.
        c.execute("SELECT d -> 'a', d ->> 'n', d #> '{b,1}', d ? 'b', d @> %s, jsonb_typeof(d) "
                  "FROM docs ORDER BY id", (Jsonb({"a": {"x": "y\u00e9"}}),))
        check(c.fetchall(), [({"x": "y\u00e9"}, "100.0", 2.5, True, True, "object"),
                             (None, None, None, False, False, "array")], ("jsonb operators", binary))
        c.execute("SELECT id FROM docs WHERE d ?| %s ORDER BY id", (["zz", "two"],))
        check(c.fetchall(), [(2,)], ("?| with a list", binary))
        c.execute("SELECT jsonb_set(d, %s, %s) - 'b' FROM docs WHERE id = 1", (["a", "x"], Jsonb([1])))
        check(c.fetchone(), ({"a": {"x": [1]}, "n": 100.0},), ("jsonb_set", binary))
    conn.commit()
    conn.close()


def errors_and_blocks(psycopg, server):
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    try:
        cur.execute("SELECT * FROM missing")
        raise AssertionError("no error")
    except psycopg.errors.UndefinedTable as e:
        check(e.sqlstate, "42P01", "undefined table")
    conn.rollback()
    try:
        cur.execute("SELECT 1/0")
    except psycopg.errors.DivisionByZero as e:
        check(e.sqlstate, "22012", "division by zero")
    conn.rollback()
    # An error in a block fails it until ROLLBACK.
    cur.execute("INSERT INTO t (id) VALUES (500)")
    try:
        cur.execute("INSERT INTO t (id) VALUES (500)")
    except psycopg.errors.UniqueViolation as e:
        check(e.sqlstate, "23505", "duplicate")
    try:
        cur.execute("SELECT 1")
        raise AssertionError("block not failed")
    except psycopg.errors.InFailedSqlTransaction as e:
        check(e.sqlstate, "25P02", "failed block")
    conn.rollback()
    cur.execute("SELECT count(*) FROM t WHERE id = 500")
    check(cur.fetchone(), (0,), "rolled back")
    conn.commit()
    # Savepoints undo the failure.
    conn.autocommit = True
    cur.execute("BEGIN")
    cur.execute("INSERT INTO t (id) VALUES (501)")
    cur.execute("SAVEPOINT s")
    try:
        cur.execute("INSERT INTO t (id) VALUES (501)")
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("ROLLBACK TO SAVEPOINT s")
    cur.execute("INSERT INTO t (id) VALUES (502)")
    cur.execute("COMMIT")
    check(cur.statusmessage, "COMMIT", "commit tag")
    cur.execute("SELECT id FROM t WHERE id > 500 ORDER BY id")
    check(cur.fetchall(), [(501,), (502,)], "savepoint")
    # A plain COMMIT or ROLLBACK outside a block warns and completes, as
    # PostgreSQL's do; with AND CHAIN it is an error.
    notices = []
    conn.add_notice_handler(lambda d: notices.append((d.severity, d.sqlstate, d.message_primary)))
    for sql, tag in (("ROLLBACK", "ROLLBACK"), ("END", "COMMIT"), ("COMMIT WORK AND NO CHAIN", "COMMIT"),
                     ("ABORT", "ROLLBACK")):
        check(conn.execute(sql).statusmessage, tag, sql + " outside a block")
    check(notices, [("WARNING", "25P01", "there is no transaction in progress")] * 4, "each warns")
    try:
        conn.execute("COMMIT AND CHAIN")
        got = None
    except psycopg.Error as e:
        got = (e.sqlstate, e.diag.message_primary)
    check(got, ("25P01", "COMMIT AND CHAIN can only be used in transaction blocks"), "AND CHAIN outside a block")
    # COMMIT of a failed block is a ROLLBACK.
    cur.execute("BEGIN")
    cur.execute("INSERT INTO t (id) VALUES (503)")
    try:
        cur.execute("SELECT * FROM missing")
    except psycopg.errors.UndefinedTable:
        pass
    cur.execute("COMMIT")
    check(cur.statusmessage, "ROLLBACK", "commit of failed block")
    cur.execute("SELECT count(*) FROM t WHERE id = 503")
    check(cur.fetchone(), (0,), "failed block gone")
    # Several statements in one query: one transaction.
    try:
        cur.execute("INSERT INTO t (id) VALUES (600); INSERT INTO t (id) VALUES (600)")
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("SELECT count(*) FROM t WHERE id = 600")
    check(cur.fetchone(), (0,), "multi-statement atomic")
    cur.execute("INSERT INTO t (id) VALUES (601); INSERT INTO t (id) VALUES (602)")
    cur.execute("SELECT count(*) FROM t WHERE id IN (601, 602)")
    check(cur.fetchone(), (2,), "multi-statement committed")
    conn.close()


def copy(psycopg, server):
    conn = psycopg.connect(server.dsn(), autocommit=True)
    cur = conn.cursor()
    cur.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, v TEXT)")
    with cur.copy("COPY c (id, v) FROM STDIN") as cp:
        for i in range(1000):
            cp.write_row((i, "v%d" % i))
    check(cur.statusmessage, "COPY 1000", "copy in")
    cur.execute("SELECT count(*), sum(id) FROM c")
    check(cur.fetchone(), (1000, 499500), "copied rows")
    lines = []
    with cur.copy("COPY (SELECT id, v FROM c WHERE id < 3 ORDER BY id) TO STDOUT") as cp:
        for row in cp.rows():
            lines.append(row)
    check(lines, [("0", "v0"), ("1", "v1"), ("2", "v2")], "copy out")
    try:
        with cur.copy("COPY c (id, v) FROM STDIN") as cp:
            cp.write_row((5, "dup"))
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("SELECT count(*) FROM c")
    check(cur.fetchone(), (1000,), "failed copy left nothing")
    conn.close()


def sessions(psycopg, server):
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("SET synchronous_commit = off")
    check(a.execute("SHOW synchronous_commit").fetchone(), ("off",), "a's setting")
    check(b.execute("SHOW synchronous_commit").fetchone(), ("on",), "b's own")
    a.execute("CREATE SCHEMA sa")
    a.execute("SET SCHEMA 'sa'")
    a.execute("CREATE TABLE only_a (x INTEGER)")
    check(b.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'only_a'").fetchone(), (1,),
          "the table exists")
    try:
        b.execute("SELECT * FROM only_a")
        raise AssertionError("b sees a's schema")
    except psycopg.errors.UndefinedTable:
        pass
    a.execute("INSERT INTO only_a VALUES (1)")
    check(a.execute("SELECT count(*) FROM only_a").fetchone(), (1,), "a's schema")
    a.execute("PREPARE q AS SELECT 7")
    try:
        b.execute("EXECUTE q")
        raise AssertionError("b sees a's PREPARE")
    except psycopg.Error:
        pass
    check(a.execute("EXECUTE q").fetchone(), (7,), "a's PREPARE")
    a.close()
    b.close()


def drivers(psycopg, server):
    """Server-side cursors (DECLARE opens, Describe of a cursor, FETCH,
    pg_cursors at close) and the reports drivers read."""
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    cur.execute("CREATE TABLE nc (id INTEGER PRIMARY KEY, v TEXT)")
    cur.executemany("INSERT INTO nc VALUES (%s, %s)", [(i, "v%d" % i) for i in range(100)])
    conn.commit()
    with conn.cursor(name="big") as sc:
        sc.execute("SELECT id, v FROM nc WHERE id >= %s AND v <> %s ORDER BY id", (10, "it's"))
        check((sc.fetchmany(3), sc.fetchone(), len(sc.fetchall())),
              ([(10, "v10"), (11, "v11"), (12, "v12")], (13, "v13"), 86), "named cursor")
    conn.commit()
    with conn.cursor(name="held", withhold=True) as sc:
        sc.execute("SELECT id FROM nc ORDER BY id DESC")
        check(sc.fetchmany(2), [(99,), (98,)], "WITH HOLD cursor")
    check(conn.execute("SHOW server_version_num").fetchone(), ("160000",), "server_version_num")
    check(conn.info.server_version, 160000, "server version")
    check(conn.execute("SELECT 'abc' ~ %s", ("^a",)).fetchone(), (True,), "regular expression parameter")
    check(conn.execute("SELECT setting FROM pg_catalog.pg_settings WHERE name = %s",
                       ("synchronous_commit",)).fetchone(), ("on",), "pg_settings")
    conn.close()
    # LISTEN and NOTIFY: at once outside a block, at COMMIT inside, never
    # after ROLLBACK.
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("LISTEN jobs")
    a.execute('LISTEN "Mixed"')
    b.execute("NOTIFY jobs, 'one'")
    b.execute("BEGIN")
    b.execute("NOTIFY jobs, 'in a block'")
    b.execute("NOTIFY \"Mixed\", 'it''s'")
    b.execute("COMMIT")
    b.execute("BEGIN")
    b.execute("NOTIFY jobs, 'rolled back'")
    b.execute("ROLLBACK")
    a.execute("SELECT 1")
    got = [(n.channel, n.payload, n.pid == b.info.backend_pid) for n in a.notifies(timeout=1, stop_after=3)]
    check(got, [("jobs", "one", True), ("jobs", "in a block", True), ("Mixed", "it's", True)], "notifications")
    # pg_notify and NOTIFY in functions and triggers ride their statement
    # or transaction: a savepoint rolled back and a failed statement drop
    # theirs, a transaction's repeats come once, a sender hears itself.
    b.execute("CREATE TABLE nt (id INTEGER)")
    b.execute("CREATE FUNCTION nt_tell() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
              "PERFORM pg_notify('jobs', 'row ' || NEW.id); RETURN NEW; END $$")
    b.execute("CREATE TRIGGER nt_tell AFTER INSERT ON nt FOR EACH ROW EXECUTE FUNCTION nt_tell()")
    b.execute("CREATE FUNCTION nt_ping(n INTEGER) RETURNS INTEGER BEGIN NOTIFY jobs, 'ping'; RETURN n; END")
    b.execute("SELECT pg_notify('jobs', 'two')")
    b.execute("INSERT INTO nt VALUES (1), (2), (1)")
    b.execute("SELECT nt_ping(id) FROM nt")
    b.execute("BEGIN")
    b.execute("SELECT pg_notify('jobs', 'once')")
    b.execute("NOTIFY jobs, 'once'")
    b.execute("SAVEPOINT s")
    b.execute("NOTIFY jobs, 'undone'")
    b.execute("ROLLBACK TO SAVEPOINT s")
    b.execute("COMMIT")
    try:
        b.execute("SELECT pg_notify('jobs', 'failed'), 1 / 0")
        check("ran", "failed", "a failed statement's notification")
    except psycopg.Error as e:
        check(e.sqlstate, "22012", "a failed statement's notification")
    try:
        b.execute("SELECT pg_notify('', 'x')")
        check("ran", "refused", "an empty channel")
    except psycopg.Error as e:
        check(e.sqlstate, "22023", "an empty channel")
    a.execute("SELECT pg_notify('jobs', 'mine')")
    got = [(n.payload, n.pid == b.info.backend_pid) for n in a.notifies(timeout=1, stop_after=6)]
    check(got, [("two", True), ("row 1", True), ("row 2", True), ("ping", True), ("once", True),
                ("mine", False)], "pg_notify, functions and triggers")
    a.execute("UNLISTEN *")
    b.execute("NOTIFY jobs, 'after'")
    check([n.payload for n in a.notifies(timeout=0.3)], [], "UNLISTEN *")
    a.close()
    b.close()


def idle_connections(psycopg, server):
    """With many idle connections, what another's statement gives an idle
    one goes out at once: NOTIFY reaches a listener that sends nothing,
    and pg_terminate_backend ends an idle connection in the same round
    (pg_stat_activity no longer shows it, and it hears why)."""
    import select
    idle = [psycopg.connect(server.dsn(), autocommit=True) for _ in range(40)]
    listener = psycopg.connect(server.dsn(), autocommit=True)
    sender = psycopg.connect(server.dsn(), autocommit=True)
    listener.execute("LISTEN idle_jobs")
    took = []
    for i in range(20):
        start = time.monotonic()
        if i % 4 == 3:
            sender.execute("BEGIN")
            sender.execute("NOTIFY idle_jobs, 'n%d'" % i)
            sender.execute("COMMIT")
        else:
            sender.execute("NOTIFY idle_jobs, 'n%d'" % i)
        got = [n.payload for n in listener.notifies(timeout=2, stop_after=1)]
        took.append(time.monotonic() - start)
        check(got, ["n%d" % i], "a notification to an idle listener")
    took.sort()
    check(took[len(took) // 2] < 0.05, True, "notifications reach an idle listener at once")
    count = sender.execute("SELECT count(*) FROM pg_stat_activity").fetchone()[0]
    for k in range(5):
        victim = idle.pop()
        check(sender.execute("SELECT pg_terminate_backend(%s)", (victim.info.backend_pid,)).fetchone(), (True,),
              "an idle connection terminated")
        check(sender.execute("SELECT count(*) FROM pg_stat_activity").fetchone(), (count - k - 1,),
              "the terminated idle connection is gone")
        check(bool(select.select([victim.fileno()], [], [], 2.0)[0]), True, "the terminated connection hears it")
        victim.close()
    check(sender.execute("SELECT count(*) FROM pg_stat_activity").fetchone(), (count - 5,), "the others stay")
    for c in idle + [listener, sender]:
        c.close()


def holding(psycopg, server):
    """Transaction blocks run side by side (READ COMMITTED): a reader sees
    the committed row at once; a writer of a row another open block wrote
    waits for its end, then works on the committed row; a deadlock fails
    one of the two (40P01); a schema change waits for the open blocks; a
    SERIALIZABLE block under serializable_isolation = exclusive holds the
    database; a dropped connection rolls back."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO h VALUES (1, 0), (2, 0)")
    a.execute("BEGIN")
    a.execute("UPDATE h SET v = 1 WHERE id = 1")
    check(b.execute("SELECT v FROM h WHERE id = 1").fetchone(), (0,), "a reader sees the committed row")
    b.execute("UPDATE h SET v = 5 WHERE id = 2")
    check(a.execute("SELECT v FROM h ORDER BY id").fetchall(), [(1,), (5,)], "the block sees its row and the commit")
    done = []

    def writer():
        b.execute("UPDATE h SET v = v + 10 WHERE id = 1")
        done.append(b.execute("SELECT v FROM h WHERE id = 1").fetchone()[0])

    t = threading.Thread(target=writer)
    t.start()
    time.sleep(0.3)
    check(done, [], "a writer of the same row waits")
    a.execute("UPDATE h SET v = 2 WHERE id = 1")
    a.execute("COMMIT")
    t.join(10)
    check(done, [12], "it ran after the commit, on the committed row")
    # Each waits for the other's row: one of them fails (whichever asks
    # second), rolls back, and the other goes on and commits.
    a.execute("BEGIN")
    b.execute("BEGIN")
    a.execute("UPDATE h SET v = v + 1 WHERE id = 1")
    b.execute("UPDATE h SET v = v + 1 WHERE id = 2")
    errors = []

    def crosses(conn, name, row):
        try:
            conn.execute("UPDATE h SET v = v + 1 WHERE id = %d" % row)
            conn.execute("COMMIT")
        except psycopg.Error as e:
            errors.append(e.sqlstate)
            conn.execute("ROLLBACK")

    threads = [threading.Thread(target=crosses, args=(a, "a", 2)), threading.Thread(target=crosses, args=(b, "b", 1))]
    for t in threads:
        t.start()
    for t in threads:
        t.join(10)
    check(errors, ["40P01"], "deadlock detected, one victim")
    check(b.execute("SELECT v FROM h ORDER BY id").fetchall(), [(13,), (6,)], "the survivor committed")
    # A schema change waits for the open block.
    a.execute("BEGIN")
    a.execute("UPDATE h SET v = 0 WHERE id = 1")
    created = []

    def ddl():
        b.execute("CREATE TABLE h2 (x INTEGER)")
        created.append(1)

    t = threading.Thread(target=ddl)
    t.start()
    time.sleep(0.3)
    check(created, [], "a schema change waits for open blocks")
    a.execute("COMMIT")
    t.join(10)
    check(created, [1], "and runs after them")
    # SERIALIZABLE, exclusive: it holds the database.
    a.execute("SET serializable_isolation = exclusive")
    a.execute("BEGIN ISOLATION LEVEL SERIALIZABLE")
    a.execute("UPDATE h SET v = 7 WHERE id = 2")
    seen = []

    def reader():
        seen.append(b.execute("SELECT v FROM h WHERE id = 2").fetchone()[0])

    t = threading.Thread(target=reader)
    t.start()
    time.sleep(0.3)
    check(seen, [], "a SERIALIZABLE block holds the database")
    a.execute("COMMIT")
    t.join(10)
    check(seen, [7], "the reader ran after it")
    a.execute("RESET serializable_isolation")
    # A connection that goes away in a block: rolled back, the others go on.
    c = psycopg.connect(server.dsn(), autocommit=True)
    c.execute("BEGIN")
    c.execute("UPDATE h SET v = 99 WHERE id = 1")
    c.close()
    check(b.execute("SELECT v FROM h WHERE id = 1").fetchone(), (0,), "dropped connection rolled back")
    b.execute("UPDATE h SET v = 3 WHERE id = 1")
    check(a.execute("SELECT v FROM h WHERE id = 1").fetchone(), (3,), "its lock went with it")
    a.close()
    b.close()


def deadlock_policies(psycopg, server):
    """deadlock_policy: no_wait fails a conflict at once (55P03);
    wait_die lets an older block wait and fails a younger (40P01);
    wound_wait lets an older block doom the younger holder (40001) and go
    on, and a younger wait. concurrency_control optimistic: the first
    block to commit a row wins."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE dp (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO dp VALUES (1, 0), (2, 0)")

    def fails(conn, sql):
        try:
            conn.execute(sql)
        except psycopg.Error as e:
            return e.sqlstate
        return None

    b.execute("SET deadlock_policy = no_wait")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 1"), "55P03", "no_wait fails at once")
    b.execute("ROLLBACK")
    a.execute("COMMIT")
    for conn in (a, b):
        conn.execute("SET deadlock_policy = wait_die")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 1"), "40P01", "a younger dies")
    b.execute("ROLLBACK")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
    done = []

    def older():
        a.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
        done.append(1)

    t = threading.Thread(target=older)
    t.start()
    time.sleep(0.3)
    check(done, [], "an older waits")
    b.execute("COMMIT")
    t.join(10)
    check(done, [1], "and goes on")
    a.execute("COMMIT")
    check(a.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(2,), (2,)], "wait_die's commits")
    for conn in (a, b):
        conn.execute("SET deadlock_policy = wound_wait")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 10 WHERE id = 2")
    check(fails(a, "UPDATE dp SET v = v + 1 WHERE id = 2"), None, "an older wounds the younger and goes on")
    a.execute("COMMIT")
    check(fails(b, "SELECT 1"), "40001", "the wounded block can only roll back")
    b.execute("ROLLBACK")
    check(b.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(3,), (3,)], "the wounded block's change is gone")
    # concurrency_control optimistic: the first to commit wins.
    for conn in (a, b):
        conn.execute("SET concurrency_control = optimistic")
        conn.execute("SET deadlock_policy = detect")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = 100 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = 200 WHERE id = 1")
    b.execute("COMMIT")
    check(fails(a, "COMMIT"), "40001", "the later committer fails")
    check(a.execute("SELECT v FROM dp WHERE id = 1").fetchone(), (200,), "the first committer's row")
    # lock_timeout: a wait longer than it fails the statement (55P03), its
    # block goes on (a savepoint keeps it usable); a shorter wait does not.
    for conn in (a, b):
        conn.execute("SET concurrency_control = pessimistic")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = 300 WHERE id = 1")
    b.execute("SET lock_timeout = 200")
    check(b.execute("SHOW lock_timeout").fetchone(), ("200ms",), "lock_timeout is a setting, shown with its unit")
    b.execute("SET lock_timeout = '0.2s'")
    check(b.execute("SELECT setting, unit FROM pg_settings WHERE name = 'lock_timeout'").fetchone(), ("200", "ms"),
          "a time takes PostgreSQL's units")
    b.execute("BEGIN")
    b.execute("SAVEPOINT s")
    started = time.monotonic()
    check(fails(b, "UPDATE dp SET v = 400 WHERE id = 1"), "55P03", "a wait past lock_timeout fails")
    waited = time.monotonic() - started
    check(0.15 <= waited < 3, True, "after about lock_timeout (%.3f s)" % waited)
    b.execute("ROLLBACK TO SAVEPOINT s")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 2"), None, "its block goes on")
    b.execute("COMMIT")
    b.execute("SET lock_timeout = 5000")
    done = []

    def shorter():
        b.execute("UPDATE dp SET v = 500 WHERE id = 1")
        done.append(1)

    t = threading.Thread(target=shorter)
    t.start()
    time.sleep(0.3)
    check(done, [], "a statement waits within lock_timeout")
    a.execute("COMMIT")
    t.join(10)
    check(done, [1], "and runs when the holder ends")
    check(a.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(500,), (4,)], "lock_timeout's commits")
    b.execute("RESET lock_timeout")
    a.close()
    b.close()


def resumed_query(psycopg, server):
    """A simple query of two statements whose second waits for another
    block: it resumes there once that block ends, the first not run
    twice, and the two commit together (an implicit transaction)."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE rq (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO rq VALUES (1, 0), (2, 0)")
    a.execute("BEGIN")
    a.execute("UPDATE rq SET v = 100 WHERE id = 1")
    done = []

    def both():
        b.execute("UPDATE rq SET v = v + 1 WHERE id = 2; UPDATE rq SET v = v + 1 WHERE id = 1")
        done.append(1)

    t = threading.Thread(target=both)
    t.start()
    time.sleep(0.3)
    check(done, [], "the query waits at its second statement")
    check(a.execute("SELECT v FROM rq WHERE id = 2").fetchone(), (0,), "its first is not committed yet")
    a.execute("COMMIT")
    t.join(10)
    check(done, [1], "it resumed")
    check(a.execute("SELECT id, v FROM rq ORDER BY id").fetchall(), [(1, 101), (2, 1)], "each statement ran once")
    a.close()
    b.close()


def transfers(psycopg, program, root, scheduler="pessimistic", policy="detect"):
    """Connections move money between accounts in blocks, side by side:
    deadlocks and serialization failures retry; the total holds, every
    committed transfer is logged once, and a restart replays the same;
    under each scheduler and deadlock policy."""
    directory = os.path.join(root, "transfers-%s-%s" % (scheduler, policy))
    server = Server(program, directory)
    try:
        setup = psycopg.connect(server.dsn(), autocommit=True)
        setup.execute("CREATE TABLE acct (id INTEGER PRIMARY KEY, bal INTEGER)")
        setup.execute("CREATE TABLE xlog (n INTEGER PRIMARY KEY, src INTEGER, dst INTEGER, amount INTEGER)")
        setup.execute("INSERT INTO acct SELECT g, 1000 FROM generate_series(1, 12) AS t(g)")
        counter = [0]
        lock = threading.Lock()
        committed = []
        retried = [0]
        failures = []

        def worker(seed):
            rng = random.Random(seed)
            conn = psycopg.connect(server.dsn(), autocommit=True)
            conn.execute("SET concurrency_control = '%s'" % scheduler)
            conn.execute("SET deadlock_policy = '%s'" % policy)
            try:
                for _ in range(60):
                    src, dst = rng.sample(range(1, 13), 2)
                    amount = rng.randint(1, 50)
                    with lock:
                        counter[0] += 1
                        n = counter[0]
                    while True:
                        try:
                            conn.execute("BEGIN")
                            conn.execute("UPDATE acct SET bal = bal - %d WHERE id = %d" % (amount, src))
                            conn.execute("UPDATE acct SET bal = bal + %d WHERE id = %d" % (amount, dst))
                            conn.execute("INSERT INTO xlog VALUES (%d, %d, %d, %d)" % (n, src, dst, amount))
                            conn.execute("COMMIT")
                            with lock:
                                committed.append(n)
                            break
                        except psycopg.Error as e:
                            if e.sqlstate not in ("40P01", "40001", "55P03"):
                                failures.append((e.sqlstate, str(e)))
                                return
                            if conn.info.transaction_status != psycopg.pq.TransactionStatus.IDLE:
                                conn.execute("ROLLBACK")
                            with lock:
                                retried[0] += 1
            finally:
                conn.close()

        threads = [threading.Thread(target=worker, args=(k,)) for k in range(5)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(120)
        check(failures, [], "no other errors")
        check(len(committed), 300, "every transfer committed")
        check(setup.execute("SELECT SUM(bal), COUNT(*) FROM acct").fetchone(), (12000, 12), "the total holds")
        check(setup.execute("SELECT COUNT(*) FROM xlog").fetchone(), (300,), "logged once each")
        expected = setup.execute("SELECT id, bal FROM acct ORDER BY id").fetchall()
        rows = setup.execute("SELECT n, src, dst, amount FROM xlog").fetchall()
        setup.close()
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        check(conn.execute("SELECT id, bal FROM acct ORDER BY id").fetchall(), expected, "the balances after a restart")
        check(conn.execute("SELECT n, src, dst, amount FROM xlog").fetchall(), rows, "the log in slot order after a restart")
        conn.close()
    finally:
        server.stop()


def authentication(psycopg, program, root):
    """--auth scram-sha-256 over TCP and trust over the socket: passwords
    checked with SCRAM (libpq's own client), roles' privileges applied to
    the sessions that log in, SET SESSION AUTHORIZATION refused to them;
    then --auth password."""
    directory = os.path.join(root, "auth")
    if TCP:
        subprocess.run([program, "--database", directory, "-e", "ALTER ROLE dsadb PASSWORD 'setup'"],
                       check=True, capture_output=True)
    server = Server(program, directory, extra=["--auth", "scram-sha-256", "--auth-local", "trust"])

    def tcp(user, password, **extra):
        return psycopg.connect(host="127.0.0.1", port=server.port, user=user, password=password, dbname="db",
                               autocommit=True, **extra)

    def refused(user, password, text):
        try:
            tcp(user, password).close()
        except psycopg.OperationalError as e:
            check(text in str(e), True, ("refused", user, str(e)))
            return
        raise AssertionError(("logged in", user, password))

    try:
        owner = psycopg.connect(host="127.0.0.1" if TCP else server.socket_dir, port=server.port,
                                password="setup" if TCP else None, user="dsadb", dbname="db", autocommit=True)
        owner.execute("CREATE TABLE ledger (id INTEGER PRIMARY KEY, amount INTEGER)")
        owner.execute("INSERT INTO ledger VALUES (1, 10), (2, 20)")
        owner.execute("CREATE USER alice PASSWORD 'wonder land'")
        owner.execute("CREATE ROLE bob LOGIN PASSWORD 'bu\u00efld'")
        owner.execute("CREATE ROLE carol PASSWORD 'c'")
        owner.execute("CREATE USER old PASSWORD 'o' VALID UNTIL '2001-01-01'")
        owner.execute("GRANT SELECT ON ledger TO alice")
        refused("dsadb", "anything", "password authentication failed")
        owner.execute("ALTER ROLE dsadb PASSWORD 'own'")
        conn = tcp("alice", "wonder land")
        check(conn.execute("SELECT current_user, sum(amount) FROM ledger").fetchone(), ("alice", 30), "alice reads")
        check(conn.info.parameter_status("is_superuser"), "off", "alice is no superuser")
        try:
            conn.execute("INSERT INTO ledger VALUES (3, 30)")
            raise AssertionError("alice wrote")
        except psycopg.errors.InsufficientPrivilege:
            pass
        try:
            conn.execute("SET SESSION AUTHORIZATION dsadb")
            raise AssertionError("alice became the owner")
        except psycopg.errors.InsufficientPrivilege:
            pass
        conn.execute("ALTER USER CURRENT_USER PASSWORD 'new one'")
        conn.close()
        refused("alice", "wonder land", "password authentication failed")
        tcp("alice", "new one").close()
        check(tcp("bob", "bu\u00efld").execute("SELECT session_user").fetchone(), ("bob",), "bob (SASLprep)")
        refused("bob", "build", "password authentication failed")
        refused("carol", "c", "not permitted to log in")
        refused("old", "o", "password authentication failed")
        refused("nobody", "x", "password authentication failed")
        check(tcp("dsadb", "own").execute("SELECT count(*) FROM ledger").fetchone(), (2,), "the owner")
        if not TCP:
            # Trust over the socket: a role's privileges; a name that is no role runs as the owner.
            sock = psycopg.connect(host=server.socket_dir, port=server.port, user="alice", dbname="db", autocommit=True)
            try:
                sock.execute("DELETE FROM ledger")
                raise AssertionError("alice deleted over the socket")
            except psycopg.errors.InsufficientPrivilege:
                pass
            sock.close()
            refused_sock = None
            try:
                psycopg.connect(host=server.socket_dir, port=server.port, user="carol", dbname="db").close()
            except psycopg.OperationalError as e:
                refused_sock = str(e)
            check(refused_sock is not None and "not permitted to log in" in refused_sock, True, "NOLOGIN over trust")
        owner.execute("ALTER ROLE alice NOLOGIN")
        refused("alice", "new one", "not permitted to log in")
        owner.execute("DROP ROLE old")
        owner.close()
    finally:
        server.stop()
    server = Server(program, directory, extra=["--auth", "password"])
    try:
        check(tcp("bob", "bu\u00efld").execute("SELECT current_user").fetchone(), ("bob",), "the password method")
        refused("bob", "wrong", "password authentication failed")
        check(tcp("dsadb", "own").execute("SELECT count(*) FROM ledger").fetchone(), (2,), "the owner again")
    finally:
        server.stop()


def rewrites(psycopg, program, root):
    """--set values are every connection's; a store due for a rewrite is
    rewritten while connections keep transactions open (the server waits
    for a moment with none, then compacts in the background), and its rows
    survive a restart."""
    directory = os.path.join(root, "rewrites")
    server = Server(program, directory, extra=["--set", "compact_ratio=1", "--set", "synchronous_commit=off"])
    try:
        setup = psycopg.connect(server.dsn(), autocommit=True)
        check(setup.execute("SHOW compact_ratio").fetchone(), ("1",), "--set reaches connections")
        check(setup.execute("SHOW synchronous_commit").fetchone(), ("off",), "--set reaches connections, too")
        setup.execute("CREATE TABLE rw (id INTEGER PRIMARY KEY, v INTEGER)")
        setup.execute("INSERT INTO rw SELECT g, 0 FROM generate_series(0, 999) AS t(g)")
        # The store's own counters say whether it was rewritten: each
        # rewrite starts a generation, each background one is counted.
        counters = "SELECT generation, background_finished FROM dsadb_store"
        before = setup.execute(counters).fetchone()
        failures = []

        def writer(seed):
            rng = random.Random(seed)
            conn = psycopg.connect(server.dsn(), autocommit=True)
            try:
                for _ in range(450):
                    k = rng.randrange(0, 900)
                    conn.execute("BEGIN")
                    conn.execute("UPDATE rw SET v = v + 1 WHERE id BETWEEN %d AND %d" % (k, k + 99))
                    conn.execute("COMMIT")
            except psycopg.Error as e:
                failures.append(str(e))
            finally:
                conn.close()

        threads = [threading.Thread(target=writer, args=(k,)) for k in range(2)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check(failures, [], "the writers")
        deadline = time.monotonic() + 30
        after = setup.execute(counters).fetchone()
        while after[0] == before[0] and time.monotonic() < deadline:
            time.sleep(0.05)
            after = setup.execute(counters).fetchone()
        check(after[0] > before[0], True, ("rewritten under load", before, after))
        total = setup.execute("SELECT sum(v) FROM rw").fetchone()
        check(total, (90000,), "every update")
        setup.close()
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        check(conn.execute("SELECT count(*), sum(v) FROM rw").fetchone(), (1000, 90000), "after a restart")
        conn.close()
    finally:
        server.stop()


def idle_timeout(psycopg, program):
    server = Server(program, extra=["--idle-transaction-timeout", "500"])
    try:
        a = psycopg.connect(server.dsn(), autocommit=True)
        b = psycopg.connect(server.dsn(), autocommit=True)
        a.execute("CREATE TABLE i (x INTEGER PRIMARY KEY)")
        a.execute("BEGIN")
        a.execute("INSERT INTO i VALUES (1)")
        start = time.time()
        check(b.execute("SELECT count(*) FROM i").fetchone(), (0,), "a reader does not wait")
        # A writer of the same key waits until the timeout ends the block.
        b.execute("INSERT INTO i VALUES (1)")
        check(time.time() - start < 5, True, "the timeout freed the key")
        check(b.execute("SELECT count(*) FROM i").fetchone(), (1,), "the idle block rolled back")
        try:
            a.execute("SELECT 1")
            raise AssertionError("the idle connection survived")
        except psycopg.Error:
            pass
        b.close()
    finally:
        server.stop()


def group_commit(psycopg, program, root):
    """Concurrent commits share syncs, and every acknowledged one survives."""
    directory = os.path.join(root, "group")
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        conn.execute("CREATE TABLE g (id INTEGER PRIMARY KEY, worker INTEGER)")
        conn.close()
        done = []

        def worker(w):
            c = psycopg.connect(server.dsn(), autocommit=True)
            for i in range(200):
                c.execute("INSERT INTO g VALUES (%s, %s)", (w * 1000 + i, w))
            c.close()
            done.append(w)

        threads = [threading.Thread(target=worker, args=(w,)) for w in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        check(len(done), 8, "workers finished")
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn())
        check(conn.execute("SELECT count(*), count(DISTINCT worker) FROM g").fetchone(), (1600, 8), "durable")
        conn.close()
    finally:
        server.stop()


def catalog(psycopg, program, root):
    """pg_catalog as psql's \\d commands and drivers' introspection read it."""
    server = Server(program, os.path.join(root, "catalog"))
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        for sql in ("CREATE TABLE customers (id INTEGER PRIMARY KEY, name TEXT NOT NULL, "
                    "email VARCHAR(100) UNIQUE, created DATE DEFAULT CURRENT_DATE)",
                    "CREATE TABLE orders (id BIGINT PRIMARY KEY, customer INTEGER REFERENCES customers(id) "
                    "ON DELETE CASCADE, total NUMERIC(10,2) CHECK (total >= 0), note TEXT)",
                    "CREATE INDEX orders_customer ON orders (customer)",
                    "CREATE VIEW big_orders AS SELECT * FROM orders WHERE total > 100",
                    "CREATE SCHEMA app", "CREATE TABLE app.settings (k TEXT PRIMARY KEY, v TEXT)",
                    "CREATE SEQUENCE tickets", "CREATE USER alice",
                    "CREATE FUNCTION add_tax(amount NUMERIC(10,2), rate DOUBLE PRECISION) RETURNS NUMERIC(10,2) "
                    "RETURN amount * (1 + rate)",
                    "COMMENT ON TABLE customers IS 'people who buy'",
                    "COMMENT ON COLUMN customers.email IS 'where receipts go'"):
            conn.execute(sql)
        q = lambda sql, *a: conn.execute(sql, a or None).fetchall()
        check(q("SELECT c.relname, c.relkind FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
                "WHERE n.nspname = 'public' AND c.relkind IN ('r', 'v', 'S') ORDER BY 1"),
              [("big_orders", "v"), ("customers", "r"), ("orders", "r"), ("tickets", "S")], "pg_class")
        check(q("SELECT a.attname, pg_catalog.format_type(a.atttypid, a.atttypmod), a.attnotnull, a.atthasdef "
                "FROM pg_catalog.pg_attribute a WHERE a.attrelid = 'orders'::regclass AND a.attnum > 0 "
                "AND NOT a.attisdropped ORDER BY a.attnum"),
              [("id", "bigint", True, False), ("customer", "integer", False, False),
               ("total", "numeric(10,2)", False, False), ("note", "text", False, False)], "pg_attribute")
        check(q("SELECT conname, contype, pg_get_constraintdef(oid) FROM pg_constraint "
                "WHERE conrelid = 'orders'::regclass ORDER BY contype, conname"),
              [("orders_total_check", "c", "CHECK (total >= 0)"),
               ("orders_customer_fkey", "f", "FOREIGN KEY (customer) REFERENCES customers(id) ON DELETE CASCADE"),
               ("orders_pkey", "p", "PRIMARY KEY (id)")], "pg_constraint")
        check(q("SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'customers' ORDER BY 1"),
              [("customers_email_key", "CREATE UNIQUE INDEX customers_email_key ON customers USING btree (email)"),
               ("customers_pkey", "CREATE UNIQUE INDEX customers_pkey ON customers USING btree (id)")], "pg_indexes")
        check(q("SELECT pg_get_expr(d.adbin, d.adrelid) FROM pg_attrdef d WHERE d.adrelid = 'customers'::regclass"),
              [("CURRENT_DATE",)], "pg_attrdef")
        check(q("SELECT obj_description('customers'::regclass, 'pg_class'), "
                "col_description('customers'::regclass, 3)"), [("people who buy", "where receipts go")],
              "descriptions")
        check(q("SELECT rolname, rolcanlogin, rolsuper FROM pg_roles WHERE rolname NOT LIKE 'pg\\_%' ORDER BY 1"),
              [("alice", True, False), ("dsadb", True, True)], "pg_roles")
        check(q("SELECT rolname, rolcanlogin, rolsuper FROM pg_roles WHERE rolname IN ('pg_monitor', "
                "'pg_read_all_data') ORDER BY 1"), [("pg_monitor", False, False), ("pg_read_all_data", False, False)],
              "pg_roles lists the predefined roles")
        check(q("SELECT 'app.settings'::regclass::text, 'orders'::regclass = (SELECT oid FROM pg_class "
                "WHERE relname = 'orders')"), [("app.settings", True)], "regclass")
        check(q("SELECT proname, pg_get_function_arguments(oid), pg_get_function_result(oid) FROM pg_proc"),
              [("add_tax", "amount numeric, rate double precision", "numeric")], "pg_proc")
        check(q("SELECT n.nspname FROM pg_namespace n WHERE n.nspname OPERATOR(pg_catalog.~) '^(app)$' "
                "COLLATE pg_catalog.default"), [("app",)], "OPERATOR() and COLLATE")
        # pg_stat_statements: simple queries by shape, prepared ones by text.
        conn.execute("SELECT pg_stat_statements_reset()")
        for k in range(5):
            conn.execute("SELECT name FROM customers WHERE id = %d" % k)
        for k in range(3):
            conn.execute("SELECT name FROM customers WHERE id = %s", (k,), prepare=True)
        try:
            conn.execute("SELECT nothing FROM customers")
        except psycopg.Error:
            pass
        stats = dict((query, (calls, rows)) for query, calls, rows in
                     q("SELECT query, calls, rows FROM pg_stat_statements WHERE query LIKE '%customers%'"))
        # One shape: the literals' and the parameters' (as PostgreSQL normalizes both).
        check([v for k, v in stats.items() if "WHERE id = ?" in k], [(8, 0)], ("shaped", stats))
        check([k for k in stats if "nothing" in k], [], "failures are not counted")
        check(q("SELECT count(*) > 0, min(min_exec_time) >= 0, sum(total_exec_time) >= max(max_exec_time) "
                "FROM pg_stat_statements"), [(True, True, True)], "times")
        conn.execute("SET track_statements = off")
        conn.execute("SELECT pg_stat_statements_reset()")
        conn.execute("SELECT 1 FROM customers")
        check(q("SELECT count(*) FROM pg_stat_statements WHERE query LIKE '%customers%'"), [(0,)], "off")
        conn.close()
        psql = shutil.which("psql") or "/usr/lib/postgresql/16/bin/psql"
        if not os.path.exists(psql):
            return
        expected = {
            "\\dt": ["customers | table", "orders    | table"],
            "\\d": ["big_orders | view", "tickets    | sequence"],
            "\\d customers": ['Table "public.customers"', "email   | character varying(100)",
                               '"customers_pkey" PRIMARY KEY, btree (id)', "Referenced by:",
                               'TABLE "orders" CONSTRAINT "orders_customer_fkey"'],
            "\\d orders": ["Check constraints:", '"orders_total_check" CHECK (total >= 0)',
                            "Foreign-key constraints:", '"orders_customer" btree (customer)'],
            "\\d+ customers": ["where receipts go", "Access method: heap"],
            "\\dt+ customers": ["people who buy"],
            "\\d big_orders": ['View "public.big_orders"'],
            "\\d tickets": ['Sequence "public.tickets"', "bigint"],
            "\\d app.settings": ['Table "app.settings"'],
            "\\di": ["customers_email_key | index"],
            "\\du": ["alice", "Superuser"],
            "\\l": ["dsadb", "UTF8"],
            "\\df": ["add_tax | numeric", "amount numeric, rate double precision"],
            "\\dn+": ["app", "public"],
        }
        for command, parts in expected.items():
            run = subprocess.run([psql, "-h", "127.0.0.1" if TCP else server.socket_dir, "-p", str(server.port), "-U", "dsadb", "-X",
                                  "-c", command], capture_output=True, text=True, timeout=30)
            check((run.returncode, run.stderr), (0, ""), command)
            for part in parts:
                check(part in run.stdout, True, (command, part, run.stdout))
    finally:
        server.stop()


def repeatable_read(psycopg, server):
    """REPEATABLE READ beside other connections: the same rows while they
    commit, and the first updater wins (40001)."""
    a = psycopg.connect(server.dsn())
    a.isolation_level = psycopg.IsolationLevel.REPEATABLE_READ
    b = psycopg.connect(server.dsn(), autocommit=True)
    b.execute("CREATE TABLE rr (id INTEGER PRIMARY KEY, v INTEGER)")
    b.execute("INSERT INTO rr SELECT x, 0 FROM generate_series(1, 100) AS g(x)")
    first = a.execute("SELECT count(*), sum(v) FROM rr").fetchone()
    b.execute("UPDATE rr SET v = v + 1")
    b.execute("INSERT INTO rr VALUES (101, 5)")
    check(a.execute("SELECT count(*), sum(v) FROM rr").fetchone(), first, "the snapshot's rows")
    try:
        a.execute("UPDATE rr SET v = 7 WHERE id = 1")
        got = None
    except psycopg.Error as e:
        got = e.sqlstate
    check(got, "40001", "first updater wins")
    a.rollback()
    check(a.execute("SELECT count(*), sum(v) FROM rr").fetchone(), (101, 105), "a new snapshot")
    a.rollback()
    a.close()
    b.close()


def serializable(psycopg, server):
    """SERIALIZABLE beside other connections (ssi.c): write skew fails one
    of its two transactions with 40001 and the retry sees the other's
    commit; threads that take a doctor off call while another is on call,
    and put one on when none is, retrying on 40001, never leave nobody on
    call."""
    import threading
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE oncall (id INTEGER PRIMARY KEY, on_call BOOLEAN NOT NULL)")
    setup.execute("INSERT INTO oncall SELECT x, x <= 2 FROM generate_series(1, 6) AS g(x)")
    a = psycopg.connect(server.dsn())
    a.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
    b = psycopg.connect(server.dsn())
    b.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
    check(a.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (2,), "a: two on call")
    check(b.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (2,), "b: two on call")
    check(a.execute("SHOW transaction_isolation").fetchone(), ("serializable",), "the block's level")
    a.execute("UPDATE oncall SET on_call = FALSE WHERE id = 1")
    b.execute("UPDATE oncall SET on_call = FALSE WHERE id = 2")
    a.commit()
    try:
        b.commit()
        got = None
    except psycopg.Error as e:
        got = e.sqlstate
    check(got, "40001", "write skew fails the second")
    b.rollback()
    check(b.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (1,), "the retry sees the first")
    b.rollback()
    a.close()
    b.close()
    failures = []
    errors = []

    def doctor(seed):
        import random
        rng = random.Random(seed)
        c = psycopg.connect(server.dsn())
        c.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
        try:
            for _ in range(40):
                while True:
                    try:
                        on = [r[0] for r in c.execute("SELECT id FROM oncall WHERE on_call ORDER BY id")]
                        if len(on) >= 2:
                            c.execute("UPDATE oncall SET on_call = FALSE WHERE id = %s", (rng.choice(on),))
                        else:
                            off = [r[0] for r in c.execute("SELECT id FROM oncall WHERE NOT on_call")]
                            c.execute("UPDATE oncall SET on_call = TRUE WHERE id = %s", (rng.choice(off),))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
                        failures.append(e.sqlstate)
                left = setup.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone()[0]
                if left < 1:
                    errors.append(left)
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=doctor, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "always someone on call")
    check(setup.execute("SELECT count(*) >= 1 FROM oncall WHERE on_call").fetchone(), (True,), "at the end too")
    setup.close()
    # libpq's options at startup: -c name=value, each SET in the new session.
    c = psycopg.connect(server.dsn(), autocommit=True,
                        options="-c default_transaction_isolation=serializable --statement-timeout=5000")
    check(c.execute("SHOW default_transaction_isolation").fetchone(), ("serializable",), "options -c")
    check(c.execute("SHOW statement_timeout").fetchone(), ("5s",), "options --name=value")
    c.close()
    try:
        psycopg.connect(server.dsn(), options="-c serializable_isolation=sometimes").close()
        got = "connected"
    except psycopg.OperationalError as e:
        got = "invalid value" in str(e)
    check(got, True, "an option's bad value ends the startup")


def row_locks(psycopg, server):
    """SELECT ... FOR UPDATE through the server: four threads add to a
    counter by reading it FOR UPDATE and writing back the sum they computed
    (no increment lost: each waits for the other's lock); four workers
    take jobs with FOR UPDATE SKIP LOCKED and each job is done once."""
    import threading
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE counter (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    setup.execute("INSERT INTO counter VALUES (1, 0)")
    setup.execute("CREATE TABLE queue (id INTEGER PRIMARY KEY, state TEXT NOT NULL, worker INTEGER)")
    setup.execute("INSERT INTO queue SELECT x, 'q', NULL FROM generate_series(1, 60) AS g(x)")
    errors = []

    def adder(k):
        c = psycopg.connect(server.dsn())
        try:
            for _ in range(40):
                while True:
                    try:
                        v = c.execute("SELECT v FROM counter WHERE id = 1 FOR UPDATE").fetchone()[0]
                        c.execute("UPDATE counter SET v = %s WHERE id = 1", (v + 1,))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    done = []

    def worker(k):
        c = psycopg.connect(server.dsn())
        try:
            while True:
                row = c.execute("SELECT id FROM queue WHERE state = 'q' ORDER BY id LIMIT 1 "
                                "FOR UPDATE SKIP LOCKED").fetchone()
                if row is None:
                    c.commit()
                    break
                time.sleep(0.002)
                c.execute("UPDATE queue SET state = 'done', worker = %s WHERE id = %s", (k, row[0]))
                c.commit()
                done.append(row[0])
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=adder, args=(k,)) for k in range(4)]
    threads += [threading.Thread(target=worker, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "no errors")
    check(setup.execute("SELECT v FROM counter").fetchone(), (160,), "no increment lost")
    check(sorted(done), list(range(1, 61)), "each job once")
    check(setup.execute("SELECT count(*), count(DISTINCT worker) > 1 FROM queue WHERE state = 'done'").fetchone(),
          (60, True), "done by several workers")
    setup.close()


def advisory(psycopg, server):
    """Advisory locks through the server: four threads add to a counter in
    autocommit, each read and write between pg_advisory_lock and
    pg_advisory_unlock, and four more in transactions behind
    pg_advisory_xact_lock (no increment lost: the lock is the only thing
    that orders them); a cycle of advisory waits is a deadlock (40P01) for
    one, and the other goes on."""
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE adv_counter (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    setup.execute("INSERT INTO adv_counter VALUES (1, 0), (2, 0)")
    errors = []

    def session_level(k):
        c = psycopg.connect(server.dsn(), autocommit=True)
        try:
            for _ in range(30):
                c.execute("SELECT pg_advisory_lock(1001)")
                v = c.execute("SELECT v FROM adv_counter WHERE id = 1").fetchone()[0]
                c.execute("UPDATE adv_counter SET v = %s WHERE id = 1", (v + 1,))
                check(c.execute("SELECT pg_advisory_unlock(1001)").fetchone(), (True,), "unlocked")
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    def transaction_level(k):
        c = psycopg.connect(server.dsn())
        try:
            for _ in range(30):
                while True:
                    try:
                        c.execute("SELECT pg_advisory_xact_lock(7, 2)")
                        v = c.execute("SELECT v FROM adv_counter WHERE id = 2").fetchone()[0]
                        c.execute("UPDATE adv_counter SET v = %s WHERE id = 2", (v + 1,))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=session_level, args=(k,)) for k in range(4)]
    threads += [threading.Thread(target=transaction_level, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "no errors")
    check(setup.execute("SELECT v FROM adv_counter ORDER BY id").fetchall(), [(120,), (120,)], "no increment lost")
    check(setup.execute("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'").fetchone(), (0,),
          "every lock let go")
    # A deadlock of advisory locks: one of the two fails, the other goes on.
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("SELECT pg_advisory_lock(1)")
    b.execute("SELECT pg_advisory_lock(2)")
    outcome = {}

    def second(conn, key, name):
        try:
            conn.execute("SELECT pg_advisory_lock(%s)" % key)
            outcome[name] = "ok"
        except psycopg.Error as e:
            outcome[name] = e.sqlstate
            conn.execute("SELECT pg_advisory_unlock_all()")

    ta = threading.Thread(target=second, args=(a, 2, "a"))
    ta.start()
    time.sleep(0.2)
    second(b, 1, "b")
    ta.join(30)
    check(sorted(outcome.values()), ["40P01", "ok"], "one deadlocks, the other gets its lock")
    a.execute("SELECT pg_advisory_unlock_all()")
    b.execute("SELECT pg_advisory_unlock_all()")
    check(setup.execute("SELECT count(*) FROM pg_locks").fetchone(), (0,), "all let go")
    for c in (a, b, setup):
        c.close()


def replication(psycopg, program, root):
    """Streaming replication and point-in-time recovery between servers: a
    primary archiving (--archive) and asking passwords (SCRAM); a replica
    made from nothing (--replica-of: a base backup, then the stream),
    following writes, DDL and VACUUM, refusing its own writes (25006) but
    keeping temporary tables, shown in pg_stat_replication and
    pg_stat_wal_receiver, ending a transaction that blocks applying past
    --max-standby-streaming-delay (40001), resuming after a restart from the
    archive (--wal-keep-size 0 keeps no records in memory), refusing a
    primary of another history, and promoted (pg_promote); a base backup
    taken with --base-backup and brought to a time with --recover-from."""
    archive = os.path.join(root, "repl-archive")
    if TCP:
        subprocess.run([program, "--database", os.path.join(root, "repl-primary"), "-e", "ALTER ROLE dsadb PASSWORD 'setup'"],
                       check=True, capture_output=True)
    primary = Server(program, os.path.join(root, "repl-primary"),
                     extra=["--archive", archive, "--auth", "scram-sha-256", "--auth-local", "trust",
                            "--wal-keep-size", "0"])
    replica = None
    try:
        owner = psycopg.connect(host="127.0.0.1" if TCP else primary.socket_dir, port=primary.port,
                                password="setup" if TCP else None, user="dsadb", dbname="db", autocommit=True)
        owner.execute("ALTER ROLE dsadb PASSWORD 'rep secret'")
        owner.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        owner.execute("INSERT INTO t SELECT x, 'v' || x FROM generate_series(1, 2000) AS g(x)")
        conninfo = "host=127.0.0.1 port=%d user=dsadb password='rep secret' application_name=standby1" % primary.port
        replica_dir = os.path.join(root, "repl-replica")
        replica = Server(program, replica_dir, extra=["--replica-of", conninfo, "--max-standby-streaming-delay", "700"])
        r = psycopg.connect(replica.dsn(), autocommit=True)

        def caught_up(timeout=15):
            deadline = time.time() + timeout
            while time.time() < deadline:
                want = owner.execute("SELECT pg_current_wal_lsn()").fetchone()[0]
                if r.execute("SELECT pg_last_wal_replay_lsn()").fetchone()[0] == want:
                    return
                time.sleep(0.02)
            raise AssertionError("the replica did not catch up")

        check(r.execute("SELECT count(*), pg_is_in_recovery() FROM t").fetchone(), (2000, True), "made from nothing")
        owner.execute("UPDATE t SET v = 'changed' WHERE id <= 100")
        owner.execute("DELETE FROM t WHERE id > 1900")
        owner.execute("CREATE TABLE u (k TEXT PRIMARY KEY, n INTEGER)")
        owner.execute("INSERT INTO u VALUES ('a', 1), ('b', 2)")
        owner.execute("ALTER TABLE u ADD COLUMN w INTEGER DEFAULT 5")
        owner.execute("CREATE INDEX u_n ON u (n)")
        caught_up()
        check(r.execute("SELECT count(*), count(*) FILTER (WHERE v = 'changed') FROM t").fetchone(), (1900, 100),
              "writes followed")
        check(r.execute("SELECT * FROM u ORDER BY k").fetchall(), [("a", 1, 5), ("b", 2, 5)], "DDL followed")
        for sql in ("INSERT INTO t VALUES (1, 'x')", "UPDATE t SET v = 'x'", "CREATE TABLE z (x INTEGER)",
                    "SELECT * FROM t FOR UPDATE", "SELECT nextval('nope_seq')"):
            try:
                r.execute(sql)
                check("ran", "refused", sql)
            except psycopg.Error as e:
                check(e.sqlstate in ("25006", "42P01"), True, (sql, e.sqlstate))
        r.execute("CREATE TEMP TABLE scratch AS SELECT id FROM t WHERE id < 5")
        check(r.execute("SELECT count(*) FROM scratch").fetchone(), (4,), "a replica's temporary table")
        check(owner.execute("SELECT application_name, state, sync_state, replay_lsn = pg_current_wal_lsn() "
                            "FROM pg_stat_replication").fetchall(), [("standby1", "streaming", "async", True)],
              "pg_stat_replication")
        check(r.execute("SELECT status, sender_port, conninfo LIKE '%%password%%' FROM pg_stat_wal_receiver").fetchone(),
              ("streaming", primary.port, False), "pg_stat_wal_receiver, no password shown")
        check(owner.execute("SELECT archived_count > 0, failed_count FROM pg_stat_archiver").fetchone(), (True, 0),
              "pg_stat_archiver")
        # VACUUM on the primary: the replica compacts at the same point.
        owner.execute("VACUUM")
        owner.execute("UPDATE t SET v = 'after vacuum' WHERE id BETWEEN 500 AND 520")
        caught_up()
        check(r.execute("SELECT * FROM t ORDER BY id").fetchall(), owner.execute("SELECT * FROM t ORDER BY id").fetchall(),
              "the same rows after VACUUM")
        # A transaction on the replica holds applying back, then is ended.
        r.execute("BEGIN ISOLATION LEVEL REPEATABLE READ")
        first = r.execute("SELECT count(*) FROM t WHERE v = 'held'").fetchone()
        owner.execute("UPDATE t SET v = 'held' WHERE id < 10")
        time.sleep(0.3)
        check(r.execute("SELECT count(*) FROM t WHERE v = 'held'").fetchone(), first, "the snapshot holds")
        time.sleep(1.2)
        try:
            r.execute("SELECT 1")
            check("alive", "ended", "a transaction past the delay")
        except psycopg.Error as e:
            check(getattr(e, "sqlstate", None) in ("40001", None), True, ("conflict with recovery", e))
        r = psycopg.connect(replica.dsn(), autocommit=True)
        caught_up()
        check(r.execute("SELECT count(*) FROM t WHERE v = 'held'").fetchone(), (9,), "applied after it ended")
        # A restart: the replica resumes, reading the archive (no records kept in memory).
        r.close()
        replica.stop()
        owner.execute("INSERT INTO t VALUES (5000, 'while the replica was down')")
        owner.execute("INSERT INTO u (k, n) VALUES ('c', 3)")
        replica = Server(program, replica_dir, extra=["--replica-of", conninfo])
        r = psycopg.connect(replica.dsn(), autocommit=True)
        caught_up()
        check(r.execute("SELECT v FROM t WHERE id = 5000").fetchone(), ("while the replica was down",), "resumed")
        # A base backup by the client tool, brought to a time by recovery.
        backup = os.path.join(root, "repl-backup")
        done = subprocess.run([program, "--base-backup", backup, "--replica-of", conninfo], capture_output=True, text=True)
        check(done.returncode, 0, ("--base-backup", done.stderr))
        owner.execute("INSERT INTO t VALUES (6000, 'before the target')")
        time.sleep(0.05)
        target = owner.execute("SELECT now()").fetchone()[0]
        time.sleep(0.05)
        owner.execute("INSERT INTO t VALUES (7000, 'after the target')")
        owner.execute("DROP TABLE u")
        owner.execute("SELECT pg_switch_wal()")
        restored = os.path.join(root, "repl-restored")
        shutil.copytree(backup, restored)
        done = subprocess.run([program, "--database", restored, "--recover-from", archive, "--recovery-target-time",
                               str(target)], capture_output=True, text=True)
        check(done.returncode, 0, ("--recover-from", done.stderr))
        check("a new history" in done.stderr, True, ("stopped short of the archive's end", done.stderr))
        done = subprocess.run([program, "--database", restored, "-e",
                               "SELECT count(*) FROM t WHERE id IN (6000, 7000); SELECT count(*) FROM u"],
                              capture_output=True, text=True)
        check(done.stdout.split(), ["count", "1", "count", "3"], ("the database at the target", done.stdout,
                                                                  done.stderr))
        # A primary of another history: the replica refuses to follow it.
        other = Server(program, os.path.join(root, "repl-other"))
        try:
            psycopg.connect(other.dsn(), autocommit=True).execute("CREATE TABLE w (x INTEGER)")
            r.close()
            replica.stop()
            stray = Server(program, replica_dir,
                           extra=["--replica-of", "host=127.0.0.1 port=%d user=dsadb" % other.port])
            time.sleep(0.6)
            s = psycopg.connect(stray.dsn(), autocommit=True)
            check(s.execute("SELECT count(*) FROM t").fetchone()[0] > 0, True, "its own rows still served")
            s.close()
            err = stray.stop()
            check("another than this replica's" in err, True, ("identity refused", err[-300:]))
        finally:
            other.stop()
        # Promotion.
        replica = Server(program, replica_dir, extra=["--replica-of", conninfo])
        r = psycopg.connect(replica.dsn(), autocommit=True)
        caught_up()
        check(r.execute("SELECT pg_promote()").fetchone(), (True,), "pg_promote")
        deadline = time.time() + 5
        while r.execute("SELECT pg_is_in_recovery()").fetchone()[0] and time.time() < deadline:
            time.sleep(0.05)
        r.execute("INSERT INTO t VALUES (8000, 'written on the promoted replica')")
        check(r.execute("SELECT v FROM t WHERE id = 8000").fetchone(), ("written on the promoted replica",),
              "promoted: it writes")
        check(owner.execute("SELECT count(*) FROM t WHERE id = 8000").fetchone(), (0,), "the old primary apart")
        try:
            r.execute("SELECT pg_promote()")
            check("promoted", "refused", "a second promotion")
        except psycopg.Error as e:
            check(e.sqlstate, "55000", "not in recovery")
        r.close()
        owner.close()
    finally:
        if replica:
            replica.stop()
        primary.stop()


def replication_extras(psycopg, program, root):
    """Synchronous replication (synchronous_standby_names FIRST and ANY,
    synchronous_commit local, remote_write and on, a wait cancelled), ALTER
    SYSTEM (dsadb.auto.conf, the command line winning at start), libpq's
    target_session_attrs, hot-standby reports, a cascaded replica, a
    delayed one (recovery_min_apply_delay), replay paused and resumed,
    wal_sender_timeout and wal_receiver_timeout, one archiver per history,
    and a promoted replica archiving its new history beside the old."""
    import signal
    import threading

    def wait_for(f, what, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = f()
            if v:
                return v
            time.sleep(0.03)
        raise AssertionError("timed out waiting for " + what)

    def owner_dsn(server):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port

    def replica_args(primary, name, *more):
        return ["--replica-of", "host=127.0.0.1 port=%d user=dsadb application_name=%s" % (primary.port, name)] + \
               list(more)

    def in_background(conn, sql):
        done = []

        def run():
            try:
                conn.execute(sql)
                done.append("ok")
            except Exception as e:      # noqa: BLE001 - the outcome is what is checked
                done.append(e)
        t = threading.Thread(target=run)
        t.start()
        return t, done

    # ALTER SYSTEM's values outlive the server; the command line wins at start.
    conf_dir = os.path.join(root, "x-conf")
    server = Server(program, conf_dir)
    try:
        c = psycopg.connect(owner_dsn(server), autocommit=True)
        check(c.execute("SHOW wal_sender_timeout").fetchone(), ("1min",), "a default")
        c.execute("ALTER SYSTEM SET wal_sender_timeout = '45s'")
        c.execute("ALTER SYSTEM SET wal_keep_size TO 128")
        c.execute("ALTER SYSTEM SET synchronous_standby_names = 'ANY 2 (\"A b\", c, *)'")
        check(c.execute("SELECT current_setting('wal_sender_timeout'), current_setting('wal_keep_size'), "
                        "current_setting('synchronous_standby_names')").fetchone(),
              ("45s", "128MB", 'ANY 2 ("A b", c, *)'), "ALTER SYSTEM SET")
        for sql, state in (("ALTER SYSTEM SET wal_sender_timeout = 'soon'", "22023"),
                           ("ALTER SYSTEM SET max_standby_streaming_delay = -5", "22023"),
                           ("ALTER SYSTEM SET synchronous_standby_names = 'FIRST 0 (a)'", "22023"),
                           ("ALTER SYSTEM SET synchronous_standby_names = 'FIRST 1 (a'", "22023"),
                           ("ALTER SYSTEM SET no_such_setting = 1", "42704"),
                           ("ALTER SYSTEM SET synchronous_commit = off", "0A000"),
                           ("ALTER SYSTEM", "42601")):
            try:
                c.execute(sql)
                check("ran", "refused", sql)
            except psycopg.Error as e:
                check(e.sqlstate, state, sql)
        c.execute("BEGIN")
        try:
            c.execute("ALTER SYSTEM SET wal_sender_timeout = 1000")
            check("ran", "refused", "ALTER SYSTEM in a block")
        except psycopg.Error as e:
            check(e.sqlstate, "25001", "ALTER SYSTEM in a block")
        c.execute("ROLLBACK")
        # Synchronous standbys are named, and none streams: local does not wait.
        c.execute("SET synchronous_commit = local")
        c.execute("CREATE ROLE plain LOGIN")
        p = psycopg.connect("host=127.0.0.1 port=%d user=plain dbname=db" % server.port, autocommit=True)
        try:
            p.execute("ALTER SYSTEM SET wal_sender_timeout = 1000")
            check("ran", "refused", "ALTER SYSTEM by a plain role")
        except psycopg.Error as e:
            check(e.sqlstate, "42501", "ALTER SYSTEM by a plain role")
        p.close()
        check("wal_sender_timeout = '45s'" in open(os.path.join(conf_dir, "dsadb.auto.conf")).read(), True,
              "dsadb.auto.conf")
        c.close()
    finally:
        server.stop()
    server = Server(program, conf_dir, extra=["--wal-keep-size", "1048576"])
    try:
        c = psycopg.connect(owner_dsn(server), autocommit=True)
        check(c.execute("SELECT current_setting('wal_sender_timeout'), current_setting('wal_keep_size'), "
                        "current_setting('synchronous_standby_names')").fetchone(),
              ("45s", "1MB", 'ANY 2 ("A b", c, *)'), "kept, and the command line's")
        c.execute("ALTER SYSTEM RESET ALL")
        check(c.execute("SHOW synchronous_standby_names").fetchone(), ("",), "RESET ALL")
        check(c.execute("SELECT current_setting('wal_keep_size')").fetchone(), ("1MB",), "RESET: the start's value")
        check(c.execute("SELECT pg_reload_conf()").fetchone(), (True,), "pg_reload_conf")
        c.close()
    finally:
        server.stop()

    archive = os.path.join(root, "x-archive")
    primary = Server(program, os.path.join(root, "x-primary"),
                     extra=["--archive", archive, "--wal-sender-timeout", "2000",
                            "--synchronous-standby-names", "FIRST 1 (s1, s2)"])
    servers = [primary]
    frozen = []
    try:
        a = psycopg.connect(owner_dsn(primary), autocommit=True)
        b = psycopg.connect(owner_dsn(primary), autocommit=True)
        # No synchronous standby yet: local commits return, the others wait.
        a.execute("SET synchronous_commit = local")
        a.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        a.execute("CREATE ROLE bob LOGIN")
        notices = []
        b.add_notice_handler(lambda d: notices.append(d.message_primary))
        thread, done = in_background(b, "INSERT INTO t VALUES (1, 'waits')")
        time.sleep(0.4)
        check(done, [], "a commit waits for a synchronous standby")
        b.cancel()
        thread.join(20)
        check(done, ["ok"], "a cancelled wait: the commit stands")
        wait_for(lambda: notices, "the cancelled wait's warning")
        check("canceling wait for synchronous replication" in notices[0], True, notices)
        check(a.execute("SELECT v FROM t").fetchall(), [("waits",)], "committed locally")
        s1 = Server(program, os.path.join(root, "x-s1"),
                    extra=replica_args(primary, "s1", "--max-standby-streaming-delay", "-1",
                                       "--archive", os.path.join(root, "x-s1-archive")))
        servers.append(s1)
        r1 = psycopg.connect(owner_dsn(s1), autocommit=True)
        wait_for(lambda: a.execute("SELECT count(*) FROM pg_stat_replication WHERE state = 'streaming'").fetchone()[0],
                 "s1 streaming")
        # remote_apply: the standby applied it when the commit returns.
        a.execute("SET synchronous_commit = remote_apply")
        for i in range(2, 22):
            a.execute("INSERT INTO t VALUES (%d, 'sync')" % i)
            check(r1.execute("SELECT count(*) FROM t WHERE id = %d" % i).fetchone(), (1,), ("read your write", i))
        check(a.execute("SELECT application_name, sync_state, sync_priority FROM pg_stat_replication").fetchall(),
              [("s1", "sync", 1)], "s1 synchronous")
        check(a.execute("SELECT backend_type, wait_event FROM pg_stat_activity WHERE backend_type = 'walsender'")
              .fetchall(), [("walsender", "WalSenderMain")], "a walsender in pg_stat_activity")
        s2 = Server(program, os.path.join(root, "x-s2"), extra=replica_args(primary, "s2"))
        servers.append(s2)
        r2 = psycopg.connect(owner_dsn(s2), autocommit=True)
        wait_for(lambda: a.execute("SELECT count(*) FROM pg_stat_replication WHERE state = 'streaming'").fetchone()[0]
                 == 2, "s2 streaming")
        check(a.execute("SELECT application_name, sync_state, sync_priority FROM pg_stat_replication ORDER BY 1")
              .fetchall(), [("s1", "sync", 1), ("s2", "potential", 2)], "FIRST 1 (s1, s2)")
        # A quorum: ANY 2 waits for both.
        a.execute("ALTER SYSTEM SET synchronous_standby_names = 'ANY 2 (s1, s2)'")
        check(a.execute("SELECT DISTINCT sync_state FROM pg_stat_replication").fetchall(), [("quorum",)], "ANY 2")
        a.execute("INSERT INTO t VALUES (30, 'both')")
        check((r1.execute("SELECT count(*) FROM t WHERE id = 30").fetchone(),
               r2.execute("SELECT count(*) FROM t WHERE id = 30").fetchone()), ((1,), (1,)), "both applied it")
        # remote_write: received is enough; on: held in the standby's own
        # log, which its transaction does not hold back; remote_apply
        # waits for the applying.
        a.execute("ALTER SYSTEM SET synchronous_standby_names = 's1'")
        r1.execute("BEGIN ISOLATION LEVEL REPEATABLE READ")
        r1.execute("SELECT count(*) FROM t")
        a.execute("SET synchronous_commit = remote_write")
        a.execute("INSERT INTO t VALUES (31, 'received')")
        a.execute("SET synchronous_commit = on")
        a.execute("INSERT INTO t VALUES (34, 'flushed')")
        b.execute("SET synchronous_commit = remote_apply")
        thread, done = in_background(b, "INSERT INTO t VALUES (32, 'applied')")
        time.sleep(0.4)
        check(done, [], "remote_apply waits while the standby's transaction holds its applying")
        r1.execute("COMMIT")
        thread.join(20)
        check(done, ["ok"], "remote_apply: released once applied")
        check(r1.execute("SELECT count(*) FROM t WHERE id IN (31, 32, 34)").fetchone(), (3,), "all applied")
        # A synchronous standby that stops answering holds commits until the list changes.
        s2.process.send_signal(signal.SIGSTOP)
        frozen.append(s2)
        a.execute("ALTER SYSTEM SET synchronous_standby_names = 'FIRST 1 (s2, s1)'")
        thread, done = in_background(b, "INSERT INTO t VALUES (33, 'held')")
        time.sleep(0.4)
        check(done, [], "s2 frozen: the commit waits")
        a.execute("ALTER SYSTEM SET synchronous_standby_names = 's1'")
        thread.join(20)
        check(done, ["ok"], "released by ALTER SYSTEM")
        # wal_sender_timeout: the frozen standby's walsender ends.
        wait_for(lambda: a.execute("SELECT count(*) FROM pg_stat_replication WHERE application_name = 's2'")
                 .fetchone()[0] == 0, "s2's walsender to time out")
        s2.process.send_signal(signal.SIGCONT)
        frozen.remove(s2)
        wait_for(lambda: a.execute("SELECT count(*) FROM pg_stat_replication WHERE application_name = 's2' AND "
                                   "state = 'streaming'").fetchone()[0], "s2 back")
        wait_for(lambda: r2.execute("SELECT count(*) FROM t WHERE id = 33").fetchone()[0], "s2 caught up")
        # Hot standby reports, and libpq choosing by them.
        check((r1.execute("SHOW in_hot_standby").fetchone(), r1.execute("SHOW transaction_read_only").fetchone(),
               r1.info.parameter_status("in_hot_standby"), a.info.parameter_status("in_hot_standby")),
              (("on",), ("on",), "on", "off"), "hot standby reports")
        hosts = "host=127.0.0.1,127.0.0.1 port=%d,%d user=dsadb dbname=db" % (s1.port, primary.port)
        rw = psycopg.connect(hosts + " target_session_attrs=read-write")
        check(rw.info.port, primary.port, "target_session_attrs=read-write")
        rw.close()
        hosts = "host=127.0.0.1,127.0.0.1 port=%d,%d user=dsadb dbname=db" % (primary.port, s1.port)
        st = psycopg.connect(hosts + " target_session_attrs=standby")
        check(st.info.port, s1.port, "target_session_attrs=standby")
        st.close()
        try:
            r1.execute("LISTEN jobs")
            check("listened", "refused", "LISTEN on a standby")
        except psycopg.Error as e:
            check(e.sqlstate, "25006", "LISTEN on a standby")
        for sql in ("NOTIFY jobs", "SELECT pg_notify('jobs', 'x')"):
            try:
                r1.execute(sql)
                check("notified", "refused", sql)
            except psycopg.Error as e:
                check(e.sqlstate, "25006", sql)
        # A cascaded replica follows s1.
        c1 = Server(program, os.path.join(root, "x-c1"), extra=replica_args(s1, "c1"))
        servers.append(c1)
        rc = psycopg.connect(owner_dsn(c1), autocommit=True)
        a.execute("INSERT INTO t VALUES (40, 'cascaded')")
        wait_for(lambda: rc.execute("SELECT count(*) FROM t WHERE id = 40").fetchone()[0], "the cascaded row")
        check(r1.execute("SELECT application_name FROM pg_stat_replication").fetchall(), [("c1",)], "s1's walsender")
        # Replay paused and resumed.
        r1.execute("SELECT pg_wal_replay_pause()")
        check(r1.execute("SELECT pg_is_wal_replay_paused(), pg_get_wal_replay_pause_state()").fetchone(),
              (True, "paused"), "paused")
        a.execute("SET synchronous_commit = local")
        a.execute("INSERT INTO t VALUES (41, 'while paused')")
        time.sleep(0.4)
        check(r1.execute("SELECT count(*) FROM t WHERE id = 41").fetchone(), (0,), "nothing applied while paused")
        r1.execute("SELECT pg_wal_replay_resume()")
        wait_for(lambda: r1.execute("SELECT count(*) FROM t WHERE id = 41").fetchone()[0], "resumed")
        try:
            a.execute("SELECT pg_wal_replay_pause()")
            check("paused", "refused", "pausing a primary")
        except psycopg.Error as e:
            check(e.sqlstate, "55000", "pausing a primary")
        # A delayed replica.
        d = Server(program, os.path.join(root, "x-delayed"),
                   extra=replica_args(primary, "delayed", "--recovery-min-apply-delay", "1500"))
        servers.append(d)
        rd = psycopg.connect(owner_dsn(d), autocommit=True)
        check(rd.execute("SHOW recovery_min_apply_delay").fetchone(), ("1500ms",), "the delay shown")
        wait_for(lambda: rd.execute("SELECT count(*) FROM t WHERE id = 41").fetchone()[0], "the delayed replica's start")
        started = time.time()
        a.execute("INSERT INTO t VALUES (42, 'later')")
        time.sleep(0.5)
        check(rd.execute("SELECT count(*) FROM t WHERE id = 42").fetchone(), (0,), "not yet applied")
        wait_for(lambda: rd.execute("SELECT count(*) FROM t WHERE id = 42").fetchone()[0], "the delayed row")
        check(time.time() - started >= 1.4, True, "applied after the delay")
        # One archiver per history: s1 already archives the primary's; another refused.
        busy = subprocess.run([program, "--database", os.path.join(root, "x-s1-copy"), "--replica-of",
                               "host=127.0.0.1 port=%d user=dsadb" % primary.port, "--archive", archive, "--serve",
                               "--port", str(free_port()), "--no-socket"], capture_output=True, text=True, timeout=60)
        check((busy.returncode != 0, "another server is archiving" in busy.stderr), (True, True),
              ("a second archiver", busy.stderr[-300:]))
        # A plain role cannot promote; the owner promotes s1, which archives its new history beside the old.
        bob = psycopg.connect("host=127.0.0.1 port=%d user=bob dbname=db" % s1.port, autocommit=True)
        try:
            bob.execute("SELECT pg_promote()")
            check("promoted", "refused", "pg_promote by a plain role")
        except psycopg.Error as e:
            check(e.sqlstate, "42501", "pg_promote by a plain role")
        bob.close()
        old_identity = os.listdir(os.path.join(root, "x-s1-archive"))
        r1.execute("SELECT pg_promote()")
        wait_for(lambda: not r1.execute("SELECT pg_is_in_recovery()").fetchone()[0], "the promotion")
        check(r1.info.parameter_status("in_hot_standby"), "off", "in_hot_standby after the promotion")
        r1.execute("INSERT INTO t VALUES (50, 'promoted')")
        r1.execute("SELECT pg_switch_wal()")
        histories = sorted(os.listdir(os.path.join(root, "x-s1-archive")))
        check(len(histories), 2, ("a history beside the old", histories, old_identity))
        check(r1.execute("SELECT archived_count > 0, failed_count FROM pg_stat_archiver").fetchone(), (True, 0),
              "archiving the new history")
        for conn in (a, b, r1, r2, rc, rd):
            conn.close()
    finally:
        for server in frozen:
            server.process.send_signal(signal.SIGCONT)
        for server in reversed(servers):
            server.stop()
    # wal_receiver_timeout: a replica leaves a primary that went silent, and comes back.
    primary = Server(program, os.path.join(root, "y-primary"))
    replica = None
    try:
        a = psycopg.connect(owner_dsn(primary), autocommit=True)
        a.execute("CREATE TABLE u (id INTEGER)")
        replica = Server(program, os.path.join(root, "y-replica"),
                         extra=replica_args(primary, "r", "--wal-receiver-timeout", "1500"))
        r = psycopg.connect(owner_dsn(replica), autocommit=True)
        wait_for(lambda: r.execute("SELECT status FROM pg_stat_wal_receiver").fetchone() == ("streaming",),
                 "streaming")
        primary.process.send_signal(signal.SIGSTOP)
        try:
            wait_for(lambda: r.execute("SELECT status FROM pg_stat_wal_receiver").fetchone() != ("streaming",),
                     "the receiver to time out")
        finally:
            primary.process.send_signal(signal.SIGCONT)
        wait_for(lambda: r.execute("SELECT status FROM pg_stat_wal_receiver").fetchone() == ("streaming",),
                 "streaming again")
        a.execute("INSERT INTO u VALUES (1)")
        wait_for(lambda: r.execute("SELECT count(*) FROM u").fetchone()[0], "the row after the timeout")
        a.close()
        r.close()
        err = replica.stop()
        replica = None
        check("terminating walreceiver due to timeout" in err, True, ("the receiver's log", err[-300:]))
    finally:
        if replica:
            replica.stop()
        primary.stop()


def failover(psycopg, program, root):
    """After a failover the other replicas follow the promoted one: its
    history names the one it began from and where (dsadb.history), so a
    cascaded replica (its walsender ended by the promotion) and a peer
    (re-pointed by ALTER SYSTEM SET primary_conninfo, or restarted at it)
    take the new identity and stream on, catching up through the
    promoted server's archive across both histories. A replica with
    changes past the fork is refused."""

    def wait_for(f, what, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = f()
            if v:
                return v
            time.sleep(0.03)
        raise AssertionError("timed out waiting for " + what)

    def owner_dsn(server):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port

    def conninfo(server, name):
        return "host=127.0.0.1 port=%d user=dsadb application_name=%s" % (server.port, name)

    def count(conn):
        return conn.execute("SELECT count(*) FROM t").fetchone()[0]

    pdir = os.path.join(root, "f-primary")
    primary = Server(program, pdir)
    servers = {"p": primary}
    try:
        p = psycopg.connect(owner_dsn(primary), autocommit=True)
        p.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        p.execute("INSERT INTO t SELECT x, 'first' FROM generate_series(1, 20) AS g(x)")
        a = servers["a"] = Server(program, os.path.join(root, "f-a"),
                                  extra=["--replica-of", conninfo(primary, "a"), "--archive",
                                         os.path.join(root, "f-a-archive"), "--wal-keep-size", "0"])
        b = servers["b"] = Server(program, os.path.join(root, "f-b"), extra=["--replica-of", conninfo(primary, "b")])
        c = servers["c"] = Server(program, os.path.join(root, "f-c"), extra=["--replica-of", conninfo(a, "c")])
        ra, rb, rc = (psycopg.connect(owner_dsn(x), autocommit=True) for x in (a, b, c))
        for conn, name in ((ra, "a"), (rb, "b"), (rc, "c")):
            wait_for(lambda: count(conn) == 20, "replica %s" % name)
        identity = open(os.path.join(pdir, "dsadb.identity")).read().strip()
        # b stops; the primary goes on; then it fails.
        rb.close()
        servers.pop("b").stop()
        p.execute("INSERT INTO t SELECT x, 'second' FROM generate_series(21, 50) AS g(x)")
        p.execute("UPDATE t SET v = 'changed' WHERE id <= 5")
        wait_for(lambda: count(ra) == 50 and count(rc) == 50, "a and c at 50")
        # The position after serial S is (S + 1) * 65536.
        fork = int(ra.execute("SELECT pg_wal_lsn_diff(pg_last_wal_replay_lsn(), '0/0')").fetchone()[0]) // 65536 - 1
        p.close()
        servers.pop("p").stop()
        # a is promoted: its history names the old one and the fork.
        ra.execute("SELECT pg_promote()")
        wait_for(lambda: not ra.execute("SELECT pg_is_in_recovery()").fetchone()[0], "the promotion")
        check(open(os.path.join(root, "f-a", "dsadb.history")).read().split(), ["%s:%d" % (identity, fork)],
              "dsadb.history")
        ra.execute("INSERT INTO t VALUES (51, 'after the failover')")
        # c, cascaded from a, follows a's new history.
        wait_for(lambda: count(rc) == 51, "c following a's new history")
        check(rc.execute("SELECT v FROM t WHERE id = 51").fetchone(), ("after the failover",), "c's row 51")
        # b comes back pointed at a: behind the fork, it catches up through a's archive
        # (the old history's records, then the new one's) and follows.
        b = servers["b"] = Server(program, os.path.join(root, "f-b"), extra=["--replica-of", conninfo(a, "b")])
        rb = psycopg.connect(owner_dsn(b), autocommit=True)
        wait_for(lambda: count(rb) == 51, "b following a")
        check(rb.execute("SELECT * FROM t ORDER BY id").fetchall(), ra.execute("SELECT * FROM t ORDER BY id").fetchall(),
              "b's rows are a's")
        check(sorted(r[0] for r in ra.execute("SELECT application_name FROM pg_stat_replication").fetchall()),
              ["b", "c"], "a's replicas")
        # The old primary comes back: a replica made from it has changes past the
        # fork, and pointing it at a is refused; b re-pointed by ALTER SYSTEM back
        # at the old primary is refused too (another history now).
        primary = servers["p"] = Server(program, pdir)
        p = psycopg.connect(owner_dsn(primary), autocommit=True)
        p.execute("INSERT INTO t VALUES (99, 'the old history goes on')")
        d = servers["d"] = Server(program, os.path.join(root, "f-d"), extra=["--replica-of", conninfo(primary, "d")])
        rd = psycopg.connect(owner_dsn(d), autocommit=True)
        wait_for(lambda: count(rd) == 51 and rd.execute("SELECT count(*) FROM t WHERE id = 99").fetchone()[0],
                 "d from the old primary")
        rd.execute("ALTER SYSTEM SET primary_conninfo = '%s'" % conninfo(a, "d"))
        check(rd.execute("SHOW primary_conninfo").fetchone()[0].startswith("host=127.0.0.1 port=%d" % a.port), True,
              "primary_conninfo shown")
        time.sleep(1.0)
        check(rd.execute("SELECT status FROM pg_stat_wal_receiver").fetchone()[0] != "streaming", True,
              "d, past the fork, refused")
        rb.execute("ALTER SYSTEM SET primary_conninfo = '%s'" % conninfo(primary, "b"))
        time.sleep(1.0)
        check(rb.execute("SELECT status FROM pg_stat_wal_receiver").fetchone()[0] != "streaming", True,
              "b refused by the old history")
        rb.execute("ALTER SYSTEM RESET primary_conninfo")
        ra.execute("INSERT INTO t VALUES (52, 'b is back')")
        wait_for(lambda: rb.execute("SELECT count(*) FROM t WHERE id = 52").fetchone()[0], "b back at a")
        try:
            p.execute("ALTER SYSTEM SET primary_conninfo = 'host=x'")
            check("set", "refused", "primary_conninfo on a primary")
        except psycopg.Error as e:
            check(e.sqlstate, "22023", "primary_conninfo on a primary")
        for conn in (p, ra, rb, rc, rd):
            conn.close()
        err = servers.pop("d").stop()
        check("rewind it (dsadb --rewind-from) or make it anew" in err, True, ("d's log", err[-400:]))
        err = servers.pop("b").stop()
        check("following the primary's history" in err, True, ("b's log", err[-400:]))
        err = servers.pop("c").stop()
        check("following the primary's history" in err, True, ("c's log", err[-400:]))
    finally:
        for server in servers.values():
            server.stop()


def rewind(psycopg, program, root):
    """dsadb --database DIR --rewind-from CONNINFO (pg_rewind's way): an
    old primary with changes its replica never had, after the replica was
    promoted, is cut back to the serial where the promoted server's
    history left it, takes that history, and follows the promoted server
    as a replica: its lost changes gone, the new history's streamed. A
    second rewind finds nothing to do. A store compacted after the fork,
    or of an unrelated history, is refused."""

    def wait_for(f, what, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = f()
            if v:
                return v
            time.sleep(0.03)
        raise AssertionError("timed out waiting for " + what)

    def owner_dsn(server):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port

    def conninfo(server, name):
        return "host=127.0.0.1 port=%d user=dsadb application_name=%s" % (server.port, name)

    def rows(conn):
        return conn.execute("SELECT * FROM t ORDER BY id").fetchall()

    def run_rewind(directory, server):
        return subprocess.run([program, "--database", directory, "--rewind-from", conninfo(server, "rewind")],
                              capture_output=True, text=True, timeout=60)

    pdir, rdir, sdir, udir = (os.path.join(root, "w-" + x) for x in ("primary", "replica", "copy", "other"))
    servers = {}
    try:
        primary = servers["p"] = Server(program, pdir)
        p = psycopg.connect(owner_dsn(primary), autocommit=True)
        p.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        p.execute("INSERT INTO t SELECT x, 'first' FROM generate_series(1, 10) AS g(x)")
        replica = servers["r"] = Server(program, rdir, extra=["--replica-of", conninfo(primary, "r")])
        r = psycopg.connect(owner_dsn(replica), autocommit=True)
        wait_for(lambda: len(rows(r)) == 10, "the replica")
        # A copy of the primary at the fork, started as a primary of its own.
        out = subprocess.run([program, "--base-backup", sdir, "--replica-of", conninfo(primary, "copy")],
                             capture_output=True, text=True, timeout=60)
        check(out.returncode, 0, out.stderr)
        # The replica stops; the primary goes on alone (changes past the fork), then fails.
        r.close()
        servers.pop("r").stop()
        expected = rows(p)
        p.execute("INSERT INTO t VALUES (11, 'lost')")
        p.execute("UPDATE t SET v = 'lost too' WHERE id = 1")
        p.execute("CREATE TABLE gone (x INTEGER)")
        p.execute("INSERT INTO gone VALUES (1)")
        p.close()
        servers.pop("p").stop()
        # The replica is promoted and goes on.
        replica = servers["r"] = Server(program, rdir, extra=["--replica-of", conninfo(primary, "r")])
        r = psycopg.connect(owner_dsn(replica), autocommit=True)
        r.execute("SELECT pg_promote()")
        wait_for(lambda: not r.execute("SELECT pg_is_in_recovery()").fetchone()[0], "the promotion")
        r.execute("INSERT INTO t VALUES (12, 'the new history')")
        expected.append((12, "the new history"))
        check(rows(r), expected, "the promoted replica's rows")
        # The old primary is rewound, then follows the promoted replica.
        out = run_rewind(pdir, replica)
        check((out.returncode, "rewound from serial" in out.stderr), (0, True), out.stderr)
        identity = open(os.path.join(rdir, "dsadb.identity")).read().strip()
        check(open(os.path.join(pdir, "dsadb.identity")).read().strip(), identity, "the rewound identity")
        check(open(os.path.join(pdir, "dsadb.history")).read(), open(os.path.join(rdir, "dsadb.history")).read(),
              "the rewound history")
        out = run_rewind(pdir, replica)
        check((out.returncode, "already" in out.stderr), (0, True), ("a second rewind", out.stderr))
        primary = servers["p"] = Server(program, pdir, extra=["--replica-of", conninfo(replica, "p")])
        p = psycopg.connect(owner_dsn(primary), autocommit=True)
        wait_for(lambda: len(rows(p)) == len(expected), "the rewound primary following")
        check(rows(p), expected, "the rewound primary's rows")
        check(p.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'gone'").fetchone(), (0,),
              "the table created past the fork is gone")
        check(p.execute("SELECT pg_is_in_recovery()").fetchone(), (True,), "the rewound primary is a replica")
        r.execute("INSERT INTO t VALUES (13, 'streamed')")
        wait_for(lambda: len(rows(p)) == len(expected) + 1, "row 13 streamed")
        check(r.execute("SELECT application_name, state FROM pg_stat_replication").fetchall(), [("p", "streaming")],
              "the promoted server's replica")
        # The copy goes on as a primary of the old history, compacts (VACUUM), and
        # cannot be cut back to the fork.
        copy = servers["s"] = Server(program, sdir)
        s = psycopg.connect(owner_dsn(copy), autocommit=True)
        s.execute("INSERT INTO t VALUES (14, 'the copy')")
        s.execute("VACUUM")
        s.close()
        servers.pop("s").stop()
        out = run_rewind(sdir, replica)
        check((out.returncode, "compacted after serial" in out.stderr), (1, True), ("a compacted store", out.stderr))
        # A store of another history is refused.
        other = servers["u"] = Server(program, udir)
        u = psycopg.connect(owner_dsn(other), autocommit=True)
        u.execute("CREATE TABLE t (id INTEGER)")
        u.close()
        servers.pop("u").stop()
        out = run_rewind(udir, replica)
        check((out.returncode, "did not begin from this store's" in out.stderr), (1, True),
              ("an unrelated store", out.stderr))
        p.close()
        r.close()
        servers.pop("p").stop()
    finally:
        for server in servers.values():
            server.stop()


def logical_replication(psycopg, program, root):
    """Logical replication between two writable servers: CREATE PUBLICATION
    on one, CREATE SUBSCRIPTION on the other. The subscription copies the
    published tables, then applies inserts, updates (a key's change too)
    and deletes by key, matching columns by name (the subscriber's extra
    column takes its default), with NUMERIC, TIMESTAMPTZ and NULL values;
    tables not published stay. It resumes after the subscriber's restart
    without applying anything twice, waits while disabled, retries after
    an error (a missing table), and the catalog views show it all."""

    def owner(server):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port, autocommit=True)

    def wait_for(f, what, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = f()
            if v:
                return v
            time.sleep(0.05)
        raise AssertionError("timed out waiting for " + what)

    pdir, sdir = os.path.join(root, "l-pub"), os.path.join(root, "l-sub")
    servers = {}
    try:
        pub = servers["p"] = Server(program, pdir)
        sub = servers["s"] = Server(program, sdir)
        p, q = owner(pub), owner(sub)
        p.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, price NUMERIC(10,2), "
                  "at TIMESTAMP WITH TIME ZONE)")
        p.execute("CREATE TABLE notes (k INTEGER PRIMARY KEY, body TEXT)")
        p.execute("CREATE TABLE private (x INTEGER)")
        p.execute("INSERT INTO items VALUES (1, 'one', 1.50, '2026-01-02 03:04:05+00'), (2, 'two', NULL, NULL)")
        p.execute("INSERT INTO notes VALUES (1, 'a note')")
        p.execute("CREATE PUBLICATION shop FOR TABLE items")
        p.execute("ALTER PUBLICATION shop ADD TABLE notes")
        check(p.execute("SELECT pubname, puballtables FROM pg_publication").fetchall(), [("shop", False)],
              "pg_publication")
        check(p.execute("SELECT tablename FROM pg_publication_tables ORDER BY 1").fetchall(), [("items",), ("notes",)],
              "pg_publication_tables")
        q.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, price NUMERIC(10,2), "
                  "at TIMESTAMP WITH TIME ZONE, extra TEXT DEFAULT 'subscriber')")
        conninfo = "host=127.0.0.1 port=%d user=dsadb application_name=shop" % pub.port
        # notes is missing on the subscriber: the copy fails, and is retried once it exists.
        q.execute("CREATE SUBSCRIPTION shop_sub CONNECTION '%s' PUBLICATION shop" % conninfo)
        check(q.execute("SELECT subname, subenabled, subpublications FROM pg_subscription").fetchall(),
              [("shop_sub", True, "{shop}")], "pg_subscription")
        time.sleep(0.5)
        q.execute("CREATE TABLE notes (k INTEGER PRIMARY KEY, body TEXT)")
        rows = lambda: q.execute("SELECT id, name, price, at, extra FROM items ORDER BY id").fetchall()
        wait_for(lambda: len(rows()) == 2, "the first copy", timeout=30)
        check(rows(), [(1, "one", decimal.Decimal("1.50"),
                        datetime.datetime(2026, 1, 2, 3, 4, 5, tzinfo=datetime.timezone.utc), "subscriber"),
                       (2, "two", None, None, "subscriber")], "the copied rows")
        check(q.execute("SELECT * FROM notes").fetchall(), [(1, "a note")], "the second table copied")
        p.execute("INSERT INTO items VALUES (3, 'three', 3.25, now())")
        p.execute("UPDATE items SET name = 'uno', price = 9.99 WHERE id = 1")
        p.execute("DELETE FROM items WHERE id = 2")
        p.execute("UPDATE items SET id = 30 WHERE id = 3")
        p.execute("INSERT INTO private VALUES (1)")
        wait_for(lambda: [r[0] for r in rows()] == [1, 30], "the changes")
        check(rows()[0][:3], (1, "uno", decimal.Decimal("9.99")), "the update")
        check(q.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'private'").fetchone(),
              (0,), "an unpublished table stays")
        # The subscriber restarts; what came meanwhile arrives once.
        q.close()
        servers.pop("s").stop()
        p.execute("INSERT INTO items SELECT x, 'n' || x, x, NULL FROM generate_series(100, 149) AS g(x)")
        sub = servers["s"] = Server(program, sdir)
        q = owner(sub)
        wait_for(lambda: q.execute("SELECT count(*) FROM items").fetchone()[0] == 52, "catching up after a restart")
        check(q.execute("SELECT count(*), sum(price) FROM items WHERE id >= 100").fetchone(),
              (50, decimal.Decimal("6225.00")), "applied once")
        # Disabled, it waits; enabled, it goes on.
        q.execute("ALTER SUBSCRIPTION shop_sub DISABLE")
        time.sleep(0.3)
        p.execute("INSERT INTO notes VALUES (2, 'while disabled')")
        time.sleep(0.5)
        check(q.execute("SELECT count(*) FROM notes").fetchone(), (1,), "a disabled subscription waits")
        q.execute("ALTER SUBSCRIPTION shop_sub ENABLE")
        wait_for(lambda: q.execute("SELECT count(*) FROM notes").fetchone()[0] == 2, "enabled again")
        # The subscriber is writable; dropping the subscription stops the stream.
        q.execute("INSERT INTO items (id, name) VALUES (1000, 'local')")
        q.execute("DROP SUBSCRIPTION shop_sub")
        p.execute("INSERT INTO notes VALUES (3, 'after the drop')")
        time.sleep(0.5)
        check(q.execute("SELECT count(*) FROM notes").fetchone(), (2,), "a dropped subscription")
        check(q.execute("SELECT count(*) FROM pg_subscription").fetchone(), (0,), "none left")
        p.execute("DROP PUBLICATION shop")
        check(p.execute("SELECT count(*) FROM pg_publication").fetchone(), (0,), "the publication dropped")
        for sql, state in (("DROP PUBLICATION shop", "42704"), ("CREATE PUBLICATION x FOR TABLE nothing", "42P01")):
            try:
                p.execute(sql)
                check(sql, state, "an error")
            except psycopg.Error as e:
                check(e.sqlstate, state, sql)
        p.close()
        q.close()
    finally:
        for server in servers.values():
            server.stop()


def two_phase_commit(psycopg, program, root):
    """Two-phase commit through psycopg's own API (tpc_begin, tpc_prepare,
    tpc_recover, tpc_commit, tpc_rollback): a prepared transaction's
    changes stay invisible, its tables refuse other writes (55P03), it
    survives a restart and is listed in pg_prepared_xacts, and COMMIT or
    ROLLBACK PREPARED ends it from any session of its owner. A prepared
    file put back after its commit is recognised by the commit's marker
    and dropped. PostgreSQL's errors: a gid in use (42710), an unknown one
    (42704), another role's (42501), inside a block (25001), the limit
    (53400), after NOTIFY or with DDL (0A000), SET of the limit (55P02)."""

    def owner_dsn(server):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port

    def fails(conn, sql, state, what):
        try:
            conn.execute(sql)
            check(sql, state, what)
        except psycopg.Error as e:
            check(e.sqlstate, state, (what, str(e)))

    directory = os.path.join(root, "two-phase")
    start = lambda: Server(program, directory, extra=["--max-prepared-transactions", "4"])
    servers = {}
    try:
        server = servers["s"] = start()
        owner = psycopg.connect(owner_dsn(server), autocommit=True)
        owner.execute("CREATE TABLE accounts (id INTEGER PRIMARY KEY, balance INTEGER)")
        owner.execute("INSERT INTO accounts VALUES (1, 100), (2, 100)")
        owner.execute("CREATE TABLE other (id INTEGER)")
        balances = lambda: owner.execute("SELECT balance FROM accounts ORDER BY id").fetchall()
        conn = psycopg.connect(owner_dsn(server))
        xid = conn.xid(42, "transfer-1", "branch-a")
        conn.tpc_begin(xid)
        conn.execute("UPDATE accounts SET balance = balance - 30 WHERE id = 1")
        conn.execute("UPDATE accounts SET balance = balance + 30 WHERE id = 2")
        conn.tpc_prepare()
        check(balances(), [(100,), (100,)], "a prepared transaction's changes are invisible")
        check(owner.execute("SELECT gid, owner, database FROM pg_prepared_xacts").fetchall(),
              [(str(xid), "dsadb", "dsadb")], "pg_prepared_xacts")
        fails(owner, "UPDATE accounts SET balance = 0 WHERE id = 1", "55P03", "a held table refuses writes")
        owner.execute("INSERT INTO other VALUES (1)")
        conn.close()
        owner.close()
        servers.pop("s").stop()
        # A restart keeps it; the transaction manager recovers and commits it.
        server = servers["s"] = start()
        owner = psycopg.connect(owner_dsn(server), autocommit=True)
        conn = psycopg.connect(owner_dsn(server))
        recovered = conn.tpc_recover()
        check([(x.format_id, x.gtrid, x.bqual) for x in recovered], [(42, "transfer-1", "branch-a")],
              "tpc_recover after a restart")
        conn.tpc_commit(recovered[0])
        check(balances(), [(70,), (130,)], "committed after the restart")
        check(owner.execute("SELECT count(*) FROM pg_prepared_xacts").fetchone(), (0,), "none left")
        # Prepared, then rolled back.
        conn.tpc_begin(conn.xid(1, "undo", "b"))
        conn.execute("DELETE FROM accounts WHERE id = 2")
        conn.tpc_prepare()
        conn.tpc_rollback()
        check(balances(), [(70,), (130,)], "ROLLBACK PREPARED")
        # The errors PostgreSQL gives.
        owner.execute("BEGIN")
        owner.execute("INSERT INTO other VALUES (2)")
        owner.execute("PREPARE TRANSACTION 'dup'")
        owner.execute("BEGIN")
        owner.execute("SELECT 1")
        fails(owner, "PREPARE TRANSACTION 'dup'", "42710", "a gid in use")
        owner.execute("ROLLBACK")
        fails(owner, "COMMIT PREPARED 'missing'", "42704", "an unknown gid")
        owner.execute("BEGIN")
        fails(owner, "COMMIT PREPARED 'dup'", "25001", "inside a block")
        owner.execute("ROLLBACK")
        owner.execute("CREATE ROLE clerk LOGIN")
        clerk = psycopg.connect("host=127.0.0.1 port=%d user=clerk dbname=db" % server.port, autocommit=True)
        fails(clerk, "COMMIT PREPARED 'dup'", "42501", "another role's")
        clerk.close()
        for name in ("r1", "r2", "r3"):
            owner.execute("BEGIN")
            owner.execute("SELECT 1")
            owner.execute("PREPARE TRANSACTION '%s'" % name)
        owner.execute("BEGIN")
        fails(owner, "PREPARE TRANSACTION 'r4'", "53400", "max_prepared_transactions reached")
        owner.execute("ROLLBACK")
        for name in ("r1", "r2", "r3"):
            owner.execute("COMMIT PREPARED '%s'" % name)
        owner.execute("BEGIN")
        owner.execute("NOTIFY channel")
        fails(owner, "PREPARE TRANSACTION 'n'", "0A000", "after NOTIFY")
        owner.execute("ROLLBACK")
        owner.execute("BEGIN")
        owner.execute("CREATE TABLE ddl (a INTEGER)")
        fails(owner, "PREPARE TRANSACTION 'd'", "0A000", "with DDL")
        owner.execute("ROLLBACK")
        fails(owner, "SET max_prepared_transactions = 9", "55P02", "SET of the limit")
        check(owner.execute("SHOW max_prepared_transactions").fetchone(), ("4",), "SHOW the limit")
        # The commit's marker: the file kept from before COMMIT PREPARED,
        # put back, is dropped at the next start.
        prepared_dir = os.path.join(directory, "dsadb.prepared")
        names = os.listdir(prepared_dir)
        check(len(names), 1, "one prepared file")
        saved = open(os.path.join(prepared_dir, names[0]), "rb").read()
        owner.execute("COMMIT PREPARED 'dup'")
        check(os.listdir(prepared_dir), [], "the file goes with the commit")
        owner.close()
        servers.pop("s").stop()
        open(os.path.join(prepared_dir, names[0]), "wb").write(saved)
        server = servers["s"] = start()
        owner = psycopg.connect(owner_dsn(server), autocommit=True)
        check(owner.execute("SELECT count(*) FROM pg_prepared_xacts").fetchone(), (0,), "a committed file dropped")
        check(os.listdir(prepared_dir), [], "and removed")
        check(owner.execute("SELECT count(*) FROM other").fetchone(), (2,), "the commit applied once")
        owner.close()
        servers.pop("s").stop()
    finally:
        for server in servers.values():
            server.stop()


def incremental_backups(psycopg, program, root):
    """dsadb --base-backup DIR --incremental refreshes a base backup in
    place, from a server or from a database not in use: while neither
    store was rewritten since its label (the source's instance and its
    own, in backup_label, and page 0 alike), only the pages from the
    label's last on are copied; a compaction of either since (VACUUM)
    makes it a whole copy again, as does a directory with no backup yet.
    A backup that went on by itself is brought back to its source."""

    def owner_dsn(server):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port

    def conninfo(server):
        return "host=127.0.0.1 port=%d user=dsadb application_name=backup" % server.port

    def backup(directory, *source):
        return subprocess.run([program, "--base-backup", directory] + list(source) + ["--incremental"],
                              capture_output=True, text=True, timeout=120)

    def query(directory, sql):
        out = subprocess.run([program, "--database", directory, "--integrity-check", "-e", sql], capture_output=True,
                             text=True, timeout=60)
        check(out.returncode, 0, out.stderr)
        return out.stdout.splitlines()

    def instance_of(directory):
        """The store's instance, its generation's (a compaction in the
        background, as the server's VACUUM is, makes the next)."""
        try:
            with open(os.path.join(directory, "dsadb.generation")) as f:
                name = "dsadb.instance.%d" % int(f.read())
        except FileNotFoundError:
            name = "dsadb.instance"
        with open(os.path.join(directory, name)) as f:
            return f.read().strip()

    def label(directory):
        return dict(line.split(" ", 1) for line in open(os.path.join(directory, "backup_label")).read().splitlines())

    def refreshed(out, what):
        check((out.returncode, "refreshed with" in out.stderr), (0, True), (what, out.stderr))

    def whole(out, what):
        check((out.returncode, "base backup of" in out.stderr), (0, True), (what, out.stderr))

    pdir, bdir, ldir = (os.path.join(root, "i-" + x) for x in ("primary", "backup", "local"))
    servers = {}
    try:
        primary = servers["p"] = Server(program, pdir)
        p = psycopg.connect(owner_dsn(primary), autocommit=True)
        p.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        p.execute("INSERT INTO t SELECT x, repeat('x', 200) FROM generate_series(1, 3000) AS g(x)")
        whole(backup(bdir, "--replica-of", conninfo(primary)), "no backup yet")
        pages = int(label(bdir)["pages"])
        check((pages > 100, label(bdir)["first"]), (True, "0"), "a whole base backup")
        p.execute("INSERT INTO t VALUES (3001, 'one more')")
        refreshed(backup(bdir, "--replica-of", conninfo(primary)), "after an insert")
        check(int(label(bdir)["first"]), pages - 1, "from the label's last page")
        check(query(bdir, "SELECT count(*), sum(id) FROM t")[1], "3001\t4504501", "the refreshed backup's rows")
        # A compaction of the source: a whole copy again.
        p.execute("DELETE FROM t WHERE id > 2000")
        p.execute("VACUUM")
        whole(backup(bdir, "--replica-of", conninfo(primary)), "after the source's VACUUM")
        check(query(bdir, "SELECT count(*), sum(id) FROM t")[1], "2000\t2001000", "the copied rows")
        p.execute("INSERT INTO t VALUES (2001, 'after the vacuum')")
        refreshed(backup(bdir, "--replica-of", conninfo(primary)), "after the copy")
        # The backup goes on by itself (a write of its own): refreshed, its own change goes.
        query(bdir, "INSERT INTO t VALUES (9999, 'the backup''s own')")
        p.execute("INSERT INTO t VALUES (2002, 'later')")
        refreshed(backup(bdir, "--replica-of", conninfo(primary)), "a backup that went on")
        check(query(bdir, "SELECT count(*), sum(id), max(id) FROM t")[1], "2002\t2005003\t2002",
              "the backup brought back to its source")
        # The backup's own compaction: a whole copy.
        query(bdir, "VACUUM")
        whole(backup(bdir, "--replica-of", conninfo(primary)), "after the backup's VACUUM")
        p.close()
        servers.pop("p").stop()
        # From a database not in use.
        whole(backup(ldir, "--database", pdir), "a local one")
        query(pdir, "INSERT INTO t VALUES (2003, 'local')")
        refreshed(backup(ldir, "--database", pdir), "a local refresh")
        check(query(ldir, "SELECT count(*), sum(id) FROM t")[1], "2003\t2007006", "the local backup's rows")
        check(label(ldir)["source"], instance_of(pdir), "the source's instance")
        check(label(ldir)["store"], instance_of(ldir), "the backup's instance")
        out = subprocess.run([program, "--base-backup", ldir, "--database", pdir], capture_output=True, text=True,
                             timeout=60)
        check((out.returncode, "--incremental" in out.stderr), (1, True), ("without --incremental", out.stderr))
    finally:
        for server in servers.values():
            server.stop()


def monitoring(psycopg, program):
    """The statistics views over a server: pg_stat_database's backends,
    sessions, kills and deadlocks; another role's queries hidden in
    pg_stat_activity unless pg_monitor (pg_read_all_stats) is granted;
    postgres_exporter's own queries."""
    import threading
    server = Server(program)
    try:
        owner = psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port, autocommit=True)
        owner.execute("CREATE TABLE m (id INTEGER PRIMARY KEY, v INTEGER)")
        owner.execute("INSERT INTO m VALUES (1, 0), (2, 0)")
        owner.execute("CREATE ROLE plain LOGIN")
        owner.execute("CREATE ROLE exporter LOGIN")
        owner.execute("GRANT pg_monitor TO exporter")
        plain = psycopg.connect("host=127.0.0.1 port=%d user=plain dbname=db" % server.port, autocommit=True)
        exporter = psycopg.connect("host=127.0.0.1 port=%d user=exporter dbname=db" % server.port, autocommit=True)
        owner.execute("SELECT 'the owner''s query'")
        check(plain.execute("SELECT query FROM pg_stat_activity WHERE usename = 'dsadb'").fetchall(),
              [("<insufficient privilege>",)], "another role's query hidden")
        check(exporter.execute("SELECT query LIKE '%owner%' FROM pg_stat_activity WHERE usename = 'dsadb'").fetchall(),
              [(True,)], "pg_monitor sees it")
        check(plain.execute("SELECT query LIKE 'SELECT query%' FROM pg_stat_activity WHERE usename = 'plain'")
              .fetchall(), [(True,)], "its own query")
        check(owner.execute("SELECT numbackends, sessions >= 3 FROM pg_stat_database").fetchone(), (3, True),
              "numbackends and sessions")
        # A deadlock between two blocks.
        a = psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port)
        b = psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % server.port)
        a.execute("UPDATE m SET v = 1 WHERE id = 1")
        b.execute("UPDATE m SET v = 1 WHERE id = 2")
        outcome = []

        def second():
            try:
                a.execute("UPDATE m SET v = 2 WHERE id = 2")
                outcome.append("ok")
            except psycopg.Error as e:
                outcome.append(e.sqlstate)
        t = threading.Thread(target=second)
        t.start()
        time.sleep(0.3)
        try:
            b.execute("UPDATE m SET v = 2 WHERE id = 1")
            outcome.append("ok")
        except psycopg.Error as e:
            outcome.append(e.sqlstate)
        b.rollback()
        t.join(10)
        a.rollback()
        check(sorted(outcome), ["40P01", "ok"], "one of the two is the deadlock's victim")
        check(owner.execute("SELECT deadlocks FROM pg_stat_database").fetchone(), (1,), "deadlocks counted")
        pid = plain.info.backend_pid
        owner.execute("SELECT pg_terminate_backend(%d)" % pid)
        time.sleep(0.2)
        check(owner.execute("SELECT sessions_killed FROM pg_stat_database").fetchone(), (1,), "a session killed")
        # postgres_exporter's default queries.
        for sql in ("SELECT pg_database.datname, pg_database_size(pg_database.datname) FROM pg_database",
                    "SELECT EXTRACT(EPOCH FROM (now() - pg_postmaster_start_time()))",
                    "SELECT CASE WHEN NOT pg_is_in_recovery() THEN 0 ELSE GREATEST (0, EXTRACT(EPOCH FROM "
                    "(now() - pg_last_xact_replay_timestamp()))) END AS lag",
                    "SELECT count(*) AS segments, sum(size) AS size FROM pg_ls_waldir() WHERE name ~ '^[0-9A-F]{24}$'",
                    "SELECT datid, datname, numbackends, xact_commit, xact_rollback, blks_read, blks_hit, tup_returned, "
                    "tup_fetched, tup_inserted, tup_updated, tup_deleted, conflicts, temp_files, temp_bytes, "
                    "deadlocks, blk_read_time, blk_write_time, stats_reset FROM pg_stat_database",
                    "SELECT checkpoints_timed, checkpoints_req, checkpoint_write_time, checkpoint_sync_time, "
                    "buffers_checkpoint, buffers_clean, maxwritten_clean, buffers_backend, buffers_backend_fsync, "
                    "buffers_alloc, stats_reset FROM pg_stat_bgwriter",
                    "SELECT current_database() datname, schemaname, relname, seq_scan, seq_tup_read, idx_scan, "
                    "idx_tup_fetch, n_tup_ins, n_tup_upd, n_tup_del, n_tup_hot_upd, n_live_tup, n_dead_tup, "
                    "n_mod_since_analyze, COALESCE(last_vacuum, '1970-01-01Z') AS last_vacuum, "
                    "COALESCE(last_autovacuum, '1970-01-01Z') AS last_autovacuum, "
                    "COALESCE(last_analyze, '1970-01-01Z') AS last_analyze, "
                    "COALESCE(last_autoanalyze, '1970-01-01Z') AS last_autoanalyze, vacuum_count, "
                    "autovacuum_count, analyze_count, autoanalyze_count FROM pg_stat_user_tables",
                    "SELECT current_database() datname, schemaname, relname, heap_blks_read, heap_blks_hit, "
                    "idx_blks_read, idx_blks_hit, toast_blks_read, toast_blks_hit, tidx_blks_read, tidx_blks_hit "
                    "FROM pg_statio_user_tables",
                    "SELECT slot_name, database, active, pg_wal_lsn_diff(pg_current_wal_lsn(), restart_lsn) "
                    "FROM pg_replication_slots",
                    "SELECT pg_database.datname, tmp.mode, COALESCE(count, 0) as count FROM (VALUES "
                    "('accesssharelock'), ('rowexclusivelock')) AS tmp(mode) CROSS JOIN pg_database LEFT JOIN "
                    "(SELECT database, lower(mode) AS mode, count(*) AS count FROM pg_locks WHERE database IS NOT "
                    "NULL GROUP BY database, lower(mode)) AS tmp2 ON tmp.mode = tmp2.mode AND "
                    "pg_database.oid = tmp2.database ORDER BY 1",
                    "SELECT name, setting, COALESCE(unit, ''), short_desc, vartype FROM pg_settings WHERE vartype IN "
                    "('bool', 'integer', 'real', 'enum')"):
            exporter.execute(sql).fetchall()
            check(True, True, sql[:40])
        for conn in (owner, exporter, a, b):
            conn.close()
    finally:
        server.stop()


def cancel_request(port, pid, key):
    """A CancelRequest packet, as libpq sends it, on a connection of its own."""
    import struct
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(struct.pack("!iiii", 16, 80877102, pid, key))
    s.close()


def operations(psycopg, program):
    """pg_stat_activity, cancellation (libpq's cancel, a wrong key, a lock
    wait, pg_cancel_backend), pg_terminate_backend, their permissions, and
    the log of log_min_duration_statement."""
    server = Server(program)
    try:
        dsn = server.dsn()
        a = psycopg.connect(dsn + " application_name=alpha", autocommit=True)
        b = psycopg.connect(dsn + " application_name=beta", autocommit=True)
        c = psycopg.connect(dsn)
        d = psycopg.connect(dsn)
        a.execute("CREATE TABLE ops (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
        a.execute("INSERT INTO ops SELECT x, x FROM generate_series(1, 300000) AS g(x)")
        pid = {name: conn.execute("SELECT pg_backend_pid()").fetchone()[0]
               for name, conn in (("a", a), ("b", b), ("c", c), ("d", d))}
        c.execute("SELECT v FROM ops WHERE id = 1")
        try:
            d.execute("SELECT 1 / 0")
        except psycopg.Error:
            pass
        rows = {r[0]: r[1:] for r in a.execute(
            "SELECT pid, datname, usename, application_name, client_addr, client_port > 0, backend_type, state, "
            "wait_event_type, wait_event, xact_start IS NOT NULL, query_start <= now() + interval '1 hour', "
            "backend_start <= query_start, query FROM pg_stat_activity").fetchall()}
        check(sorted(rows), sorted(pid.values()), "every connection, by its pid")
        # tester is no role: it runs as the owner, whom usename names (as current_user does).
        check(rows[pid["a"]][:11], ("dsadb", "dsadb", "alpha", "127.0.0.1", True, "client backend", "active",
                                    None, None, True, True), "the one asking: active")
        check(rows[pid["a"]][12], "SELECT pid, datname, usename, application_name, client_addr, client_port > 0, "
              "backend_type, state, wait_event_type, wait_event, xact_start IS NOT NULL, query_start <= now() + "
              "interval '1 hour', backend_start <= query_start, query FROM pg_stat_activity", "its own query")
        check(rows[pid["b"]][2:11], ("beta", "127.0.0.1", True, "client backend", "idle", "Client", "ClientRead",
                                     False, True), "idle")
        check(rows[pid["c"]][6:9] + (rows[pid["c"]][9], rows[pid["c"]][12]),
              ("idle in transaction", "Client", "ClientRead", True, "SELECT v FROM ops WHERE id = 1"),
              "idle in a transaction: its start and last query")
        check(rows[pid["d"]][6], "idle in transaction (aborted)", "a failed block")
        c.rollback()
        d.rollback()
        # libpq's cancel stops a running statement; a wrong key does not.
        a.execute("SET statement_timeout = 30000")
        timer = threading.Timer(0.2, cancel_request, (server.port, pid["a"], 12345))
        later = threading.Timer(0.8, a.cancel)
        timer.start()
        later.start()
        start = time.time()
        try:
            a.execute("SELECT count(*) FROM ops x, ops y WHERE x.v + y.v < 0")
            check("finished", "cancelled", "a long statement")
        except psycopg.Error as e:
            check((e.sqlstate, str(e).strip()), ("57014", "canceling statement due to user request"), "cancelled")
        check(time.time() - start >= 0.75, True, "not by the wrong key")
        check(a.execute("SELECT 1").fetchone(), (1,), "the connection goes on")
        # A cancel stops a statement that waits for a lock, and fails its block.
        b.execute("BEGIN")
        b.execute("SELECT v FROM ops WHERE id = 1 FOR UPDATE")
        threading.Timer(0.3, c.cancel).start()
        try:
            c.execute("UPDATE ops SET v = 0 WHERE id = 1")
            check("finished", "cancelled", "a lock wait")
        except psycopg.Error as e:
            check(e.sqlstate, "57014", "the wait cancelled")
        try:
            c.execute("SELECT 1")
            check("ran", "aborted", "after the cancel")
        except psycopg.Error as e:
            check(e.sqlstate, "25P02", "the block failed")
        c.rollback()
        # pg_cancel_backend: the waiter fails, the call answers true.
        failures = []

        def waiter():
            try:
                c.execute("UPDATE ops SET v = 0 WHERE id = 1")
                failures.append("finished")
            except psycopg.Error as e:
                failures.append(e.sqlstate)
                c.rollback()

        t = threading.Thread(target=waiter)
        t.start()
        # Seen waiting: the state between its retries can be another for a
        # moment (a busy machine sees it), so the one the loop saw counts.
        deadline = time.time() + 10
        seen = None
        while time.time() < deadline and seen != ("Lock",):
            seen = a.execute("SELECT wait_event_type FROM pg_stat_activity WHERE pid = %s AND state = 'active'",
                             (pid["c"],)).fetchone()
            if seen != ("Lock",):
                time.sleep(0.02)
        check(seen, ("Lock",), ("pg_stat_activity shows the wait", failures,
                          a.execute("SELECT state, wait_event_type, wait_event, query FROM pg_stat_activity "
                                    "WHERE pid = %s", (pid["c"],)).fetchone()))
        check(a.execute("SELECT pg_cancel_backend(%s), pg_cancel_backend(999999)", (pid["c"],)).fetchone(),
              (True, False), "pg_cancel_backend")
        t.join(10)
        check(failures, ["57014"], "the waiter was cancelled")
        b.execute("ROLLBACK")
        # pg_terminate_backend: the connection ends, its transaction rolls back.
        d.execute("UPDATE ops SET v = -5 WHERE id = 5")
        check(a.execute("SELECT pg_terminate_backend(%s)", (pid["d"],)).fetchone(), (True,), "terminated")
        time.sleep(0.1)
        try:
            d.execute("SELECT 1")
            check("alive", "terminated", "the terminated connection")
        except psycopg.OperationalError as e:
            check(getattr(e, "sqlstate", None) in ("57P01", None), True, "57P01")
        check(a.execute("SELECT v FROM ops WHERE id = 5").fetchone(), (5,), "its change rolled back")
        check(b.execute("SELECT v FROM ops WHERE id = 5 FOR UPDATE NOWAIT").fetchone(), (5,), "its locks let go")
        check(a.execute("SELECT count(*) FROM pg_stat_activity").fetchone(), (3,), "three left")
        # A role signals its own role's connections, not the owner's.
        a.execute("CREATE ROLE worker LOGIN")
        w1 = psycopg.connect(server.dsn().replace("user=tester", "user=worker"), autocommit=True)
        w2 = psycopg.connect(server.dsn().replace("user=tester", "user=worker"), autocommit=True)
        w2pid = w2.execute("SELECT pg_backend_pid()").fetchone()[0]
        try:
            w1.execute("SELECT pg_cancel_backend(%s)", (pid["a"],))
            check("allowed", "denied", "a role cancels the owner's")
        except psycopg.Error as e:
            check((e.sqlstate, str(e).strip()), ("42501", "permission denied to cancel query"), "denied")
        try:
            w1.execute("SELECT pg_terminate_backend(%s)", (pid["b"],))
            check("allowed", "denied", "a role terminates the owner's")
        except psycopg.Error as e:
            check(e.sqlstate, "42501", "denied too")
        check(w1.execute("SELECT pg_cancel_backend(%s)", (w2pid,)).fetchone(), (True,), "its own role's")
        check(w1.execute("SELECT usename FROM pg_stat_activity WHERE pid = pg_backend_pid()").fetchone(),
              ("worker",), "usename")
        check(w2.execute("SELECT pg_terminate_backend(pg_backend_pid())").fetchone(), (True,), "itself")
        time.sleep(0.1)
        try:
            w2.execute("SELECT 1")
            check("alive", "terminated", "a connection that terminated itself")
        except psycopg.OperationalError:
            pass
        # log_min_duration_statement: a statement's line, by session.
        b.execute("SET log_min_duration_statement = 0")
        b.execute("SELECT 'logged-simple'")
        b.execute("SELECT %s::text || '-extended'", ("logged",), prepare=True)
        b.execute("SET log_min_duration_statement = -1")
        b.execute("SELECT 'not-logged'")
        e = psycopg.connect(dsn + " options='-c log_min_duration_statement=0'", autocommit=True)
        e.execute("SELECT 'logged-by-startup'")
        check(e.execute("SHOW log_min_duration_statement").fetchone(), ("0",), "a startup option")
        b.execute("SET log_min_duration_statement = 100000")
        b.execute("SELECT 'too-quick'")
        # log_statement: by class, as the statements arrive.
        b.execute("SET log_statement = 'ddl'")
        b.execute("CREATE TABLE logged_ddl (x INTEGER)")
        b.execute("INSERT INTO logged_ddl VALUES (1)")
        b.execute("SET log_statement = 'mod'")
        b.execute("INSERT INTO logged_ddl VALUES (2)")
        b.execute("SELECT 'select-not-under-mod' FROM logged_ddl")
        b.execute("SET log_statement = 'all'")
        b.execute("SELECT 'select-under-all'")
        b.execute("SELECT %s::text", ("bound-under-all",), prepare=True)
        b.execute("SET log_statement = 'none'")
        b.execute("DROP TABLE logged_ddl")
        for conn in (a, b, c, e, w1):
            conn.close()
    finally:
        err = server.stop()
    lines = [line for line in err.splitlines() if " LOG:  duration: " in line]
    check(any("statement: SELECT 'logged-simple'" in line for line in lines), True, ("simple logged", lines))
    check(any("execute" in line and "-extended" in line for line in lines), True, ("execute logged", lines))
    check(any("SELECT 'logged-by-startup'" in line for line in lines), True, ("startup option", lines))
    check(any("not-logged" in line or "too-quick" in line for line in lines), False, ("not logged", lines))
    check(all(line[4] == "-" and " UTC [" in line for line in lines), True, ("the line's form", lines))
    statements = [line.split(" LOG:  ", 1)[1] for line in err.splitlines() if " LOG:  statement: " in line or
                  " LOG:  execute <unnamed>: " in line and "duration" not in line]
    check(statements,
          ["statement: CREATE TABLE logged_ddl (x INTEGER)", "statement: INSERT INTO logged_ddl VALUES (2)",
           "statement: SELECT 'select-under-all'", "execute <unnamed>: SELECT $1::text",
           "statement: SET log_statement = 'none'"],
          ("log_statement by class, as they arrive", statements))


def temporary_tables(psycopg, server):
    """Each connection's temporary tables are its own (pg_temp_<n>): the
    same name in two, beside a permanent table they hide, and gone with
    their connection, sequences and indexes too."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE tt (x INTEGER)")
    a.execute("INSERT INTO tt VALUES (100)")
    a.execute("CREATE TEMP TABLE tt (x INTEGER)")
    a.execute("INSERT INTO tt VALUES (1)")
    b.execute("CREATE TEMPORARY TABLE tt (y INTEGER PRIMARY KEY, z SERIAL)")
    b.execute("CREATE INDEX tt_y ON tt (y)")
    b.execute("INSERT INTO tt (y) VALUES (2), (3)")
    check(a.execute("SELECT * FROM tt").fetchall(), [(1,)], "the session's own first")
    check(a.execute("SELECT * FROM public.tt").fetchall(), [(100,)], "the permanent one, named")
    check(a.execute("SELECT * FROM pg_temp.tt").fetchall(), [(1,)], "pg_temp names the session's")
    check(b.execute("SELECT * FROM tt ORDER BY y").fetchall(), [(2, 1), (3, 2)], "another session's table")
    schemas = [r[0] for r in a.execute("SELECT schemaname FROM pg_tables WHERE tablename = 'tt' ORDER BY 1")]
    check((len(schemas), schemas[-1], all(x.startswith("pg_temp_") for x in schemas[:-1])), (3, "public", True),
          "pg_tables lists each namespace")
    b.close()
    a.close()
    time.sleep(0.3)
    c = psycopg.connect(server.dsn(), autocommit=True)
    check(c.execute("SELECT * FROM tt").fetchall(), [(100,)], "their tables left with them")
    c.execute("CREATE TEMP TABLE tt (y INTEGER PRIMARY KEY, z SERIAL)")
    c.execute("CREATE INDEX tt_y ON tt (y)")
    c.execute("INSERT INTO tt (y) VALUES (5)")
    check(c.execute("SELECT * FROM tt").fetchall(), [(5, 1)], "the names free again, the sequence new")
    c.execute("DROP TABLE tt")
    check(c.execute("SELECT * FROM tt").fetchall(), [(100,)], "dropped: the permanent one again")
    c.execute("DROP TABLE tt")
    c.close()
    # PostgreSQL's TEMP VIEW and TEMP SEQUENCE: the session's too.
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE tv_base (k INTEGER)")
    a.execute("INSERT INTO tv_base VALUES (1)")
    a.execute("CREATE TEMP SEQUENCE ts")
    a.execute("CREATE TEMP TABLE tt2 (x INTEGER)")
    a.execute("INSERT INTO tt2 VALUES (7)")
    a.execute("CREATE TEMP VIEW tv AS SELECT k * 2 AS d, (SELECT x FROM tt2) AS x FROM tv_base")
    check(a.execute("SELECT nextval('ts'), nextval('ts')").fetchall(), [(1, 2)], "a temporary sequence")
    check(a.execute("SELECT * FROM tv").fetchall(), [(2, 7)], "a temporary view over a temporary table")
    b.execute("CREATE TEMP SEQUENCE ts START 100")
    b.execute("CREATE OR REPLACE TEMP VIEW tv AS SELECT k * 3 AS d FROM tv_base")
    check(b.execute("SELECT nextval('ts')").fetchall(), [(100,)], "another session's sequence")
    check(b.execute("SELECT * FROM tv").fetchall(), [(3,)], "another session's view")
    check(a.execute("SELECT nextval('ts')").fetchall(), [(3,)], "the first session's sequence")
    a.close()
    b.close()
    time.sleep(0.3)
    c = psycopg.connect(server.dsn(), autocommit=True)
    check(c.execute("SELECT count(*) FROM pg_class WHERE relname IN ('ts', 'tv')").fetchall(), [(0,)],
          "temporary views and sequences left with their sessions")
    c.execute("DROP TABLE tv_base")
    c.close()


def tls(psycopg, program):
    """--tls-cert and --tls-key: TLS for those who ask (sslmode require
    and prefer), the clear for the others; large results and COPY both
    ways through it; --require-tls refuses TCP in the clear, not the Unix
    socket; a key that is not the certificate's stops the server."""
    work = tempfile.mkdtemp(prefix="dsadb-tls-")
    cert, key = os.path.join(work, "cert.pem"), os.path.join(work, "key.pem")
    made = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
                           "-out", cert, "-days", "2", "-subj", "/CN=localhost"], capture_output=True)
    if made.returncode != 0:
        shutil.rmtree(work, ignore_errors=True)
        return
    server = Server(program, None, ["--tls-cert", cert, "--tls-key", key])
    try:
        for mode, encrypted in (("require", True), ("prefer", True), ("disable", False)):
            with psycopg.connect(server.dsn(sslmode=mode), autocommit=True) as conn:
                check(bool(conn.pgconn.ssl_in_use), encrypted, "sslmode " + mode)
                check(conn.execute("SELECT length(repeat('x', 3000000))").fetchone(), (3000000,), "a large value")
                rows = conn.execute("SELECT x FROM generate_series(1, 100000) AS q(x)").fetchall()
                check((len(rows), rows[-1]), (100000, (100000,)), "many rows")
                conn.execute("CREATE TEMP TABLE c (a TEXT)")
                with conn.cursor().copy("COPY c FROM STDIN") as cp:
                    for i in range(20000):
                        cp.write_row(("row %d" % i,))
                check(conn.execute("SELECT count(*) FROM c").fetchone(), (20000,), "COPY in")
                out = []
                with conn.cursor().copy("COPY c TO STDOUT") as cp:
                    for row in cp.rows():
                        out.append(row)
                check(len(out), 20000, "COPY out")
    finally:
        server.stop()
    server = Server(program, None, ["--tls-cert", cert, "--tls-key", key, "--require-tls"])
    try:
        with psycopg.connect(server.dsn(sslmode="require"), autocommit=True) as conn:
            check(conn.execute("SELECT 1").fetchone(), (1,), "TLS when required")
        try:
            psycopg.connect(server.dsn(sslmode="disable"))
            got = None
        except psycopg.OperationalError as e:
            got = "requires TLS" in str(e)
        check(got, True, "the clear refused over TCP")
        if not TCP:
            with psycopg.connect("host=%s port=%d user=tester dbname=db" % (server.socket_dir, server.port),
                                 autocommit=True) as conn:
                check(conn.execute("SELECT 2").fetchone(), (2,), "the Unix socket needs no TLS")
    finally:
        server.stop()
    other = os.path.join(work, "other.pem")
    subprocess.run(["openssl", "genrsa", "-out", other, "2048"], capture_output=True)
    bad = subprocess.run([program, "--serve", "--port", str(free_port()), "--no-socket", "--tls-cert", cert,
                          "--tls-key", other], capture_output=True, text=True, timeout=20)
    check((bad.returncode != 0, "TLS" in bad.stderr), (True, True), "a key that is not the certificate's")
    shutil.rmtree(work, ignore_errors=True)


def psql_and_pgbench(server):
    psql = shutil.which("psql") or "/usr/lib/postgresql/16/bin/psql"
    if not os.path.exists(psql):
        return
    run = subprocess.run([psql, "-h", "127.0.0.1" if TCP else server.socket_dir, "-p", str(server.port), "-X", "-A", "-t", "-c",
                          "SELECT 1 + 1; SELECT 'a' || 'b'"], capture_output=True, text=True, timeout=30)
    check((run.returncode, run.stdout.split()), (0, ["2", "ab"]), run.stderr)
    script = "CREATE TABLE q (id INTEGER PRIMARY KEY, v TEXT);\n\\copy q FROM stdin\n1\tone\n2\ttwo\n\\.\n" \
             "SELECT count(*) FROM q;\n"
    run = subprocess.run([psql, "-h", "127.0.0.1", "-p", str(server.port), "-X", "-A", "-t", "-v",
                          "ON_ERROR_STOP=1"], input=script, capture_output=True, text=True, timeout=30)
    check((run.returncode, run.stdout.split()[-1]), (0, "2"), run.stderr)
    pgbench = os.path.join(os.path.dirname(psql), "pgbench")
    if os.path.exists(pgbench):
        run = subprocess.run([pgbench, "-h", "127.0.0.1", "-p", str(server.port), "-i", "-s", "1", "-q"],
                             capture_output=True, text=True, timeout=120)
        check(run.returncode, 0, run.stderr)
        run = subprocess.run([pgbench, "-h", "127.0.0.1", "-p", str(server.port), "-c", "4", "-j", "2", "-t", "50",
                              "-n"], capture_output=True, text=True, timeout=120)
        check((run.returncode, "number of failed transactions: 0" in run.stdout), (0, True), run.stdout + run.stderr)


PG_DUMP_SCHEMA = """
CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT 'x', score NUMERIC(10,2));
INSERT INTO t VALUES (1, 'a', 1.5), (2, 'b', NULL), (3, 'it''s', -0.25);
CREATE TABLE child (id INTEGER PRIMARY KEY, t_id INTEGER REFERENCES t(id) ON DELETE CASCADE,
                    note VARCHAR(20) UNIQUE, CHECK (id > 0));
INSERT INTO child VALUES (10, 1, 'n1'), (11, 2, NULL);
CREATE INDEX child_t ON child (t_id);
CREATE SEQUENCE s START 5;
SELECT nextval('s');
CREATE VIEW v AS SELECT t.id, t.name, child.note FROM t JOIN child ON child.t_id = t.id;
CREATE SCHEMA app;
CREATE TABLE app.items (k BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, label TEXT, tags TEXT[]);
INSERT INTO app.items (label, tags) VALUES ('one', ARRAY['a', 'b']), ('two', NULL);
COMMENT ON TABLE t IS 'the t table';
COMMENT ON COLUMN t.name IS 'a name';
CREATE FUNCTION add1(x INTEGER) RETURNS INTEGER LANGUAGE SQL RETURN x + 1;
"""


def pg_dump_round_trip(program, root):
    """PostgreSQL's pg_dump reads the server's catalog; psql loads its
    output into a new server, which dumps the same again and holds the
    same rows, identity and sequence where they were."""
    psql = shutil.which("psql") or "/usr/lib/postgresql/16/bin/psql"
    pg_dump = os.path.join(os.path.dirname(psql), "pg_dump")
    if not os.path.exists(psql) or not os.path.exists(pg_dump):
        print("server: no pg_dump, its round trip skipped")
        return
    first = Server(program, os.path.join(root, "dump-from"))
    second = Server(program, os.path.join(root, "dump-to"))
    try:
        base = ["-h", "127.0.0.1", "-U", "dsadb", "-d", "dsadb"]
        run = subprocess.run([psql, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-p", str(first.port)] + base,
                             input=PG_DUMP_SCHEMA, capture_output=True, text=True, timeout=60)
        check(run.returncode, 0, run.stderr)
        dumped = subprocess.run([pg_dump, "-p", str(first.port)] + base, capture_output=True, text=True, timeout=60)
        check(dumped.returncode, 0, dumped.stderr)
        for piece in ("CREATE TABLE public.t", "ADD CONSTRAINT t_pkey PRIMARY KEY (id)", "FOREIGN KEY (t_id)",
                      "ADD GENERATED ALWAYS AS IDENTITY", "CREATE VIEW public.v AS", "COMMENT ON COLUMN public.t.name",
                      "setval('public.s', 5, true)", "CREATE FUNCTION public.add1(x integer)", "COPY public.t"):
            check(piece in dumped.stdout, True, ("pg_dump wrote", piece))
        run = subprocess.run([psql, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-p", str(second.port)] + base,
                             input=dumped.stdout, capture_output=True, text=True, timeout=60)
        check(run.returncode, 0, run.stderr)
        again = subprocess.run([pg_dump, "-p", str(second.port)] + base, capture_output=True, text=True, timeout=60)
        strip = lambda text: [line for line in text.splitlines() if not line.startswith(("\\restrict", "\\unrestrict"))]
        check(strip(again.stdout), strip(dumped.stdout), "the restored database dumps the same")
        script = ("INSERT INTO app.items (label) VALUES ('three') RETURNING k;\n"
                  "SELECT string_agg(id || ':' || name || ':' || coalesce(note, '-'), ',' ORDER BY id) FROM v;\n"
                  "SELECT nextval('s');\nSELECT add1(41);\n")
        run = subprocess.run([psql, "-X", "-q", "-A", "-t", "-p", str(second.port)] + base, input=script,
                             capture_output=True, text=True, timeout=60)
        check(run.stdout.split(), ["3", "1:a:n1,2:b:-", "6", "42"], run.stderr)
    finally:
        first.stop()
        second.stop()


# What PostgreSQL 16 gives for each pipeline (statements before one Sync):
# the transaction status after it, and the table after a ROLLBACK.
PIPELINES = [
    (["INSERT INTO pipe VALUES (1)", "INSERT INTO pipe VALUES (2)", "INSERT INTO pipe VALUES (1)",
      "INSERT INTO pipe VALUES (3)"], "23505", "IDLE", []),
    (["INSERT INTO pipe VALUES (1)", "BEGIN", "INSERT INTO pipe VALUES (2)"], None, "INTRANS", []),
    (["INSERT INTO pipe VALUES (1)", "BEGIN", "INSERT INTO pipe VALUES (2)", "COMMIT", "INSERT INTO pipe VALUES (3)"],
     None, "IDLE", [1, 2, 3]),
    (["INSERT INTO pipe VALUES (1)", "COMMIT", "INSERT INTO pipe VALUES (2)", "INSERT INTO pipe VALUES (2)"],
     "23505", "IDLE", [1]),
    (["INSERT INTO pipe VALUES (1)", "SAVEPOINT s", "INSERT INTO pipe VALUES (2)"], "25P01", "IDLE", []),
    (["SELECT 1", "INSERT INTO pipe VALUES (1)", "SELECT 1/0"], "22012", "IDLE", []),
    (["INSERT INTO pipe VALUES (1)", "ROLLBACK", "INSERT INTO pipe VALUES (2)"], None, "IDLE", [2]),
    (["BEGIN", "INSERT INTO pipe VALUES (1)"], None, "INTRANS", []),
    (["INSERT INTO pipe VALUES (1)", "CHECKPOINT", "INSERT INTO pipe VALUES (2)"], None, "IDLE", [1, 2]),
    (["INSERT INTO pipe VALUES (1)", "INSERT INTO pipe VALUES (2)"], None, "IDLE", [1, 2]),
]


def pipelines(psycopg, server):
    """A pipeline's statements are one implicit transaction, as in
    PostgreSQL: an error rolls back the ones before it too."""
    with psycopg.connect(server.dsn(), autocommit=True) as conn:
        # psycopg's own prepared statements would be lost with a failed
        # pipeline's Parse, on PostgreSQL too (26000 later). An error can
        # reach psycopg before the block ends; it logs the pipeline as
        # aborted then, as with PostgreSQL.
        conn.prepare_threshold = None
        logging.getLogger("psycopg").setLevel(logging.ERROR)
        conn.execute("CREATE TABLE pipe (k INT PRIMARY KEY)")
        for statements, state, status, rows in PIPELINES:
            got = None
            try:
                with conn.pipeline():
                    for sql in statements:
                        conn.execute(sql)
            except psycopg.Error as e:
                got = e.sqlstate
            check(got, state, ("pipeline error", statements))
            check(conn.info.transaction_status.name, status, ("pipeline status", statements))
            if status == "INTRANS":
                conn.execute("ROLLBACK")
            check([r[0] for r in conn.execute("SELECT k FROM pipe ORDER BY k").fetchall()], rows,
                  ("pipeline rows", statements))
            conn.execute("DELETE FROM pipe")
        # A pipeline of reads and writes in one transaction: each read sees
        # the writes before it, and many statements share one commit.
        with conn.pipeline():
            for k in range(200):
                conn.execute("INSERT INTO pipe VALUES (%s)", (k,))
            seen = conn.execute("SELECT count(*) FROM pipe")
        check(seen.fetchone(), (200,), "a read in a pipeline sees its writes")
        conn.execute("DROP TABLE pipe")


def message(kind, body):
    return kind + struct.pack("!i", len(body) + 4) + body


def read_messages(sock, until=None, wait=5.0):
    """Messages as (type, body) until one of type until, or what came
    within wait seconds."""
    data, out = b"", []
    sock.settimeout(wait)
    while True:
        while len(data) >= 5:
            size = struct.unpack("!i", data[1:5])[0]
            if len(data) < size + 1:
                break
            out.append((data[:1], data[5:size + 1]))
            data = data[size + 1:]
            if until and out[-1][0] == until:
                return out
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            return out
        if not chunk:
            return out
        data += chunk


def pipeline_replies(server):
    """Raw protocol: the answers of Parse, Bind and Execute wait for their
    Sync or a Flush, and an error goes out at once with the answers before
    it, as PostgreSQL's do."""
    sock = socket.create_connection(("127.0.0.1", server.port))
    params = b"user\0tester\0database\0db\0\0"
    sock.sendall(struct.pack("!ii", len(params) + 8, 196608) + params)
    check(read_messages(sock, b"Z")[-1][0], b"Z", "raw startup")
    def statement(sql):
        return (message(b"P", b"\0" + sql + b"\0\0\0") + message(b"B", b"\0\0\0\0\0\0\0\0") +
                message(b"E", b"\0\0\0\0\0"))
    sock.sendall(message(b"Q", b"CREATE TABLE raw_pipe (k INT PRIMARY KEY)\0"))
    read_messages(sock, b"Z")
    sock.sendall(statement(b"INSERT INTO raw_pipe VALUES (1)") + statement(b"INSERT INTO raw_pipe VALUES (2)"))
    check(read_messages(sock, wait=0.3), [], "nothing before the Sync")
    sock.sendall(message(b"H", b""))
    got = read_messages(sock, wait=0.5)
    check([kind for kind, _ in got], [b"1", b"2", b"C"] * 2, "a Flush sends what is ready")
    sock.sendall(statement(b"INSERT INTO raw_pipe VALUES (3)"))
    check(read_messages(sock, wait=0.3), [], "nothing before the Sync again")
    sock.sendall(statement(b"INSERT INTO raw_pipe VALUES (1)"))
    got = read_messages(sock, wait=0.5)
    check([kind for kind, _ in got], [b"1", b"2", b"C", b"1", b"2", b"E"], "an error goes out at once")
    sock.sendall(message(b"H", b""))
    check(read_messages(sock, wait=0.3), [], "the rest waits for the Sync")
    sock.sendall(message(b"S", b""))
    got = read_messages(sock, b"Z")
    check([kind for kind, _ in got], [b"Z"], "the Sync ends the pipeline")
    check(got[-1][1], b"I", "rolled back: idle")
    sock.sendall(message(b"Q", b"SELECT count(*) FROM raw_pipe\0"))
    got = read_messages(sock, b"Z")
    check([body for kind, body in got if kind == b"D"], [b"\0\x01\0\0\0\x010"], "the pipeline rolled back")
    sock.sendall(message(b"Q", b"DROP TABLE raw_pipe\0") + message(b"X", b""))
    read_messages(sock, b"Z")
    sock.close()


def main():
    if TCP:
        print("server TCP mode skips local socket authentication and local TLS exemption")
    program = os.path.abspath(sys.argv[1])
    try:
        import psycopg
    except ImportError:
        psycopg = None
    with tempfile.TemporaryDirectory() as root:
        server = Server(program, os.path.join(root, "live"))
        try:
            if psycopg:
                types_and_parameters(psycopg, server)
                prepared_again(psycopg, server)
                prepared_statements(psycopg, server)
                like_escapes(psycopg, server)
                null_order(psycopg, server, program)
                timestamptz_reading(psycopg, server)
                wire_types(psycopg, server)
                text_kept_types(psycopg, server)
                range_wire(psycopg, server)
                infinite_wire(psycopg, server)
                multirange_wire(psycopg, server)
                error_fields(psycopg, server)
                errors_and_blocks(psycopg, server)
                copy(psycopg, server)
                sessions(psycopg, server)
                drivers(psycopg, server)
                idle_connections(psycopg, server)
                holding(psycopg, server)
                deadlock_policies(psycopg, server)
                resumed_query(psycopg, server)
                temporary_tables(psycopg, server)
                repeatable_read(psycopg, server)
                serializable(psycopg, server)
                row_locks(psycopg, server)
                advisory(psycopg, server)
                pipelines(psycopg, server)
            pipeline_replies(server)
            psql_and_pgbench(server)
        finally:
            server.stop()
        pg_dump_round_trip(program, root)
        if psycopg:
            idle_timeout(psycopg, program)
            operations(psycopg, program)
            replication(psycopg, program, root)
            replication_extras(psycopg, program, root)
            failover(psycopg, program, root)
            rewind(psycopg, program, root)
            incremental_backups(psycopg, program, root)
            two_phase_commit(psycopg, program, root)
            logical_replication(psycopg, program, root)
            monitoring(psycopg, program)
            group_commit(psycopg, program, root)
            transfers(psycopg, program, root)
            for scheduler, policy in (("optimistic", "detect"), ("adaptive", "wound_wait"),
                                      ("pessimistic", "wait_die"), ("adaptive(hot=1)", "no_wait")):
                transfers(psycopg, program, root, scheduler, policy)
            rewrites(psycopg, program, root)
            authentication(psycopg, program, root)
            catalog(psycopg, program, root)
            if subprocess.run([program, "--help"], capture_output=True, text=True).stderr.count("--tls-cert"):
                tls(psycopg, program)
    print("server: %d checks passed%s" % (CHECKS[0], "" if psycopg else " (psycopg missing: protocol checks skipped)"))


if __name__ == "__main__":
    main()
