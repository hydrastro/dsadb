#!/usr/bin/env python3
"""PostgreSQL's interval (interval_model = postgresql): months, days and
microseconds, read, written, compared and computed as PostgreSQL 16 does.

Every query of tests/intervals_postgres16.txt (hand-written cases, then
seeded random ones: texts of every kind, arithmetic with datetimes,
intervals and numbers, comparisons, EXTRACT, justify_*, make_interval,
age, to_char, date_trunc, date_bin, RANGE frames and generate_series;
errors by their SQLSTATE) must give PostgreSQL's answer. Then:
columns of the type through reopening, a checkpoint and a dump restored
under interval_model = standard (pg_catalog.interval names the type
whatever the model says); arrays; GROUP BY, DISTINCT, joins, an index,
SUM, AVG, MIN and MAX; the model's switch; and, with psycopg, the
server's text and binary forms.

Usage: pg_intervals.py DSADB_MODULE.so DSADB_CLI
"""
import datetime
import importlib.util
import os
import socket
import subprocess
import sys
import tempfile
import time

CHECKS = [0]
HERE = os.path.dirname(os.path.abspath(__file__))
SESSION = ("SET interval_model = postgresql", "SET boolean_text = postgresql", "SET timestamptz_model = postgresql",
           "SET at_time_zone = postgresql", "SET TIME ZONE 'Europe/Rome'")


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def answer(dsadb, db, sql):
    try:
        rows = db.execute(sql)
    except dsadb.Error as e:
        return (e.sqlstate, [])
    return ("ok", [None if v is None else str(v) for v in rows[0]])


def corpus(dsadb):
    db = dsadb.connect()
    for s in SESSION:
        db.execute(s)
    with open(os.path.join(HERE, "intervals_postgres16.txt")) as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            fields = line.rstrip("\n").split("\t")
            want = (fields[1], [None if c == "\\N" else c for c in fields[2:]])
            check(answer(dsadb, db, fields[0]), want, fields[0])


