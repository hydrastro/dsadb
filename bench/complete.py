#!/usr/bin/env python3
"""The complete DSADB benchmark: every workload against every engine in one run.

One invocation loads the same seeded data set into each available engine and
measures, with verified results:

  load         bulk loading of every table
  key          point reads, misses, IN lists, key ranges, keyset pages, key joins
  scan         full scans, filters, LIKE, CASE and arithmetic
  group        GROUP BY over few, many and composite keys, HAVING, derived groups
  distinct     DISTINCT and COUNT(DISTINCT)
  sort         top-N, OFFSET pages, text and full sorts
  join         aggregated, three-way, outer, self, hash and cross joins
  subquery     EXISTS, NOT EXISTS, IN, correlated scalars, derived tables, CTEs,
               recursive CTEs
  window       ROW_NUMBER, RANK, LAG, framed and partitioned window aggregates
  set          UNION, UNION ALL, INTERSECT, EXCEPT
  string       concatenation, UPPER, SUBSTR, COALESCE/NULLIF
  write        autocommit inserts, key and range updates, delete/reinsert,
               upserts, MERGE, 100-row transactions (in each engine's default
               mode: memory for the embedded engines)
  durable      single-row and 100-row commits on durable storage: a DSADB live
               directory, SQLite WAL with synchronous=FULL, PostgreSQL and
               MariaDB InnoDB tables
  concurrency  reader processes sharing a file-backed store or a server
  open         opening a stored database and answering a first query
  native       the C harness (bench/embedded.c) when its binaries are present

Engines: dsadb (in memory), dsadb-paged (a snapshot reader), sqlite (in memory),
sqlite-file (a read-only file), postgres and mariadb (when PG_DSN and
MARIADB_DEFAULTS point at servers; `nix run .#benchmark-complete` starts private
ones). Missing engines are reported as skips. Use --require-servers for a
release comparison that requires both servers and fails on errors or mismatches.

The run writes results.jsonl, summary.csv, summary.md and a self-contained
report.html under --output (default bench/results/<UTC time>-complete) and
prints the summary.
"""
import argparse
import csv
import datetime
import decimal
import html
import importlib.util
import json
import math
import multiprocessing as mp
import os
from pathlib import Path
import platform
import random
import shutil
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import time

clock = time.perf_counter_ns
ALL_ENGINES = ("dsadb", "dsadb-paged", "sqlite", "sqlite-file", "postgres", "mariadb")
SECTIONS = ("load", "key", "scan", "group", "distinct", "sort", "join", "subquery", "window", "set", "string",
            "text", "write", "durable", "concurrency", "open", "native")
READ_SECTIONS = ("key", "scan", "group", "distinct", "sort", "join", "subquery", "window", "set", "string",
                 "text")
COLORS = {"dsadb": "#2b6cb0", "dsadb-paged": "#63b3ed", "sqlite": "#2f855a", "sqlite-file": "#9ae6b4",
          "postgres": "#805ad5", "mariadb": "#c05621", "dsadb-live": "#2b6cb0", "sqlite-wal": "#2f855a"}


# ---------------------------------------------------------------- engines

def load_dsadb(path=None):
    """The compiled dsadb module: from a path, or importable."""
    if path:
        spec = importlib.util.spec_from_file_location("dsadb", path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    try:
        import dsadb
        return dsadb
    except ImportError:
        here = Path(__file__).resolve().parents[1] / "build" / "python"
        found = sorted(here.glob("dsadb*.so"))
        return load_dsadb(found[0]) if found else None


class Timeout(Exception):
    pass


class Engine:
    """execute(sql, params) returns the rows as a list of tuples."""
    family = name = ""
    readonly = False
    storage = ""

    def set_timeout(self, seconds):
        pass

    @staticmethod
    def timed_out(error):
        return False

    def begin(self):
        self.execute("BEGIN")

    def commit(self):
        self.execute("COMMIT")

    def executemany(self, sql, rows):
        for row in rows:
            self.execute(sql, row)

    def close(self):
        pass


class Dsadb(Engine):
    family = "dsadb"

    def __init__(self, module, name="dsadb", storage="memory", **options):
        self.name, self.storage = name, storage
        self.readonly = "snapshot" in options or options.get("reader")
        self.db = module.connect(**options)
        self.version = module.version
        self.module = module

    def execute(self, sql, params=()):
        return self.db.execute(sql, params)

    def executemany(self, sql, rows):
        self.db.executemany(sql, rows)

    def set_timeout(self, seconds):
        if hasattr(type(self.db), "timeout"):
            self.db.timeout = seconds

    @staticmethod
    def timed_out(error):
        return getattr(error, "sqlstate", "") == "57014"

    def save(self, path):
        self.db.save(os.fspath(path))

    def save_indexed(self, path):
        self.db.save_indexed(os.fspath(path))

    def close(self):
        self.db.close()


class Sqlite(Engine):
    family = "sqlite"

    def __init__(self, path=":memory:", name="sqlite", storage="memory", readonly=False, durable=False):
        self.name, self.storage, self.readonly = name, storage, readonly
        target = Path(path).resolve().as_uri() + "?mode=ro" if readonly else path
        self.conn = sqlite3.connect(target, uri=readonly, isolation_level=None, check_same_thread=False,
                                    cached_statements=512, timeout=60)
        if durable:
            self.conn.execute("PRAGMA journal_mode=WAL")
            self.conn.execute("PRAGMA synchronous=FULL")
        self.version = sqlite3.sqlite_version

    def set_timeout(self, seconds):
        """A progress handler interrupts a statement running past its deadline."""
        if not seconds:
            self.conn.set_progress_handler(None, 0)
            self.limit = None
            return
        self.limit = int(seconds * 1e9)
        self.deadline = 0
        self.conn.set_progress_handler(lambda: clock() > self.deadline, 20000)

    limit = None

    def execute(self, sql, params=()):
        if self.limit:
            self.deadline = clock() + self.limit
        return self.conn.execute(sql, params).fetchall()

    def executemany(self, sql, rows):
        if self.limit:
            self.deadline = clock() + self.limit
        self.conn.executemany(sql, rows)

    @staticmethod
    def timed_out(error):
        return isinstance(error, sqlite3.OperationalError) and "interrupt" in str(error)

    def backup(self, path):
        target = sqlite3.connect(path)
        self.conn.backup(target)
        target.close()

    def close(self):
        self.conn.close()


def server_sql(sql, params):
    """Servers take %s placeholders; a literal % then doubles."""
    return sql.replace("%", "%%").replace("?", "%s") if params else sql


class Postgres(Engine):
    family = name = "postgres"
    storage = "server"

    def __init__(self, dsn):
        import psycopg
        self.conn = psycopg.connect(dsn, autocommit=True)
        self.cursor = self.conn.cursor()
        self.version = self.execute("SHOW server_version")[0][0]
        self.major = int(str(self.version).split(".")[0])

    def set_timeout(self, seconds):
        self.execute("SET statement_timeout = %d" % int((seconds or 0) * 1000))

    @staticmethod
    def timed_out(error):
        return getattr(error, "sqlstate", "") == "57014"

    def execute(self, sql, params=()):
        self.cursor.execute(server_sql(sql, params), params or None, prepare=bool(params))
        return list(self.cursor.fetchall()) if self.cursor.description else []

    def executemany(self, sql, rows):
        self.cursor.executemany(server_sql(sql, True), rows)

    def copy(self, table, rows):
        with self.cursor.copy("COPY %s FROM STDIN" % table) as copy:
            for row in rows:
                copy.write_row(row)

    def close(self):
        self.cursor.close()
        self.conn.close()


class Mariadb(Engine):
    family = name = "mariadb"
    storage = "server"

    def __init__(self, defaults):
        import pymysql
        self.conn = pymysql.connect(read_default_file=defaults, autocommit=True)
        self.cursor = self.conn.cursor()
        # ANSI: || concatenates and identifiers quote with ", as in the others.
        self.execute("SET SESSION sql_mode = 'ANSI'")
        version = self.execute("SELECT VERSION()")[0][0]
        self.version = version.decode() if isinstance(version, bytes) else version

    def set_timeout(self, seconds):
        self.execute("SET SESSION max_statement_time = %g" % (seconds or 0))

    @staticmethod
    def timed_out(error):
        return bool(getattr(error, "args", None)) and error.args[0] == 1969

    def execute(self, sql, params=()):
        self.cursor.execute(server_sql(sql, params), params or None)
        return list(self.cursor.fetchall()) if self.cursor.description else []

    def executemany(self, sql, rows):
        self.cursor.executemany(server_sql(sql, True), rows)

    def close(self):
        self.cursor.close()
        self.conn.close()


# ---------------------------------------------------------------- data

def text_vocabulary():
    """Pseudo-words that every engine's text search indexes alike: four or
    six lowercase letters, none a stop word of InnoDB's list, and searched
    without stemming (PostgreSQL's 'simple' configuration, FTS5's
    unicode61 tokenizer, InnoDB's FULLTEXT parser)."""
    rng = random.Random(20261213)
    stop = {"about", "from", "that", "this", "what", "when", "where", "will", "with"}
    words, seen = [], set()
    while len(words) < 400:
        word = "".join(rng.choice("bcdfghjklmnprstvz") + rng.choice("aeiou") for _ in range(rng.randint(2, 3)))
        if word not in seen and word not in stop:
            seen.add(word)
            words.append(word)
    return words


TEXT_WORDS = text_vocabulary()


class Data:
    """The seeded data set of one scale. Sums of val stay within 32 bits."""

    def __init__(self, n, seed):
        rng = random.Random(seed * 1000003 + n)
        perm = list(range(n))
        rng.shuffle(perm)
        self.n = n
        self.v = max(10, min(n, 400_000_000 // n))
        self.items = [(i, p % 100, p % self.v, "n%04d" % (p * 7919 % 1000), "c%d" % (p // 100 % 10))
                      for i, p in enumerate(perm)]
        self.groups = [(g, "g%02d" % g, g * 37 % 100) for g in range(100)]
        self.orders = [(i, rng.randrange(n), 1 + i % 5, i % 365) for i in range(n)]
        self.nodes = 2047
        self.node_rows = [(k,) for k in range(self.nodes)]
        self.edges = [(k, c) for k in range(self.nodes) for c in (2 * k + 1, 2 * k + 2) if c < self.nodes]
        self.write_rows = min(n, 20_000)
        # Even ids: the writes insert odd ones, at random places among them.
        self.wtab = [(2 * i, 0, "w%d" % i) for i in range(self.write_rows)]
        # Documents of 8 to 30 words, the words Zipf-distributed, drawn
        # apart so the other tables stay as before.
        text_rng = random.Random(seed * 7919 + n)
        weights = [1.0 / (k + 1) for k in range(len(TEXT_WORDS))]
        self.docs = [(i, " ".join(text_rng.choices(TEXT_WORDS, weights, k=text_rng.randint(8, 30))))
                     for i in range(min(n, 20_000))]


TABLES = (
    ("cb_items", "id INTEGER PRIMARY KEY, grp INTEGER NOT NULL, val INTEGER NOT NULL, "
                 "name VARCHAR(8) NOT NULL, cat VARCHAR(4) NOT NULL", "items"),
    ("cb_groups", "g INTEGER PRIMARY KEY, label VARCHAR(4) NOT NULL, weight INTEGER NOT NULL", "groups"),
    ("cb_orders", "id INTEGER PRIMARY KEY, item INTEGER NOT NULL, qty INTEGER NOT NULL, day INTEGER NOT NULL",
     "orders"),
    ("cb_nodes", "n INTEGER PRIMARY KEY", "node_rows"),
    ("cb_edges", "src INTEGER NOT NULL, dst INTEGER NOT NULL", "edges"),
    ("cb_wtab", "id INTEGER PRIMARY KEY, a INTEGER NOT NULL, b VARCHAR(16) NOT NULL", "wtab"),
    ("cb_docs", "id INTEGER PRIMARY KEY, body VARCHAR(400) NOT NULL", "docs"),
)


def drop_tables(engine, names):
    for name in names:
        try:
            engine.execute("DROP TABLE IF EXISTS %s" % name)
        except Exception:
            pass


def load(engine, data):
    """Create and fill every table; return seconds per table."""
    times = {}
    suffix = " ENGINE=InnoDB" if engine.family == "mariadb" else ""
    if engine.storage == "server":
        drop_tables(engine, [t[0] for t in TABLES] + ["cb_durable"])
    for table, columns, attribute in TABLES:
        rows = getattr(data, attribute)
        start = clock()
        engine.execute("CREATE TABLE %s (%s)%s" % (table, columns, suffix))
        marks = ", ".join("?" * len(rows[0]))
        if engine.family == "postgres":
            engine.copy(table, rows)
        else:
            engine.begin()
            for first in range(0, len(rows), 5000):
                engine.executemany("INSERT INTO %s VALUES (%s)" % (table, marks), rows[first:first + 5000])
            engine.commit()
        times[table] = (clock() - start) / 1e9
    # Each engine's text search index over the documents.
    start = clock()
    if engine.family == "sqlite":
        engine.execute("CREATE VIRTUAL TABLE cb_docs_fts USING fts5(body, content='cb_docs', content_rowid='id', "
                       "tokenize='unicode61')")
        engine.execute("INSERT INTO cb_docs_fts(cb_docs_fts) VALUES ('rebuild')")
    elif engine.family == "mariadb":
        engine.execute("ALTER TABLE cb_docs ADD FULLTEXT INDEX cb_docs_ft (body)")
    else:
        engine.execute("CREATE INDEX cb_docs_fts ON cb_docs USING GIN (to_tsvector('simple', body))")
    times["cb_docs_fts"] = (clock() - start) / 1e9
    if engine.family == "postgres":
        engine.execute("ANALYZE")
    elif engine.family == "mariadb":
        engine.execute("ANALYZE TABLE " + ", ".join(t[0] for t in TABLES))
    elif engine.family == "sqlite":
        engine.execute("ANALYZE")
    return times


# ---------------------------------------------------------------- cases

class Case:
    def __init__(self, section, name, sql, params=None, heavy=False, families=None, note=""):
        self.section, self.name, self.sql = section, name, sql
        self.params = params or (lambda rng, d: ())
        self.heavy = heavy                 # returns a result proportional to the data
        self.families = families           # None: every engine
        self.note = note

    def text(self, engine):
        sql = self.sql
        return sql.get(engine.family, sql.get("*")) if isinstance(sql, dict) else sql


def r_id(rng, d):
    return rng.randrange(d.n)


READ_CASES = [
    # key access
    Case("key", "point", "SELECT val FROM cb_items WHERE id = ?", lambda r, d: (r_id(r, d),)),
    Case("key", "point_miss", "SELECT val FROM cb_items WHERE id = ?", lambda r, d: (d.n + r_id(r, d),)),
    Case("key", "point_row", "SELECT id, grp, val, name, cat FROM cb_items WHERE id = ?", lambda r, d: (r_id(r, d),)),
    Case("key", "in_list_10", "SELECT SUM(val) FROM cb_items WHERE id IN (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
         lambda r, d: tuple(r_id(r, d) for _ in range(10))),
    Case("key", "range_count_64", "SELECT COUNT(*) FROM cb_items WHERE id BETWEEN ? AND ?",
         lambda r, d: (lambda a: (a, a + 63))(r_id(r, d))),
    Case("key", "range_rows_100", "SELECT id, val FROM cb_items WHERE id BETWEEN ? AND ? ORDER BY id",
         lambda r, d: (lambda a: (a, a + 99))(r_id(r, d))),
    Case("key", "keyset_page_20", "SELECT id, name FROM cb_items WHERE id > ? ORDER BY id LIMIT 20",
         lambda r, d: (r_id(r, d),)),
    Case("key", "pk_join", "SELECT g.label FROM cb_items i JOIN cb_groups g ON g.g = i.grp WHERE i.id = ?",
         lambda r, d: (r_id(r, d),)),
    # scans and filters
    Case("scan", "count_all", "SELECT COUNT(*) FROM cb_items"),
    Case("scan", "sum_all", "SELECT SUM(val) FROM cb_items"),
    Case("scan", "filter_1pct", "SELECT COUNT(*) FROM cb_items WHERE val < ?", lambda r, d: (max(1, d.v // 100),)),
    Case("scan", "filter_half", "SELECT COUNT(*) FROM cb_items WHERE val % 2 = ?", lambda r, d: (r.randrange(2),)),
    Case("scan", "filter_and_or", "SELECT COUNT(*) FROM cb_items WHERE (grp = ? AND val > ?) OR cat = ?",
         lambda r, d: (r.randrange(100), r.randrange(d.v), "c%d" % r.randrange(10))),
    Case("scan", "min_max", "SELECT MIN(val), MAX(val), COUNT(*) FROM cb_items WHERE grp < ?",
         lambda r, d: (r.randrange(1, 100),)),
    Case("scan", "text_equal", "SELECT COUNT(*) FROM cb_items WHERE name = ?",
         lambda r, d: ("n%04d" % r.randrange(1000),)),
    Case("scan", "like_prefix", "SELECT COUNT(*) FROM cb_items WHERE name LIKE 'n01%'"),
    Case("scan", "like_infix", "SELECT COUNT(*) FROM cb_items WHERE name LIKE '%42%'"),
    Case("scan", "case_expr", "SELECT SUM(CASE WHEN val % 3 = 0 THEN 1 WHEN val % 3 = 1 THEN 2 ELSE 3 END) "
                              "FROM cb_items"),
    Case("scan", "arithmetic", "SELECT SUM(val * 3 + grp - 7) FROM cb_items WHERE val % 5 = 0"),
    # grouping
    Case("group", "group_100", "SELECT grp, COUNT(*), SUM(val) FROM cb_items GROUP BY grp"),
    Case("group", "group_text_10", "SELECT cat, COUNT(*), MAX(val) FROM cb_items GROUP BY cat"),
    Case("group", "group_text_1000", "SELECT name, COUNT(*) FROM cb_items GROUP BY name"),
    Case("group", "group_two_keys", "SELECT grp, cat, COUNT(*) FROM cb_items GROUP BY grp, cat"),
    Case("group", "group_many", "SELECT COUNT(*), SUM(c) FROM (SELECT val, COUNT(*) AS c FROM cb_items "
                                "GROUP BY val) AS q"),
    Case("group", "group_having", "SELECT grp, SUM(val) FROM cb_items GROUP BY grp HAVING SUM(val) > ?",
         lambda r, d: (d.n * d.v // 200 + r.randrange(max(1, d.n * d.v // 2000)),)),
    Case("group", "group_expr", "SELECT val % 7, COUNT(*), SUM(grp) FROM cb_items GROUP BY val % 7"),
    Case("group", "group_where", "SELECT cat, SUM(val) FROM cb_items WHERE grp < ? GROUP BY cat",
         lambda r, d: (r.randrange(1, 100),)),
    # distinct
    Case("distinct", "distinct_10", "SELECT DISTINCT cat FROM cb_items"),
    Case("distinct", "distinct_1000", "SELECT DISTINCT grp, cat FROM cb_items"),
    Case("distinct", "distinct_count_rows", "SELECT COUNT(*) FROM (SELECT DISTINCT name, grp FROM cb_items) AS q"),
    Case("distinct", "count_distinct", "SELECT COUNT(DISTINCT name) FROM cb_items"),
    # sorting
    Case("sort", "top_10", "SELECT id FROM cb_items ORDER BY val DESC, id LIMIT 10"),
    Case("sort", "top_10_offset", "SELECT id FROM cb_items ORDER BY val, id LIMIT 10 OFFSET ?",
         lambda r, d: (r.randrange(min(1000, d.n)),)),
    Case("sort", "top_5_where", "SELECT id FROM cb_items WHERE grp = ? ORDER BY val, id LIMIT 5",
         lambda r, d: (r.randrange(100),)),
    Case("sort", "top_10_text", "SELECT id FROM cb_items ORDER BY name DESC, id LIMIT 10"),
    Case("sort", "deep_page", "SELECT id FROM cb_items ORDER BY val, id LIMIT 10 OFFSET ?",
         lambda r, d: (d.n // 2 + r.randrange(10),)),
    Case("sort", "sort_full_int", "SELECT id, val FROM cb_items ORDER BY val, id", heavy=True),
    Case("sort", "sort_full_text", "SELECT name, id FROM cb_items ORDER BY name, id", heavy=True),
    # joins
    Case("join", "join_group_agg", "SELECT g.label, COUNT(*), SUM(i.val) FROM cb_items i JOIN cb_groups g "
                                   "ON g.g = i.grp WHERE g.weight < ? GROUP BY g.label",
         lambda r, d: (r.randrange(1, 100),)),
    Case("join", "join_orders_day", "SELECT SUM(o.qty * i.val) FROM cb_orders o JOIN cb_items i ON i.id = o.item "
                                    "WHERE o.day = ?", lambda r, d: (r.randrange(365),)),
    Case("join", "join_three_way", "SELECT g.label, SUM(o.qty) FROM cb_orders o JOIN cb_items i ON i.id = o.item "
                                   "JOIN cb_groups g ON g.g = i.grp WHERE o.day BETWEEN ? AND ? GROUP BY g.label",
         lambda r, d: (lambda a: (a, a + 6))(r.randrange(358))),
    Case("join", "left_join", "SELECT COUNT(*), COUNT(o.id) FROM cb_items i LEFT JOIN cb_orders o "
                              "ON o.item = i.id WHERE i.grp = ?", lambda r, d: (r.randrange(100),)),
    Case("join", "self_join", "SELECT COUNT(*) FROM cb_items a JOIN cb_items b ON b.id = a.val WHERE a.grp = ?",
         lambda r, d: (r.randrange(100),)),
    Case("join", "hash_join", "SELECT COUNT(*) FROM cb_orders o JOIN cb_groups g ON g.weight = o.qty * 10"),
    Case("join", "nonkey_join", "SELECT COUNT(*) FROM cb_items i JOIN cb_orders o ON o.day = i.val "
                                "WHERE i.grp = ?", lambda r, d: (r.randrange(100),)),
    Case("join", "cross_filtered", "SELECT COUNT(*) FROM cb_groups a CROSS JOIN cb_groups b "
                                   "WHERE a.weight + b.weight = ?", lambda r, d: (r.randrange(200),)),
    Case("join", "implicit_join", "SELECT g.label, SUM(o.qty) FROM cb_orders o, cb_items i, cb_groups g "
                                  "WHERE i.id = o.item AND g.g = i.grp AND o.day = ? GROUP BY g.label",
         lambda r, d: (r.randrange(365),)),
    # subqueries and CTEs
    Case("subquery", "exists", "SELECT COUNT(*) FROM cb_groups g WHERE EXISTS "
                               "(SELECT 1 FROM cb_items i WHERE i.grp = g.g AND i.val < ?)",
         lambda r, d: (r.randrange(max(1, d.v // 50)),)),
    Case("subquery", "not_exists", "SELECT COUNT(*) FROM cb_items i WHERE i.grp = ? AND NOT EXISTS "
                                   "(SELECT 1 FROM cb_orders o WHERE o.item = i.id)", lambda r, d: (r.randrange(100),)),
    Case("subquery", "in_subquery", "SELECT COUNT(*) FROM cb_items WHERE grp IN "
                                    "(SELECT g FROM cb_groups WHERE weight > ?)", lambda r, d: (r.randrange(100),)),
    Case("subquery", "scalar_correlated", "SELECT g.g, (SELECT COUNT(*) FROM cb_items i WHERE i.grp = g.g) "
                                          "FROM cb_groups g WHERE g.g < ?", lambda r, d: (r.randrange(1, 11),)),
    Case("subquery", "correlated_repeat", "SELECT COUNT(*) FROM cb_items i WHERE i.id < 300 AND i.val = "
                                          "(SELECT MAX(j.val) FROM cb_items j WHERE j.grp = i.grp AND j.cat = ?)",
         lambda r, d: ("c%d" % r.randrange(10),)),
    Case("subquery", "exists_two_keys", "SELECT COUNT(*) FROM cb_orders o WHERE o.day = ? AND EXISTS "
                                        "(SELECT 1 FROM cb_items i WHERE i.id = o.item AND i.grp = o.qty)",
         lambda r, d: (r.randrange(365),)),
    Case("subquery", "derived_table", "SELECT COUNT(*), SUM(c) FROM (SELECT grp, COUNT(*) AS c FROM cb_items "
                                      "GROUP BY grp) AS q WHERE c > ?", lambda r, d: (d.n // 100 - r.randrange(5),)),
    Case("subquery", "cte", "WITH big AS (SELECT grp, SUM(val) AS s FROM cb_items GROUP BY grp) "
                            "SELECT COUNT(*) FROM big WHERE s > ?", lambda r, d: (d.n * d.v // 200,)),
    Case("subquery", "recursive_1000", "WITH RECURSIVE r (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r "
                                       "WHERE n < 1000) SELECT SUM(n) FROM r"),
    Case("subquery", "recursive_tree", "WITH RECURSIVE reach (n) AS (SELECT n FROM cb_nodes WHERE n = ? UNION "
                                       "SELECT e.dst FROM cb_edges e JOIN reach r ON e.src = r.n) "
                                       "SELECT COUNT(*) FROM reach", lambda r, d: (r.randrange(64),)),
    # windows
    Case("window", "row_number_top3", "SELECT COUNT(*) FROM (SELECT ROW_NUMBER() OVER (PARTITION BY grp "
                                      "ORDER BY val, id) AS rn FROM cb_items) AS q WHERE rn <= 3"),
    Case("window", "running_sum", "SELECT MAX(s) FROM (SELECT SUM(val) OVER (ORDER BY id ROWS BETWEEN 9 "
                                  "PRECEDING AND CURRENT ROW) AS s FROM cb_items WHERE grp = ?) AS q",
         lambda r, d: (r.randrange(100),)),
    Case("window", "lag", "SELECT COUNT(*) FROM (SELECT val - LAG(val) OVER (ORDER BY id) AS d FROM cb_items) "
                          "AS q WHERE d > 0"),
    Case("window", "rank_partition", "SELECT COUNT(*) FROM (SELECT RANK() OVER (PARTITION BY cat ORDER BY val) "
                                     "AS r FROM cb_items) AS q WHERE r = 1"),
    Case("window", "partition_count", "SELECT COUNT(*) FROM (SELECT grp, COUNT(*) OVER (PARTITION BY grp) AS c "
                                      "FROM cb_items) AS q WHERE c > ?", lambda r, d: (d.n // 100,)),
    # set operations
    Case("set", "union", "SELECT grp FROM cb_items WHERE val < ? UNION SELECT g FROM cb_groups WHERE weight < ?",
         lambda r, d: (r.randrange(max(1, d.v // 20)), r.randrange(100))),
    Case("set", "union_all", "SELECT COUNT(*) FROM (SELECT id FROM cb_items WHERE grp = ? UNION ALL "
                             "SELECT id FROM cb_items WHERE cat = ?) AS q",
         lambda r, d: (r.randrange(100), "c%d" % r.randrange(10))),
    Case("set", "intersect", "SELECT name FROM cb_items WHERE grp = ? INTERSECT SELECT name FROM cb_items "
                             "WHERE grp = ?", lambda r, d: (r.randrange(100), r.randrange(100))),
    Case("set", "except", "SELECT name FROM cb_items WHERE grp = ? EXCEPT SELECT name FROM cb_items WHERE cat = ?",
         lambda r, d: (r.randrange(100), "c%d" % r.randrange(10))),
    # strings and expressions
    Case("string", "concat_distinct", "SELECT COUNT(DISTINCT cat || name) FROM cb_items WHERE grp < ?",
         lambda r, d: (r.randrange(1, 100),)),
    Case("string", "upper_equal", "SELECT COUNT(*) FROM cb_items WHERE UPPER(name) = ?",
         lambda r, d: ("N%04d" % r.randrange(1000),)),
    Case("string", "substr_equal", "SELECT COUNT(*) FROM cb_items WHERE SUBSTR(name, 2, 2) = ?",
         lambda r, d: ("%02d" % r.randrange(100),)),
    Case("string", "coalesce_nullif", "SELECT SUM(COALESCE(NULLIF(val % 10, 0), 100)) FROM cb_items"),
]


def text_case(name, tsquery, fts5, boolean, ids=False):
    """A text search, written for each engine: a tsquery over an index of
    to_tsvector('simple', body), FTS5's MATCH, InnoDB's boolean MATCH."""
    if ids:
        sql = {"sqlite": "SELECT rowid FROM cb_docs_fts WHERE cb_docs_fts MATCH '%s' ORDER BY rowid LIMIT 20" % fts5,
               "mariadb": "SELECT id FROM cb_docs WHERE MATCH(body) AGAINST ('%s' IN BOOLEAN MODE) "
                          "ORDER BY id LIMIT 20" % boolean,
               "*": "SELECT id FROM cb_docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', '%s') "
                    "ORDER BY id LIMIT 20" % tsquery}
    else:
        sql = {"sqlite": "SELECT COUNT(*) FROM cb_docs_fts WHERE cb_docs_fts MATCH '%s'" % fts5,
               "mariadb": "SELECT COUNT(*) FROM cb_docs WHERE MATCH(body) AGAINST ('%s' IN BOOLEAN MODE)" % boolean,
               "*": "SELECT COUNT(*) FROM cb_docs WHERE to_tsvector('simple', body) @@ "
                    "to_tsquery('simple', '%s')" % tsquery}
    return Case("text", name, sql)


W = TEXT_WORDS
READ_CASES += [
    text_case("text_rare_word", W[300], W[300], W[300]),
    text_case("text_common_word", W[1], W[1], W[1]),
    text_case("text_and", "%s & %s" % (W[8], W[12]), "%s AND %s" % (W[8], W[12]), "+%s +%s" % (W[8], W[12])),
    text_case("text_or", "%s | %s" % (W[150], W[200]), "%s OR %s" % (W[150], W[200]), "%s %s" % (W[150], W[200])),
    text_case("text_not", "%s & !%s" % (W[5], W[2]), "%s NOT %s" % (W[5], W[2]), "+%s -%s" % (W[5], W[2])),
    text_case("text_phrase", "%s <-> %s" % (W[0], W[1]), '"%s %s"' % (W[0], W[1]), '"%s %s"' % (W[0], W[1])),
    text_case("text_prefix", "%s:*" % W[40][:3], "%s*" % W[40][:3], "%s*" % W[40][:3]),
    text_case("text_first_ids", W[20], W[20], W[20], ids=True),
]


# ---------------------------------------------------------------- measuring

def canonical(value):
    if value is None:
        return None
    if isinstance(value, bool):
        return int(value)
    if isinstance(value, int):
        return value
    if isinstance(value, float):
        return int(value) if value.is_integer() and abs(value) < 2 ** 53 else round(value, 6)
    if isinstance(value, decimal.Decimal):
        return int(value) if value == value.to_integral_value() else round(float(value), 6)
    if isinstance(value, (bytes, bytearray, memoryview)):
        return bytes(value).decode("utf-8", "replace")
    return str(value)


def normalize(rows):
    return sorted((tuple(canonical(v) for v in row) for row in rows), key=repr)


def percentile(sorted_values, fraction):
    if not sorted_values:
        return None
    return sorted_values[max(0, math.ceil(fraction * len(sorted_values)) - 1)]


def stats(latencies_ns, wall_ns=None):
    values = sorted(latencies_ns)
    total = sum(values)
    return {
        "ops": len(values),
        "p50_us": percentile(values, 0.50) / 1000,
        "p95_us": percentile(values, 0.95) / 1000,
        "p99_us": percentile(values, 0.99) / 1000,
        "mean_us": total / len(values) / 1000,
        "ops_per_second": len(values) * 1e9 / (wall_ns or total) if (wall_ns or total) else None,
    }


class Recorder:
    def __init__(self, output, meta):
        self.output = output
        self.records = []
        self.file = open(output / "results.jsonl", "w")
        self.meta = meta

    def add(self, **record):
        record.setdefault("status", "ok")
        self.records.append(record)
        self.file.write(json.dumps(record, default=str) + "\n")
        self.file.flush()

    def close(self):
        self.file.close()


def say(message):
    print(message, file=sys.stderr, flush=True)


def time_case(engine, sql, params_list, budget_s, min_ops, max_ops, keep=3, offset=0):
    """Warm up once, then run until both min_ops and the time budget are met.

    Every operation takes the next parameter set of params_list, drawn at
    random over the whole data set (the same sequence for every engine),
    from offset on: no small set of keys is repeated. Statements slower
    than the budget lower min_ops so that a case costs about 8 budgets at
    most. Returns the latencies and the results of the warm-up and of the
    first keep - 1 timed runs: one per parameter set params_list[offset:
    offset + keep], for verification."""
    execute = engine.execute
    budget = int(budget_s * 1e9)
    start = clock()
    results = [execute(sql, params_list[offset % len(params_list)])]
    warm = clock() - start
    needed = min_ops if warm * min_ops <= 8 * budget else max(1, min(min_ops, 3, 8 * budget // max(1, warm)))
    latencies = []
    deadline = clock() + budget
    i = 0
    while len(latencies) < max_ops:
        params = params_list[(offset + i) % len(params_list)]
        start = clock()
        rows = execute(sql, params)
        latencies.append(clock() - start)
        if 0 < i < keep:
            results.append(rows)
        i += 1
        if len(latencies) >= needed and clock() >= deadline:
            break
    return latencies, results


def run_reads(args, recorder, engines, data, reference):
    for section in READ_SECTIONS:
        if section not in args.sections:
            continue
        say("  %s" % section)
        for case in [c for c in READ_CASES if c.section == section]:
            if case.heavy and data.n > args.max_fetch_rows:
                for engine in engines:
                    recorder.add(section=section, case=case.name, engine=engine.name, rows=data.n,
                                 status="skipped", detail="result larger than --max-fetch-rows")
                continue
            rng = random.Random("%s/%d/%s" % (args.seed, data.n, case.name))
            # A fresh random parameter set for every operation of every
            # round (the same sequence for every engine).
            rounds = max(1, args.rounds)
            per_round = max(1, args.max_ops // rounds) + 1
            params_list = [case.params(rng, data) for _ in range(per_round * rounds)]
            # The reference engine runs first; the first engine to answer
            # sets the expected results the others must match.
            order = engines[:]
            random.Random(case.name).shuffle(order)
            order.sort(key=lambda e: e is not reference)
            expected, source = None, None
            # Each engine runs in rounds, the engines taking turns, so that
            # background work (a server's flushing, another process) falls
            # on every engine alike rather than on one engine's window.
            rounds = max(1, args.rounds)
            budget = args.seconds / rounds
            min_ops = max(1, -(-args.min_ops // rounds))
            max_ops = max(1, args.max_ops // rounds)
            measured = []
            for engine in order:
                record = dict(section=section, case=case.name, engine=engine.name, family=engine.family,
                              storage=engine.storage, rows=data.n, sql=case.text(engine))
                if case.families and engine.family not in case.families:
                    recorder.add(status="unsupported", detail="not offered by this engine", **record)
                    continue
                try:
                    latencies, results = time_case(engine, case.text(engine), params_list, budget,
                                                   min_ops, max_ops)
                except Exception as error:
                    rollback(engine)
                    if engine.timed_out(error):
                        recorder.add(status="timeout", detail="a statement ran over %g s" % args.timeout, **record)
                        say("    timeout %s on %s" % (case.name, engine.name))
                    else:
                        recorder.add(status="error", detail=("%s: %s" % (type(error).__name__, error))[:400],
                                     **record)
                        say("    error %s on %s: %s" % (case.name, engine.name, str(error)[:160]))
                    continue
                results = [normalize(rows) for rows in results]
                if expected is None:
                    expected, source = results, engine.name
                else:
                    differs = [(p, got, want) for p, got, want in zip(params_list, results, expected) if got != want]
                    if differs:
                        p, got, want = differs[0]
                        detail = "result differs from %s for %r: %s vs %s" % (source, p, got[:3], want[:3])
                        recorder.add(status="mismatch", detail=detail[:400], **record)
                        say("    MISMATCH %s on %s: %s" % (case.name, engine.name, detail[:200]))
                        continue
                measured.append([engine, record, latencies])
            for turn in range(1, rounds if measured else 1):
                shift = turn % len(measured)
                for entry in measured[shift:] + measured[:shift]:
                    engine, record, latencies = entry
                    if latencies is None:
                        continue
                    try:
                        latencies.extend(time_case(engine, case.text(engine), params_list, budget,
                                                   min_ops, max_ops, offset=turn * per_round)[0])
                    except Exception as error:
                        rollback(engine)
                        recorder.add(status="error", detail=("%s: %s" % (type(error).__name__, error))[:400],
                                     **record)
                        entry[2] = None
            for engine, record, latencies in measured:
                if latencies is not None:
                    recorder.add(verified_against=source if source != engine.name else None, **record,
                                 **stats(latencies))


def rollback(engine):
    try:
        engine.execute("ROLLBACK")
    except Exception:
        pass


# ---------------------------------------------------------------- writes

def upsert_sql(engine):
    if engine.family == "mariadb":
        return "INSERT INTO cb_wtab VALUES (?, ?, ?) ON DUPLICATE KEY UPDATE a = VALUES(a)"
    return "INSERT INTO cb_wtab VALUES (?, ?, ?) ON CONFLICT (id) DO UPDATE SET a = excluded.a"


MERGE_SQL = ("MERGE INTO cb_wtab t USING (SELECT CAST(? AS INTEGER) AS id, CAST(? AS INTEGER) AS a) AS s "
             "ON t.id = s.id WHEN MATCHED THEN UPDATE SET a = s.a WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.a, 'm')")


def run_writes(args, recorder, engines, data):
    say("  write")
    ops = args.write_ops
    w = data.write_rows
    finals, signatures = {}, {}
    writers = [engine for engine in engines if not engine.readonly]
    rng = random.Random("%s/%d/writes" % (args.seed, data.n))
    # Existing rows have even ids: updates pick them at random; inserts,
    # upserts, MERGE and the transactions take odd ids at random places
    # between them, each once.
    keys = [2 * rng.randrange(w) for _ in range(ops)]
    transactions = max(3 * max(1, args.rounds), ops // 20)
    needed = ops + ops + ops + 100 * transactions
    odd = [2 * k + 1 for k in rng.sample(range(max(w, needed)), needed)]
    fresh, upserted, merged, batches = odd[:ops], odd[ops:2 * ops], odd[2 * ops:3 * ops], odd[3 * ops:]
    reinsert = fresh[:]
    rng.shuffle(reinsert)

    def plans(engine):
        def transaction(i):
            engine.begin()
            engine.executemany("INSERT INTO cb_wtab VALUES (?, ?, ?)",
                               [(batches[i * 100 + k], k, "t") for k in range(100)])
            engine.commit()
        return [
            ("insert_autocommit", lambda i: engine.execute("INSERT INTO cb_wtab VALUES (?, ?, ?)",
                                                          (fresh[i], i, "x%d" % i))),
            ("update_by_key", lambda i: engine.execute("UPDATE cb_wtab SET a = a + 1 WHERE id = ?", (keys[i],))),
            ("update_range_100", lambda i: engine.execute("UPDATE cb_wtab SET a = a + 1 WHERE id BETWEEN ? AND ?",
                                                         (keys[i], keys[i] + 198))),
            ("delete_reinsert", lambda i: (engine.execute("DELETE FROM cb_wtab WHERE id = ?", (reinsert[i],)),
                                           engine.execute("INSERT INTO cb_wtab VALUES (?, ?, ?)",
                                                          (reinsert[i], 7, "y%d" % i)))),
            ("upsert", lambda i: engine.execute(upsert_sql(engine), (keys[i] if i % 2 else upserted[i], i, "u"))),
            ("merge", lambda i: engine.execute(MERGE_SQL, (keys[i] if i % 2 else merged[i], i))),
            ("transaction_100_rows", transaction),
        ]

    steps = {engine.name: plans(engine) for engine in writers}
    statuses = {engine.name: [] for engine in writers}
    rounds = max(1, args.rounds)
    for index, (name, _) in enumerate(steps[writers[0].name] if writers else []):
        count = ops if name != "transaction_100_rows" else transactions
        latencies = {}
        for engine in writers:
            record = dict(section="write", engine=engine.name, family=engine.family, storage=engine.storage,
                          rows=data.n, case=name)
            if name == "merge" and (engine.family in ("sqlite", "mariadb") or
                                    (engine.family == "postgres" and getattr(engine, "major", 0) < 15)):
                recorder.add(status="unsupported", detail="no MERGE statement", **record)
                statuses[engine.name].append("unsupported")
                continue
            statuses[engine.name].append(None)
            latencies[engine.name] = (engine, record, [])
        # The engines take turns, a share of the statements each, so that
        # background work falls on all of them alike.
        active = list(latencies.values())
        for turn in range(rounds):
            first, last = turn * count // rounds, (turn + 1) * count // rounds
            shift = turn % len(active) if active else 0
            for engine, record, times in active[shift:] + active[:shift]:
                if times is None or statuses[engine.name][-1] == "error":
                    continue
                step = steps[engine.name][index][1]
                try:
                    for i in range(first, last):
                        start = clock()
                        step(i)
                        times.append(clock() - start)
                except Exception as error:
                    rollback(engine)
                    statuses[engine.name][-1] = "error"
                    recorder.add(status="error", detail=("%s: %s" % (type(error).__name__, error))[:400], **record)
                    say("    error %s on %s: %s" % (name, engine.name, str(error)[:160]))
        for engine, record, times in active:
            if statuses[engine.name][-1] == "error" or not times:
                continue
            result = stats(times)
            if name == "transaction_100_rows":
                result["rows_per_second"] = result["ops_per_second"] * 100
            recorder.add(**record, **result)
    for engine in writers:
        try:
            finals[engine.name] = normalize(engine.execute("SELECT COUNT(*), SUM(a), SUM(id % 1000) FROM cb_wtab"))
        except Exception as error:
            finals[engine.name] = str(error)
        signatures[engine.name] = tuple(statuses[engine.name])
    # Engines that ran the same statements must end in the same state.
    for name, final in finals.items():
        peers = [other for other in finals if other != name and signatures[other] == signatures[name]]
        if peers and any(finals[other] != final for other in peers) and name < min(peers):
            recorder.add(section="write", case="end_state", engine=name, rows=data.n, status="mismatch",
                         detail="%s vs %s" % (final, {p: finals[p] for p in peers}))
            say("    write end states differ: %s" % finals)
    recorder.add(section="write", case="end_state", engine="all", rows=data.n, status="info", detail=finals)


# ---------------------------------------------------------------- durable

def durable_engines(args, module, root):
    out = []
    if "dsadb" in args.engines and module is not None:
        live = root / "dsadb-live"
        out.append(("dsadb-live", lambda: Dsadb(module, "dsadb-live", "live", live=os.fspath(live),
                                                memory_limit=args.dsadb_memory)))
    if "sqlite" in args.engines:
        wal = root / "sqlite-wal.db"
        out.append(("sqlite-wal", lambda: Sqlite(os.fspath(wal), "sqlite-wal", "file", durable=True)))
    if "postgres" in args.engines and args.pg_dsn:
        out.append(("postgres", lambda: Postgres(args.pg_dsn)))
    if "mariadb" in args.engines and args.mariadb_defaults:
        out.append(("mariadb", lambda: Mariadb(args.mariadb_defaults)))
    return out


def run_durable(args, recorder, module, root):
    say("durable commits")
    for name, factory in durable_engines(args, module, root):
        base = dict(section="durable", engine=name, rows=0)
        try:
            engine = factory()
        except Exception as error:
            recorder.add(status="error", case="open", detail=str(error)[:400], **base)
            continue
        base.update(family=engine.family, storage=engine.storage)
        try:
            suffix = " ENGINE=InnoDB" if engine.family == "mariadb" else ""
            drop_tables(engine, ["cb_durable"])
            engine.execute("CREATE TABLE cb_durable (id INTEGER PRIMARY KEY, a INTEGER NOT NULL, "
                           "b VARCHAR(16) NOT NULL)%s" % suffix)
            detail = durability_settings(engine)
            # Random ids, each once: rows land at random places.
            batches = max(3, args.durable_ops // 10)
            ids = random.Random("%s/durable" % args.seed).sample(range(10 * (args.durable_ops + 100 * batches)),
                                                                 args.durable_ops + 100 * batches)
            latencies = []
            for i in range(args.durable_ops):
                start = clock()
                engine.execute("INSERT INTO cb_durable VALUES (?, ?, ?)", (ids[i], i, "d%d" % i))
                latencies.append(clock() - start)
            recorder.add(case="commit_1_row", detail=detail, **base, **stats(latencies))
            latencies = []
            for b in range(batches):
                start = clock()
                engine.begin()
                engine.executemany("INSERT INTO cb_durable VALUES (?, ?, ?)",
                                   [(ids[args.durable_ops + b * 100 + k], k, "b") for k in range(100)])
                engine.commit()
                latencies.append(clock() - start)
            result = stats(latencies)
            result["rows_per_second"] = result["ops_per_second"] * 100
            recorder.add(case="commit_100_rows", detail=detail, **base, **result)
            got = engine.execute("SELECT COUNT(*) FROM cb_durable")[0][0]
            want = args.durable_ops + 100 * max(3, args.durable_ops // 10)
            if canonical(got) != want:
                recorder.add(case="verify", status="mismatch", detail="%s rows, expected %s" % (got, want), **base)
            if engine.storage == "server":
                drop_tables(engine, ["cb_durable"])
        except Exception as error:
            rollback(engine)
            recorder.add(case="commits", status="error", detail=("%s: %s" % (type(error).__name__, error))[:400],
                         **base)
            say("  error on %s: %s" % (name, str(error)[:160]))
        finally:
            engine.close()


def durability_settings(engine):
    try:
        if engine.family == "postgres":
            return {k: engine.execute("SHOW " + k)[0][0] for k in ("synchronous_commit", "fsync", "full_page_writes")}
        if engine.family == "mariadb":
            rows = engine.execute("SHOW VARIABLES WHERE Variable_name IN "
                                  "('innodb_flush_log_at_trx_commit', 'sync_binlog', 'log_bin')")
            return {canonical(k): canonical(v) for k, v in rows}
        if engine.family == "sqlite":
            return {"journal_mode": engine.execute("PRAGMA journal_mode")[0][0],
                    "synchronous": engine.execute("PRAGMA synchronous")[0][0]}
        return {"storage": "live directory, WAL with fsync at commit"}
    except Exception as error:
        return {"error": str(error)}


# ---------------------------------------------------------------- concurrency

def open_spec(spec):
    family, target, extra = spec
    if family == "dsadb":
        module = load_dsadb(extra.get("module"))
        return Dsadb(module, "dsadb-paged", "paged", snapshot=target, memory_limit=extra["memory"])
    if family == "sqlite":
        return Sqlite(target, "sqlite-file", "file", readonly=True)
    if family == "postgres":
        return Postgres(target)
    return Mariadb(target)


MIXED = [
    ("SELECT val FROM cb_items WHERE id = ?", lambda r, n: (r.randrange(n),)),
    ("SELECT COUNT(*) FROM cb_items WHERE id BETWEEN ? AND ?", lambda r, n: (lambda a: (a, a + 63))(r.randrange(n))),
    ("SELECT id FROM cb_items WHERE grp = ? ORDER BY val, id LIMIT 5", lambda r, n: (r.randrange(100),)),
    ("SELECT g.label FROM cb_items i JOIN cb_groups g ON g.g = i.grp WHERE i.id = ?", lambda r, n: (r.randrange(n),)),
]


def reader(spec, workload, ops, n, seed, barrier, queue):
    try:
        engine = open_spec(spec)
        rng = random.Random(seed)
        plan = [MIXED[0]] if workload == "point" else MIXED
        calls = [(plan[i % len(plan)][0], plan[i % len(plan)][1](rng, n)) for i in range(ops)]
        engine.execute(calls[0][0], calls[0][1])
        barrier.wait(timeout=600)
        start = clock()
        for sql, params in calls:
            engine.execute(sql, params)
        end = clock()
        engine.close()
        queue.put((start, end, ops, None))
    except Exception as error:
        try:
            barrier.abort()
        except Exception:
            pass
        queue.put((0, 0, 0, "%s: %s" % (type(error).__name__, error)))


def run_concurrency(args, recorder, specs, n):
    say("concurrency")
    context = mp.get_context("spawn")
    for name, spec in specs:
        for workload in ("point", "mixed"):
            ops = args.concurrent_ops if workload == "point" else max(20, args.concurrent_ops // 4)
            for workers in args.workers:
                barrier = context.Barrier(workers)
                queue = context.Queue()
                processes = [context.Process(target=reader, args=(spec, workload, ops, n, args.seed + k,
                                                                  barrier, queue)) for k in range(workers)]
                for p in processes:
                    p.start()
                results = [queue.get(timeout=900) for _ in processes]
                for p in processes:
                    p.join(timeout=60)
                errors = [r[3] for r in results if r[3]]
                record = dict(section="concurrency", case="%s_x%d" % (workload, workers), engine=name,
                              workload=workload, workers=workers, rows=n)
                if errors:
                    recorder.add(status="error", detail=errors[0][:400], **record)
                    say("  error %s %s x%d: %s" % (name, workload, workers, errors[0][:160]))
                    continue
                wall = max(r[1] for r in results) - min(r[0] for r in results)
                total = sum(r[2] for r in results)
                recorder.add(ops=total, ops_per_second=total * 1e9 / wall, wall_seconds=wall / 1e9, **record)


# ---------------------------------------------------------------- open and native

def run_open(args, recorder, module, snapshot, sqlite_file, n, plain_snapshot=None):
    say("open")
    cases = []
    if snapshot and module is not None:
        cases.append(("dsadb-paged", lambda: Dsadb(module, "dsadb-paged", "paged", snapshot=os.fspath(snapshot),
                                                   memory_limit=args.dsadb_memory)))
    if plain_snapshot and module is not None:
        # A plain snapshot has no index of its rows: a reader reads them
        # all as it opens (indexed-snapshots.md).
        cases.append(("dsadb-paged-plain", lambda: Dsadb(module, "dsadb-paged-plain", "paged",
                                                         snapshot=os.fspath(plain_snapshot),
                                                         memory_limit=args.dsadb_memory)))
    if sqlite_file:
        cases.append(("sqlite-file", lambda: Sqlite(os.fspath(sqlite_file), "sqlite-file", "file", readonly=True)))
    for name, factory in cases:
        latencies = []
        try:
            for i in range(max(5, args.min_ops)):
                start = clock()
                engine = factory()
                engine.execute("SELECT val FROM cb_items WHERE id = ?", (i * 7919 % n,))
                latencies.append(clock() - start)
                engine.close()
            recorder.add(section="open", case="open_and_point_read", engine=name, rows=n, **stats(latencies))
        except Exception as error:
            recorder.add(section="open", case="open_and_point_read", engine=name, rows=n, status="error",
                         detail=str(error)[:400])


def native_binaries(args, work):
    found = {}
    for engine, variable, binary in (("dsadb", "DSADB_NATIVE_BENCH", "dsadb-bench"),
                                     ("sqlite", "SQLITE_NATIVE_BENCH", "sqlite-bench")):
        path = os.environ.get(variable) or shutil.which(binary)
        if path:
            found[engine] = path
    root = Path(__file__).resolve().parents[1]
    source = root / "bench" / "embedded.c"
    compiler = shutil.which("cc") or shutil.which("gcc")
    if compiler and source.exists():
        library = root / "build" / "libdsadb.a"
        dsa = root / "deps" / "dsa" / "build" / "libdsa.a"
        if "dsadb" not in found and library.exists() and dsa.exists():
            target = work / "dsadb-bench"
            if subprocess.run([compiler, "-std=c89", "-O2", "-I", str(root / "include"), str(source), str(library),
                               str(dsa), "-lm", "-o", str(target)], capture_output=True).returncode == 0:
                found["dsadb"] = str(target)
        if "sqlite" not in found:
            target = work / "sqlite-bench"
            if subprocess.run([compiler, "-std=c89", "-O2", "-DUSE_SQLITE", str(source), "-lsqlite3", "-o",
                               str(target)], capture_output=True).returncode == 0:
                found["sqlite"] = str(target)
    return found


def run_native(args, recorder, work):
    say("native C harness")
    binaries = native_binaries(args, work)
    if not binaries:
        recorder.add(section="native", case="harness", engine="all", rows=10000, status="skipped",
                     detail="no dsadb-bench or sqlite-bench binary and no compiler")
        return
    for engine, path in binaries.items():
        out = subprocess.run([path], capture_output=True, text=True, timeout=600)
        if out.returncode != 0:
            recorder.add(section="native", case="harness", engine=engine, rows=10000, status="error",
                         detail=out.stderr[-400:])
            continue
        by_workload = {}
        for line in out.stdout.splitlines():
            item = json.loads(line)
            by_workload.setdefault(item["workload"], []).append(item)
        for workload, items in by_workload.items():
            recorder.add(section="native", case=workload, engine=engine, family=engine, storage="memory",
                         rows=10000, ops=sum(i["samples"] for i in items),
                         p50_us=statistics.median(i["p50_us"] for i in items),
                         p95_us=statistics.median(i["p95_us"] for i in items),
                         p99_us=statistics.median(i["p99_us"] for i in items),
                         ops_per_second=statistics.median(i["ops_per_query_second"] for i in items))


# ---------------------------------------------------------------- report

def metric(record):
    return record.get("p50_us")


def ok(records):
    return [r for r in records if r.get("status") == "ok"]


def latency_table(records, rows, section, engines):
    """{case: {engine: record}} for one scale and section."""
    table = {}
    for r in records:
        if r.get("rows") == rows and r.get("section") == section and r.get("engine") in engines:
            table.setdefault(r["case"], {})[r["engine"]] = r
    return table


def geomean(values):
    values = [v for v in values if v and v > 0]
    return math.exp(sum(math.log(v) for v in values) / len(values)) if values else None


def ratios(records, base, other, sections):
    """Geometric mean of other/base p50 over cases both ran: above 1, base is faster."""
    out = []
    pairs = {}
    for r in ok(records):
        if r.get("section") in sections and r.get("engine") in (base, other) and metric(r):
            pairs.setdefault((r["rows"], r["section"], r["case"]), {})[r["engine"]] = metric(r)
    for value in pairs.values():
        if base in value and other in value:
            out.append(value[other] / value[base])
    return geomean(out), len(out)


def head_to_head(records):
    """Per other engine: (ratio, cases) for reads, writes, durable commits and the native harness."""
    out = []
    for other in ("dsadb-paged", "sqlite", "sqlite-file", "postgres", "mariadb"):
        reads = ratios(records, "dsadb", other, READ_SECTIONS)
        writes = ratios(records, "dsadb", other, ("write",))
        durable = (ratios(records, "dsadb-live", {"sqlite": "sqlite-wal"}.get(other, other), ("durable",))
                   if other in ("sqlite", "postgres", "mariadb") else (None, 0))
        native = ratios(records, "dsadb", other, ("native",)) if other == "sqlite" else (None, 0)
        if any(v[1] for v in (reads, writes, durable, native)):
            out.append([other, reads, writes, durable, native])
    return out


def fmt(value):
    if value is None:
        return "-"
    if value >= 100_000:
        return "%.0f ms" % (value / 1000)
    if value >= 10_000:
        return "%.1f ms" % (value / 1000)
    if value >= 1000:
        return "%.2f ms" % (value / 1000)
    if value >= 100:
        return "%.0f µs" % value
    if value >= 10:
        return "%.1f µs" % value
    return "%.2f µs" % value


def fmt_rate(value):
    if value is None:
        return "-"
    if value >= 1e6:
        return "%.2f M/s" % (value / 1e6)
    if value >= 1e3:
        return "%.1f k/s" % (value / 1e3)
    return "%.0f /s" % value


def bar_chart(title, rows, engines, log=True, unit=fmt):
    """rows: [(label, {engine: value})]; horizontal grouped bars as inline SVG."""
    rows = [(label, values) for label, values in rows if any(values.get(e) for e in engines)]
    if not rows:
        return ""
    present = [e for e in engines if any(values.get(e) for _, values in rows)]
    every = [v for _, values in rows for e in present for v in [values.get(e)] if v]
    low, high = min(every), max(every)
    if log:
        low, high = math.log10(low) - 0.15, math.log10(high) + 0.05
    else:
        low, high = 0, high * 1.05
    bar, gap, label_w, plot_w = 11, 10, 190, 560
    height = len(rows) * (len(present) * bar + gap) + 40
    out = ['<svg class="chart" viewBox="0 0 %d %d" role="img"><title>%s</title>' % (
        label_w + plot_w + 120, height, html.escape(title))]
    y = 20
    for label, values in rows:
        out.append('<text x="%d" y="%d" class="label">%s</text>' % (
            label_w - 6, y + len(present) * bar / 2 + 4, html.escape(label)))
        for e in present:
            v = values.get(e)
            if v:
                x = (math.log10(v) if log else v) - low
                w = max(1.5, plot_w * x / (high - low))
                out.append('<rect x="%d" y="%d" width="%.1f" height="%d" fill="%s"><title>%s %s: %s</title></rect>'
                           % (label_w, y, w, bar - 1, COLORS.get(e, "#718096"), html.escape(label), e, unit(v)))
                out.append('<text x="%.1f" y="%d" class="value">%s</text>' % (label_w + w + 4, y + bar - 2, unit(v)))
            y += bar
        y += gap
    legend_x = label_w
    for e in present:
        out.append('<rect x="%d" y="4" width="10" height="10" fill="%s"/><text x="%d" y="13" class="legend">%s</text>'
                   % (legend_x, COLORS.get(e, "#718096"), legend_x + 14, e))
        legend_x += 14 + 8 * len(e) + 16
    out.append("</svg>")
    return "\n".join(out)


def html_table(headers, rows, classes=None):
    out = ["<table><thead><tr>%s</tr></thead><tbody>" % "".join("<th>%s</th>" % html.escape(h) for h in headers)]
    for i, row in enumerate(rows):
        cells = []
        for j, cell in enumerate(row):
            cls = classes[i][j] if classes else ""
            cells.append('<td class="%s">%s</td>' % (cls, cell))
        out.append("<tr>%s</tr>" % "".join(cells))
    out.append("</tbody></table>")
    return "\n".join(out)


def latency_rows(table, engines):
    rows, classes = [], []
    for case, by_engine in table.items():
        values = {e: metric(r) for e, r in by_engine.items() if r.get("status") == "ok" and metric(r)}
        best = min(values.values()) if values else None
        row, cls = [html.escape(case)], [""]
        for e in engines:
            r = by_engine.get(e)
            if r is None:
                row.append("")
                cls.append("")
            elif r.get("status") != "ok":
                row.append('<span title="%s">%s</span>' % (html.escape(str(r.get("detail", ""))), r["status"]))
                cls.append("bad" if r["status"] in ("mismatch", "error") else "muted")
            else:
                v = metric(r)
                ratio = v / best if best else 1
                row.append('<span title="p95 %s, p99 %s, %d ops">%s</span>%s' % (
                    fmt(r.get("p95_us")), fmt(r.get("p99_us")), r.get("ops", 0), fmt(v),
                    "" if ratio < 1.005 else ' <small>×%.1f</small>' % ratio))
                cls.append("best" if ratio < 1.005 else "close" if ratio < 1.5 else "slow" if ratio > 3 else "")
        rows.append(row)
        classes.append(cls)
    return rows, classes


def write_report(output, recorder, meta):
    records = recorder.records
    engines = [e for e in ALL_ENGINES if any(r.get("engine") == e for r in records)]
    scales = sorted({r["rows"] for r in records if r.get("section") in READ_SECTIONS and r.get("rows")})
    # CSV
    with open(output / "summary.csv", "w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["section", "case", "rows", "engine", "status", "ops", "p50_us", "p95_us", "p99_us",
                         "ops_per_second", "detail"])
        for r in records:
            writer.writerow([r.get("section"), r.get("case"), r.get("rows"), r.get("engine"), r.get("status"),
                             r.get("ops"), r.get("p50_us"), r.get("p95_us"), r.get("p99_us"),
                             r.get("ops_per_second"), "" if r.get("status") == "ok" else r.get("detail", "")])
    head = head_to_head(records)
    # Markdown
    md = ["# DSADB complete benchmark", "", "Run %s on %s." % (meta["started"], meta["host"]), ""]
    md.append("Speed of DSADB relative to each engine: the geometric mean over all cases of the other engine's "
              "median latency divided by DSADB's (above 1: DSADB is faster).")
    md.append("")
    md.append("| engine | reads | writes | durable | native |")
    md.append("| --- | --- | --- | --- | --- |")
    for line in head:
        md.append("| %s | %s |" % (line[0], " | ".join("%.2f× (%d)" % v if v[0] else "-" for v in line[1:])))
    md.append("")
    for rows in scales:
        for section in READ_SECTIONS + ("write",):
            table = latency_table(records, rows, section, engines)
            if not table:
                continue
            md.append("## %s, %d rows (median latency)" % (section, rows))
            md.append("")
            md.append("| case | %s |" % " | ".join(engines))
            md.append("|" + " --- |" * (len(engines) + 1))
            for case, by_engine in table.items():
                cells = []
                for e in engines:
                    r = by_engine.get(e)
                    cells.append("" if r is None else fmt(metric(r)) if r.get("status") == "ok" else r["status"])
                md.append("| %s | %s |" % (case, " | ".join(cells)))
            md.append("")
    for section, label in (("durable", "durable commits"), ("concurrency", "concurrent readers"),
                           ("load", "bulk load"), ("open", "open and first read"), ("native", "native C harness")):
        items = [r for r in records if r.get("section") == section]
        if not items:
            continue
        md.append("## %s" % label)
        md.append("")
        md.append("| case | engine | rows | p50 | p95 | rate |")
        md.append("| --- | --- | --- | --- | --- | --- |")
        for r in items:
            rate = r.get("rows_per_second") or r.get("ops_per_second")
            md.append("| %s | %s | %s | %s | %s | %s |" % (r.get("case"), r.get("engine"), r.get("rows"),
                                                         fmt(r.get("p50_us")), fmt(r.get("p95_us")),
                                                         fmt_rate(rate) if r.get("status") == "ok" else r.get("status")))
        md.append("")
    problems = [r for r in records if r.get("status") in ("mismatch", "error")]
    if problems:
        md.append("## Problems")
        md.append("")
        for r in problems:
            md.append("- %s %s on %s (%s rows): %s" % (r.get("status"), r.get("case"), r.get("engine"), r.get("rows"),
                                                      str(r.get("detail"))[:300]))
        md.append("")
    (output / "summary.md").write_text("\n".join(md))
    # HTML
    parts = ["<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'><title>DSADB complete benchmark</title>",
             "<style>body{font:14px/1.45 system-ui,sans-serif;margin:24px auto;max-width:1200px;color:#1a202c;"
             "padding:0 16px}h1{font-size:24px}h2{font-size:19px;margin-top:34px;border-bottom:1px solid #e2e8f0}"
             "h3{font-size:15px;margin-top:22px}table{border-collapse:collapse;margin:8px 0 14px;font-size:13px}"
             "th,td{border:1px solid #e2e8f0;padding:3px 8px;text-align:right}th{background:#f7fafc}"
             "td:first-child,th:first-child{text-align:left}td.best{background:#c6f6d5;font-weight:600}"
             "td.close{background:#f0fff4}td.slow{background:#fff5f5}td.bad{background:#fed7d7}"
             "td.muted{color:#a0aec0}small{color:#718096}.chart{width:100%;height:auto;margin:6px 0 18px}"
             ".label{font-size:11px;text-anchor:end;fill:#2d3748}.value{font-size:9px;fill:#4a5568}"
             ".legend{font-size:11px;fill:#2d3748}.note{color:#4a5568}code{background:#edf2f7;padding:0 3px}"
             "nav a{margin-right:10px}</style></head><body>"]
    parts.append("<h1>DSADB complete benchmark</h1>")
    parts.append("<p class='note'>%s · %s · %d CPUs · Python %s · started %s · %.0f s</p>" % (
        html.escape(meta["host"]), html.escape(meta["cpu"]), meta["cpus"], meta["python"], meta["started"],
        meta.get("seconds", 0)))
    parts.append("<p class='note'>Engines: %s</p>" % ", ".join(
        "%s %s (%s)" % (html.escape(k), html.escape(str(v["version"])), html.escape(v["mode"]))
        for k, v in meta["engines"].items()))
    parts.append("<p class='note'>Latencies are per statement through each engine's Python interface, from "
                 "execution to the last row, after a verified warm-up; tables show medians (hover for p95/p99), "
                 "green marks the fastest and ×N the factor to it. Read results are checked against the reference "
                 "engine (%s).</p>" % html.escape(meta.get("reference") or "-"))
    parts.append("<h2>Summary</h2>")
    head_rows = []
    for line in head:
        head_rows.append([html.escape(line[0])] + ["%.2f× <small>(%d cases)</small>" % v if v[0] else "-"
                                                  for v in line[1:]])
    parts.append("<p class='note'>DSADB's speed relative to each engine: geometric mean over cases of the other "
                 "engine's median latency divided by DSADB's. Above 1, DSADB is faster.</p>")
    parts.append(html_table(["engine", "reads", "writes", "durable", "native C"], head_rows))
    counts = {}
    for r in records:
        counts[r.get("status")] = counts.get(r.get("status"), 0) + 1
    parts.append("<p class='note'>%s</p>" % " · ".join("%s: %d" % (k, v) for k, v in sorted(counts.items())))
    for rows in scales:
        parts.append("<h2>Reads and writes, %s rows</h2>" % format(rows, ","))
        for section in READ_SECTIONS + ("write",):
            table = latency_table(records, rows, section, engines)
            if not table:
                continue
            present = [e for e in engines if any(e in v for v in table.values())]
            parts.append("<h3>%s</h3>" % section)
            body, classes = latency_rows(table, present)
            parts.append(html_table(["case"] + present, body, classes))
            parts.append(bar_chart("%s, %d rows" % (section, rows), [
                (case, {e: metric(r) for e, r in by.items() if r.get("status") == "ok"})
                for case, by in table.items()], present))
    durable = [r for r in records if r.get("section") == "durable" and r.get("status") == "ok"]
    if durable:
        parts.append("<h2>Durable commits</h2>")
        body = [[html.escape(r["case"]), html.escape(r["engine"]), fmt(r["p50_us"]), fmt(r["p95_us"]),
                 fmt(r["p99_us"]), fmt_rate(r.get("rows_per_second") or r.get("ops_per_second")),
                 "<small>%s</small>" % html.escape(json.dumps(r.get("detail", ""), default=str))] for r in durable]
        parts.append(html_table(["case", "engine", "p50", "p95", "p99", "rows per second", "settings"], body))
        for case in ("commit_1_row", "commit_100_rows"):
            parts.append(bar_chart(case, [(r["engine"], {r["engine"]: r["p50_us"]}) for r in durable
                                          if r["case"] == case], [r["engine"] for r in durable]))
    conc = [r for r in records if r.get("section") == "concurrency"]
    if conc:
        parts.append("<h2>Concurrent readers</h2>")
        parts.append("<p class='note'>Each worker is a process with its own connection to a shared store: DSADB "
                     "snapshot readers, a read-only SQLite file, or a server. Rate: all workers' operations divided "
                     "by the wall time from the common start to the last finish.</p>")
        workers = sorted({r["workers"] for r in conc if r.get("workers")})
        names = [e for e in ALL_ENGINES if any(r["engine"] == e for r in conc)]
        for workload in ("point", "mixed"):
            body = []
            for name in names:
                line = [html.escape(name)]
                for w in workers:
                    hit = [r for r in conc if r["engine"] == name and r.get("workload") == workload
                           and r.get("workers") == w]
                    line.append(fmt_rate(hit[0].get("ops_per_second")) if hit and hit[0].get("status") == "ok"
                                else (hit[0]["status"] if hit else ""))
                body.append(line)
            parts.append("<h3>%s</h3>" % workload)
            parts.append(html_table(["engine"] + ["%d workers" % w for w in workers], body))
            parts.append(bar_chart("%s throughput" % workload, [
                ("%d workers" % w, {r["engine"]: r.get("ops_per_second") for r in conc
                                    if r.get("workload") == workload and r.get("workers") == w and r.get("status") == "ok"})
                for w in workers], names, log=False, unit=fmt_rate))
    for section, label in (("load", "Bulk load"), ("open", "Open and first read"), ("native", "Native C harness")):
        items = [r for r in records if r.get("section") == section]
        if not items:
            continue
        parts.append("<h2>%s</h2>" % label)
        body = [[html.escape(str(r.get("case"))), html.escape(str(r.get("engine"))), format(r.get("rows") or 0, ","),
                 fmt(r.get("p50_us")) if r.get("status") == "ok" else html.escape(str(r.get("status"))),
                 fmt(r.get("p95_us")), fmt_rate(r.get("rows_per_second") or r.get("ops_per_second"))]
                for r in items]
        parts.append(html_table(["case", "engine", "rows", "p50", "p95", "rate"], body))
    if problems:
        parts.append("<h2>Problems</h2><ul>")
        for r in problems:
            parts.append("<li><b>%s</b> %s on %s (%s rows): <code>%s</code></li>" % (
                html.escape(r["status"]), html.escape(str(r.get("case"))), html.escape(str(r.get("engine"))),
                r.get("rows"), html.escape(str(r.get("detail")))[:500]))
        parts.append("</ul>")
    parts.append("<h2>Settings</h2><pre>%s</pre>" % html.escape(json.dumps(meta, indent=2, default=str)))
    parts.append("<h2>Queries</h2>")
    query_rows = [[html.escape(c.section), html.escape(c.name), "<code>%s</code>" % html.escape(
        c.sql if isinstance(c.sql, str) else json.dumps(c.sql))] for c in READ_CASES]
    parts.append(html_table(["section", "case", "SQL"], query_rows))
    parts.append("</body></html>")
    (output / "report.html").write_text("\n".join(parts))
    return head


def print_summary(recorder, head, output):
    print("\nDSADB complete benchmark: %s" % output)
    print("DSADB speed relative to each engine (geometric mean of latency ratios; >1 = DSADB faster):")
    print("  %-12s %-18s %-18s %-18s %-18s" % ("engine", "reads", "writes", "durable", "native C"))
    for line in head:
        print("  %-12s %s" % (line[0], " ".join("%-18s" % ("%.2fx (%d cases)" % v if v[0] else "-")
                                                for v in line[1:])))
    counts = {}
    for r in recorder.records:
        counts[r.get("status")] = counts.get(r.get("status"), 0) + 1
    print("  records: " + ", ".join("%s %d" % kv for kv in sorted(counts.items())))
    problems = [r for r in recorder.records if r.get("status") in ("mismatch", "error")]
    for r in problems[:20]:
        print("  %s: %s on %s (%s rows): %s" % (r["status"], r.get("case"), r.get("engine"), r.get("rows"),
                                                str(r.get("detail"))[:160]))
    print("Report: %s" % (output / "report.html"))


# ---------------------------------------------------------------- main

def environment(args, engines_meta):
    cpu = platform.processor() or ""
    try:
        for line in open("/proc/cpuinfo"):
            if line.startswith("model name"):
                cpu = line.split(":", 1)[1].strip()
                break
    except OSError:
        pass
    return {"started": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC"),
            "host": platform.node() + " " + platform.platform(), "cpu": cpu, "cpus": os.cpu_count() or 1,
            "python": platform.python_version(), "arguments": {
                k:v for k,v in vars(args).items() if k not in ("pg_dsn", "mariadb_defaults")},
            "engines": engines_meta}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rows", type=int, nargs="+", default=None, help="data set sizes (default 10000 100000)")
    parser.add_argument("--quick", action="store_true", help="1,000 rows, short budgets, 1 and 2 workers")
    parser.add_argument("--full", action="store_true", help="1,000 to 1,000,000 rows")
    parser.add_argument("--engines", nargs="+", default=list(ALL_ENGINES), choices=ALL_ENGINES)
    parser.add_argument("--sections", nargs="+", default=list(SECTIONS), choices=SECTIONS)
    parser.add_argument("--seconds", type=float, default=0.25, help="time budget per case and engine")
    parser.add_argument("--min-ops", type=int, default=5)
    parser.add_argument("--rounds", type=int, default=3,
                        help="turns each engine takes per case, the engines alternating (default 3)")
    parser.add_argument("--max-ops", type=int, default=3000)
    parser.add_argument("--write-ops", type=int, default=300)
    parser.add_argument("--durable-ops", type=int, default=200)
    parser.add_argument("--concurrent-ops", type=int, default=4000, help="point reads per worker")
    parser.add_argument("--workers", type=int, nargs="+", default=None)
    parser.add_argument("--max-fetch-rows", type=int, default=200_000,
                        help="skip cases returning every row above this size")
    parser.add_argument("--timeout", type=float, default=20.0,
                        help="seconds after which a statement is cancelled and its case marked timeout")
    parser.add_argument("--seed", type=int, default=2026)
    parser.add_argument("--output", type=Path, default=None)
    parser.add_argument("--data-dir", type=Path, default=os.environ.get("DSADB_BENCH_DATA"),
                        help="where durable and file-backed stores live (default: inside --output)")
    parser.add_argument("--module", default=os.environ.get("DSADB_MODULE"), help="path of the dsadb module")
    parser.add_argument("--dsadb-memory", type=int, default=None, help="DSADB memory limit in bytes")
    parser.add_argument("--require-servers", action="store_true",
                        help="require both servers and fail on benchmark errors, timeouts or mismatches")
    parser.add_argument("--pg-dsn", default=os.environ.get("PG_DSN"))
    parser.add_argument("--mariadb-defaults", default=os.environ.get("MARIADB_DEFAULTS"))
    args = parser.parse_args()
    args.requested_engines = args.engines.copy()
    if args.require_servers and not {"postgres", "mariadb"}.issubset(args.engines):
        parser.error("--require-servers needs both postgres and mariadb in --engines")
    if args.rows is None:
        args.rows = [1000] if args.quick else [1000, 10_000, 100_000, 1_000_000] if args.full else [10_000, 100_000]
    if args.quick:
        args.seconds, args.write_ops, args.durable_ops, args.concurrent_ops = 0.05, 60, 40, 500
    if args.workers is None:
        cpus = os.cpu_count() or 1
        args.workers = [1, 2] if args.quick else sorted({1, 2, min(4, max(2, cpus)), min(8, max(2, cpus))})
    if args.dsadb_memory is None:
        args.dsadb_memory = max(256 << 20, max(args.rows) * 4096)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    output = args.output or Path(os.environ.get("DSADB_BENCH_RESULTS", "bench/results")) / ("%s-complete" % stamp)
    output.mkdir(parents=True, exist_ok=True)
    (output / "COMPLETE").unlink(missing_ok=True)
    (output / "STARTED").write_text(stamp + "\n")
    work = Path(args.data_dir) if args.data_dir else output / "data"
    work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="complete-", dir=work))
    started = time.time()

    module = load_dsadb(args.module) if {"dsadb", "dsadb-paged"} & set(args.engines) else None
    if module is None:
        args.engines = [e for e in args.engines if not e.startswith("dsadb")]
    if not args.pg_dsn:
        args.engines = [e for e in args.engines if e != "postgres"]
    if not args.mariadb_defaults:
        args.engines = [e for e in args.engines if e != "mariadb"]
    engines_meta = {}
    recorder = Recorder(output, None)
    for name in sorted(set(args.requested_engines) - set(args.engines)):
        reason = "connection unavailable" if name in ("postgres", "mariadb") else "Python module unavailable"
        recorder.add(section="setup", case="availability", engine=name, status="skipped", detail=reason)
        say("skipped %s: %s" % (name, reason))
    if (args.require_servers and args.engines != args.requested_engines) or not args.engines:
        recorder.close()
        shutil.rmtree(work, ignore_errors=True)
        parser.error("required engines unavailable, see results.jsonl")
    reference_name = next((e for e in ("dsadb", "sqlite", "postgres", "mariadb") if e in args.engines), None)
    say("engines: %s; rows: %s; output: %s" % (", ".join(args.engines), args.rows, output))

    snapshot = plain_snapshot = sqlite_file = None
    largest = None
    for n in args.rows:
        say("data set: %s rows" % format(n, ","))
        data = Data(n, args.seed)
        largest = data
        engines = []
        if "dsadb" in args.engines or "dsadb-paged" in args.engines:
            dsadb = Dsadb(module, memory_limit=args.dsadb_memory)
            engines_meta["dsadb"] = {"version": dsadb.version, "mode": "in memory, dsadb Python module"}
            times = load(dsadb, data)
            recorder.add(section="load", case="all_tables", engine="dsadb", rows=n, seconds=sum(times.values()),
                         rows_per_second=sum(len(getattr(data, t[2])) for t in TABLES) / sum(times.values()))
            if "dsadb-paged" in args.engines:
                # The format made for paged readers (indexed-snapshots.md):
                # it opens without reading the rows. The open section
                # times a plain snapshot too.
                snapshot = work / ("dsadb-%d.dsix" % n)
                dsadb.save_indexed(snapshot)
                plain_snapshot = work / ("dsadb-%d.snap" % n)
                dsadb.save(plain_snapshot)
                paged = Dsadb(module, "dsadb-paged", "paged", snapshot=os.fspath(snapshot),
                              memory_limit=args.dsadb_memory)
                engines_meta["dsadb-paged"] = {"version": dsadb.version, "mode": "paged snapshot reader"}
            if "dsadb" in args.engines:
                engines.append(dsadb)
            else:
                dsadb.close()
            if "dsadb-paged" in args.engines:
                engines.append(paged)
        if "sqlite" in args.engines or "sqlite-file" in args.engines:
            lite = Sqlite()
            engines_meta["sqlite"] = {"version": lite.version, "mode": "in memory, Python sqlite3"}
            times = load(lite, data)
            recorder.add(section="load", case="all_tables", engine="sqlite", rows=n, seconds=sum(times.values()),
                         rows_per_second=sum(len(getattr(data, t[2])) for t in TABLES) / sum(times.values()))
            if "sqlite-file" in args.engines:
                sqlite_file = work / ("sqlite-%d.db" % n)
                lite.backup(sqlite_file)
                engines.append(Sqlite(os.fspath(sqlite_file), "sqlite-file", "file", readonly=True))
                engines_meta["sqlite-file"] = {"version": lite.version, "mode": "read-only file"}
            if "sqlite" in args.engines:
                engines.append(lite)
            else:
                lite.close()
        for family, factory in (("postgres", lambda: Postgres(args.pg_dsn)),
                                ("mariadb", lambda: Mariadb(args.mariadb_defaults))):
            if family not in args.engines:
                continue
            try:
                server = factory()
                times = load(server, data)
                engines_meta[family] = {"version": server.version, "mode": "client/server over a local socket"}
                recorder.add(section="load", case="all_tables", engine=family, rows=n, seconds=sum(times.values()),
                             rows_per_second=sum(len(getattr(data, t[2])) for t in TABLES) / sum(times.values()))
                engines.append(server)
            except Exception as error:
                recorder.add(section="load", case="all_tables", engine=family, rows=n, status="error",
                             detail=str(error)[:400])
                say("  %s unavailable: %s" % (family, str(error)[:200]))
        order = {name: i for i, name in enumerate(ALL_ENGINES)}
        engines.sort(key=lambda e: order[e.name])
        for engine in engines:
            engine.set_timeout(args.timeout)
        reference = next((e for e in engines if e.name == reference_name), engines[0] if engines else None)
        run_reads(args, recorder, engines, data, reference)
        if "write" in args.sections:
            run_writes(args, recorder, engines, data)
        if n == max(args.rows) and "concurrency" in args.sections:
            specs = []
            if snapshot is not None:
                specs.append(("dsadb-paged", ("dsadb", os.fspath(snapshot),
                                              {"module": getattr(module, "__file__", None),
                                               "memory": args.dsadb_memory})))
            if sqlite_file is not None:
                specs.append(("sqlite-file", ("sqlite", os.fspath(sqlite_file), {})))
            if any(e.family == "postgres" for e in engines):
                specs.append(("postgres", ("postgres", args.pg_dsn, {})))
            if any(e.family == "mariadb" for e in engines):
                specs.append(("mariadb", ("mariadb", args.mariadb_defaults, {})))
            run_concurrency(args, recorder, specs, n)
        if n == max(args.rows) and "open" in args.sections:
            run_open(args, recorder, module, snapshot, sqlite_file, n, plain_snapshot)
        for engine in engines:
            if engine.storage == "server":
                drop_tables(engine, [t[0] for t in TABLES])
            engine.close()
    if "durable" in args.sections:
        run_durable(args, recorder, module, work)
    if "native" in args.sections:
        run_native(args, recorder, work)
    meta = environment(args, engines_meta)
    meta["reference"] = reference_name
    meta["seconds"] = time.time() - started
    recorder.close()
    head = write_report(output, recorder, meta)
    (output / "meta.json").write_text(json.dumps(meta, indent=2, default=str))
    shutil.rmtree(work, ignore_errors=True)
    print_summary(recorder, head, output)
    if args.require_servers:
        failures = [r for r in recorder.records if r.get("status") in ("error", "mismatch", "timeout")]
        if failures or not {"postgres","mariadb"}.issubset(engines_meta):
            raise SystemExit("Required comparison failed, see results.jsonl")
    (output / "COMPLETE").write_text("ok\n")


if __name__ == "__main__":
    main()