def tables(dsadb, cli):
    root = tempfile.mkdtemp()
    path = os.path.join(root, "db")
    db = dsadb.connect(live=path)
    for s in SESSION:
        db.execute(s)
    db.execute("CREATE TABLE ivt (id INT, d interval, e interval day to second(2), g interval year to month, "
               "a interval[])")
    db.execute("INSERT INTO ivt VALUES (1, '1 day', '1 day 02:00', '1 year 2 months', ARRAY[interval '1 day', "
               "'-2 hours 3 mins']), (2, '30 days', '25 hours', '14 months', '{}'), (3, '1 mon', '-1 hour', "
               "'-1 year', NULL), (4, '24 hours', '1 day 00:00:00.555', '0 months', NULL), (5, NULL, NULL, NULL, "
               "NULL), (6, '-1 year 2 mons 3 days -04:05:06.789', '00:00:01.5', '1-2', NULL), (7, "
               "'-178956970 years -8 mons -2147483648 days -2562047788:00:54.775807', NULL, NULL, NULL), (8, "
               "'178956970 years 7 mons 2147483647 days 2562047788:00:54.775807', NULL, NULL, NULL)")
    rows = "SELECT id, d::text, e::text, g::text, a::text FROM ivt ORDER BY id"
    want = [(1, "1 day", "1 day 02:00:00", "1 year 2 mons", '{"1 day",-01:57:00}'),
            (2, "30 days", "25:00:00", "1 year 2 mons", "{}"), (3, "1 mon", "-01:00:00", "-1 years", None),
            (4, "24:00:00", "1 day 00:00:00.56", "00:00:00", None), (5, None, None, None, None),
            (6, "-10 mons +3 days -04:05:06.789", "00:00:01.5", "1 year 2 mons", None),
            (7, "-178956970 years -8 mons -2147483648 days -2562047788:00:54.775807", None, None, None),
            (8, "178956970 years 7 mons 2147483647 days 2562047788:00:54.775807", None, None, None)]
    check(db.execute(rows), want, "the rows")
    # Equal intervals ('1 day' and '24:00:00', '30 days' and '1 mon') group,
    # join and count as one; ordered by their length, ties by row here.
    check(db.execute("SELECT id FROM ivt WHERE id < 7 ORDER BY d NULLS LAST, id"), [(6,), (1,), (4,), (2,), (3,), (5,)],
          "ORDER BY")
    check(db.execute("SELECT count(*), count(DISTINCT d) FROM ivt WHERE id < 7"), [(6, 3)], "DISTINCT")
    check(db.execute("SELECT min(id), count(*) FROM ivt WHERE id < 7 GROUP BY d ORDER BY min(id)"),
          [(1, 2), (2, 2), (5, 1), (6, 1)], "GROUP BY")
    check(db.execute("SELECT a.id, b.id FROM ivt a JOIN ivt b ON a.d = b.d AND a.id < b.id ORDER BY 1"),
          [(1, 4), (2, 3)], "a join on intervals")
    check(db.execute("SELECT sum(d)::text, avg(d)::text, min(d)::text, max(d)::text FROM ivt WHERE id < 7"),
          [("-9 mons +34 days 19:54:53.211", "-1 mons -18 days +23:10:58.6422", "-10 mons +3 days -04:05:06.789",
            "1 mon")], "SUM, AVG, MIN and MAX (of equal ones the later, as PostgreSQL's)")
    check(db.execute("SELECT id, sum(d) OVER (ORDER BY id)::text FROM ivt WHERE id < 5 ORDER BY id"),
          [(1, "1 day"), (2, "31 days"), (3, "1 mon 31 days"), (4, "1 mon 31 days 24:00:00")], "a window SUM")
    db.execute("CREATE INDEX ivt_d ON ivt (d)")
    check(db.execute("SELECT id FROM ivt WHERE d = '24 hours' ORDER BY id"), [(1,), (4,)], "the index")
    check(db.execute("SELECT id FROM ivt WHERE d >= '1 day' AND d < '1 mon' ORDER BY id"), [(1,), (4,)],
          "a range")
    db.execute("UPDATE ivt SET d = d + interval '1 hour' WHERE id = 1")
    db.execute("DELETE FROM ivt WHERE d < interval '0 seconds' AND id = 6")
    want[0] = (1, "1 day 01:00:00") + want[0][2:]
    del want[5]
    check(db.execute(rows), want, "after UPDATE and DELETE")
    db.close()
    db = dsadb.connect(live=path)
    check(db.execute(rows), want, "reopened")
    db.execute("CHECKPOINT")
    db.close()
    db = dsadb.connect(live=path)
    check(db.execute(rows), want, "reopened after a checkpoint (interval_model standard)")
    check(db.execute("SELECT pg_typeof(d)::text FROM ivt WHERE id = 1"), [("interval",)], "its type")
    db.close()
    dump = subprocess.run([cli, "--database", path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(dump.returncode, 0, ("dump", dump.stderr))
    check("pg_catalog.interval" in dump.stdout, True, "the dump names the type")
    copy = os.path.join(root, "copy")
    restore = subprocess.run([cli, "--database", copy], input=dump.stdout, capture_output=True, text=True)
    check(restore.returncode, 0, ("restore", restore.stderr))
    db = dsadb.connect(live=copy)
    check(db.execute(rows), want, "restored under interval_model standard")
    db.close()


def models(dsadb):
    db = dsadb.connect()
    check(db.execute("SHOW interval_model"), [("standard",)], "a library's default")
    # Standard: SQL's classes; INTERVAL '1 month' has no day-time reading.
    check(db.execute("SELECT CAST(INTERVAL '1 day 2 hours' AS TEXT)"), [("1 02:00:00",)], "standard's text")
    try:
        db.execute("SELECT INTERVAL '1 month 2 days'")
        raise AssertionError("standard read a month and days")
    except dsadb.Error:
        CHECKS[0] += 1
    check(db.execute("SELECT CAST(CAST('1 month 2 days' AS pg_catalog.interval) AS TEXT)"), [("1 mon 2 days",)],
          "pg_catalog.interval under standard")
    db.execute("SET interval_model = postgresql")
    check(db.execute("SELECT CAST(INTERVAL '1 day 2 hours' AS TEXT)"), [("1 day 02:00:00",)], "postgresql's")
    db.execute("CREATE TABLE m (d INTERVAL)")
    db.execute("SET interval_model = standard")
    db.execute("INSERT INTO m VALUES (CAST('1 mon' AS pg_catalog.interval))")
    check(db.execute("SELECT CAST(d AS TEXT), CAST(d * 2 AS TEXT) FROM m"), [("1 mon", "2 mons")],
          "a column keeps its type under either model")
    check(db.execute("SHOW CREATE TABLE m")[0][1].count("pg_catalog.interval"), 1, "SHOW CREATE TABLE")


def server(cli):
    try:
        import psycopg
    except ImportError:
        print("pg intervals: psycopg missing, the server's part not run")
        return
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    with tempfile.TemporaryDirectory() as root:
        proc = subprocess.Popen([cli, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
                                 "--port", str(port), "--no-socket"], stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(400):
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                    break
                except OSError:
                    time.sleep(0.05)
            with psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % port, autocommit=True) as c:
                check(c.execute("SHOW interval_model").fetchone(), ("postgresql",), "a server's model")
                check(c.execute("SELECT interval '1 year 2 mons 3 days 04:05:06.5'::text").fetchone(),
                      ("1 year 2 mons 3 days 04:05:06.5",), "text")
                cur = c.cursor(binary=True)
                got = cur.execute("SELECT interval '3 days 04:05:06.5', interval '-1 day +02:00'").fetchone()
                check(got, (datetime.timedelta(days=3, seconds=14706, microseconds=500000),
                            datetime.timedelta(days=-1, hours=2)), "binary results")
                got = cur.execute("SELECT %s::text", [datetime.timedelta(days=2, seconds=5, microseconds=7)])
                check(got.fetchone(), ("2 days 00:00:05.000007",), "a binary parameter")
                got = c.execute("SELECT %s::interval::text", ["1 mon 2 days"]).fetchone()
                check(got, ("1 mon 2 days",), "a text parameter")
                c.execute("CREATE TABLE w (d interval)")
                c.execute("INSERT INTO w VALUES (%s), (%s)", [datetime.timedelta(hours=25), "1 mon"])
                check(c.execute("SELECT string_agg(d::text, ',' ORDER BY d) FROM w").fetchone(),
                      ("1 day 01:00:00,1 mon",), "parameters stored (a timedelta has its days apart)")
        finally:
            proc.terminate()
            proc.communicate(timeout=60)


def main():
    dsadb = load(os.path.abspath(sys.argv[1]))
    cli = os.path.abspath(sys.argv[2])
    corpus(dsadb)
    tables(dsadb, cli)
    models(dsadb)
    server(cli)
    print("pg intervals: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
