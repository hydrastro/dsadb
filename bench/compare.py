#!/usr/bin/env python3
"""Single-session, warm, read-only SQL workload with verified results."""

import argparse
from contextlib import ExitStack, closing
import ctypes as C
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import sqlite3
import time


class Vector(C.Structure):
    _fields_ = [
        ("type", C.c_int),
        ("valid", C.POINTER(C.c_ubyte)),
        ("integers", C.POINTER(C.c_long)),
        ("texts", C.c_void_p),
        ("reals", C.c_void_p),
    ]


class Batch(C.Structure):
    _fields_ = [
        ("row_count", C.c_size_t),
        ("column_count", C.c_size_t),
        ("columns", C.POINTER(Vector)),
    ]


class DbConfig(C.Structure):
    _fields_ = [
        ("memory_limit", C.c_size_t),
        ("max_sql_bytes", C.c_size_t),
        ("max_expression_nodes", C.c_size_t),
        ("max_expression_depth", C.c_size_t),
        ("batch_rows", C.c_size_t),
        ("allocate", C.c_void_p),
        ("release", C.c_void_p),
        ("allocator_user", C.c_void_p),
    ]


class DsaDb:
    """Integer-only adapter for this workload's SQL and result shape."""

    def __init__(self, path, live_path=None, *, snapshot=None, memory_limit=None):
        self.lib = C.CDLL(str(Path(path).resolve()))
        pointer = C.c_void_p
        signatures = {
            "db_config_init": ([C.POINTER(DbConfig)], None),
            "db_open": ([pointer, C.POINTER(pointer)], C.c_int),
            "db_open_snapshot_reader": ([pointer, C.c_char_p, C.POINTER(pointer)], C.c_int),
            "db_open_live": ([pointer, C.c_char_p, C.POINTER(pointer)], C.c_int),
            "db_close": ([pointer], C.c_int),
            "db_prepare": ([pointer, C.c_char_p, C.POINTER(pointer)], C.c_int),
            "db_bind_integer": ([pointer, C.c_size_t, C.c_long], C.c_int),
            "db_lookup_integer": ([pointer, C.c_long, C.POINTER(C.c_long), C.POINTER(C.c_int)], C.c_int),
            "db_execute": ([pointer], C.c_int),
            "db_next": ([pointer, C.POINTER(C.POINTER(Batch))], C.c_int),
            "db_finalize": ([pointer], None),
        }
        for name, (args, result) in signatures.items():
            fn = getattr(self.lib, name)
            fn.argtypes, fn.restype = args, result
        self.db = pointer()
        self.statements = {}
        config = None
        if memory_limit is not None:
            options = DbConfig()
            self.lib.db_config_init(C.byref(options))
            options.memory_limit = memory_limit
            config = C.byref(options)
        if snapshot is not None:
            status = self.lib.db_open_snapshot_reader(config, os.fsencode(snapshot), C.byref(self.db))
        elif live_path is not None:
            status = self.lib.db_open_live(config, os.fsencode(live_path), C.byref(self.db))
        else:
            status = self.lib.db_open(config, C.byref(self.db))
        self.require(status, "open")

    @staticmethod
    def require(status, operation):
        if status != 0:
            raise RuntimeError(f"DSADB status {status} during {operation}")

    def execute(self, sql, args=()):
        stmt = self.statements.get(sql)
        if stmt is None:
            stmt = C.c_void_p()
            self.require(self.lib.db_prepare(self.db, sql.encode(), C.byref(stmt)), sql)
            self.statements[sql] = stmt
        if sql == WORKLOADS["point"]:
            value, valid = C.c_long(), C.c_int()
            status = self.lib.db_lookup_integer(stmt, args[0], C.byref(value), C.byref(valid))
            if status == 2:
                return []
            if status != 1:
                self.require(status, sql)
            return [(value.value if valid.value else None,)]
        for position, value in enumerate(args, 1):
            self.require(self.lib.db_bind_integer(stmt, position, value), sql)
        self.require(self.lib.db_execute(stmt), sql)
        batch = C.POINTER(Batch)()
        rows = []
        while True:
            status = self.lib.db_next(stmt, C.byref(batch))
            if status == 2:
                return rows
            if status != 1:
                self.require(status, sql)
            data = batch.contents
            if data.column_count != 1:
                raise RuntimeError("expected one result column")
            column = data.columns[0]
            rows.extend(
                (column.integers[i] if column.valid[i] else None,)
                for i in range(data.row_count)
            )

    def close(self):
        for stmt in self.statements.values():
            self.lib.db_finalize(stmt)
        self.require(self.lib.db_close(self.db), "close")


def native_module():
    """The compiled dsadb module, unless DSADB_ADAPTER=ctypes asks for ctypes."""
    if os.environ.get("DSADB_ADAPTER") == "ctypes":
        return None
    try:
        import dsadb
    except ImportError:
        return None
    return dsadb


def open_native(native, *, live_path=None, snapshot=None, memory_limit=None):
    options = {}
    if live_path is not None:
        options["live"] = os.fspath(live_path)
    if snapshot is not None:
        options["snapshot"] = os.fspath(snapshot)
    if memory_limit is not None:
        options["memory_limit"] = memory_limit
    return native.connect(**options)


def connect(stack, engine, library, db_path=None):
    if engine == "dsadb":
        digest = hashlib.sha256(Path(library).read_bytes()).hexdigest()
        native = native_module()
        if native is not None:
            db = stack.enter_context(closing(open_native(native, live_path=db_path)))
            return db.execute, "embedded C API via the dsadb Python module, prepared", f"sha256:{digest}"
        db = stack.enter_context(closing(DsaDb(library, db_path)))
        return db.execute, "embedded C API via ctypes, prepared; single-call integer point lookup", f"sha256:{digest}"
    if engine == "sqlite":
        conn = stack.enter_context(closing(sqlite3.connect(db_path or ":memory:")))

        def execute(sql, args=()):
            return conn.execute(sql, args).fetchall()
        return execute, "embedded sqlite3, cached statements", sqlite3.sqlite_version

    if engine in ("postgres", "dsadb-tcp"):
        import psycopg

        if engine == "dsadb-tcp":
            from psycopg.conninfo import conninfo_to_dict

            dsn = os.environ.get("DSADB_TCP_DSN", "")
            try:
                options = conninfo_to_dict(dsn)
            except psycopg.ProgrammingError:
                raise ValueError("DSADB_TCP_DSN is not a valid connection string") from None
            hosts = options.get("host", "").split(",")
            if any(not host or host.startswith(("/", "@")) for host in hosts):
                raise ValueError("DSADB_TCP_DSN must specify an explicit TCP host")
            conn = stack.enter_context(psycopg.connect(dsn, autocommit=True, connect_timeout=10))
            if "DSA DB" not in (conn.info.parameter_status("server_version") or ""):
                raise ValueError("DSADB_TCP_DSN did not connect to a DSADB server")
        else:
            conn = stack.enter_context(psycopg.connect(os.environ["PG_DSN"], autocommit=True))
        mode = ("psycopg TCP, unnamed parameterized statements" if engine == "dsadb-tcp"
                else "psycopg client/server, prepared parameterized statements")
    else:
        import pymysql

        conn = stack.enter_context(closing(pymysql.connect(
            read_default_file=os.environ["MARIADB_DEFAULTS"], autocommit=True,
        )))
        mode = "PyMySQL client/server, text protocol"

    cursor = stack.enter_context(closing(conn.cursor()))

    def execute(sql, args=()):
        sql = sql.replace("?", "%s")
        if engine in ("postgres", "dsadb-tcp"):
            # Named DSADB plans can require re-prepare after another
            # connection changes the active resolution context. Do not retry
            # or silently omit those round trips from the TCP benchmark.
            cursor.execute(sql, args or None, prepare=bool(args) and engine == "postgres")
        else:
            cursor.execute(sql, args)
        return list(cursor.fetchall()) if cursor.description else []

    version = execute("SELECT VERSION()")[0][0]
    if isinstance(version, bytes):
        version = version.decode("utf-8", errors="backslashreplace")
    return execute, mode, version


def load(execute, engine, ids_by_payload, kinds):
    # Server connections own temporary tables, so existing tables are untouched.
    temporary = "TEMPORARY " if engine != "dsadb" else ""
    storage = " ENGINE=InnoDB" if engine == "mariadb" else ""
    execute(f"CREATE {temporary}TABLE dsadb_bench_items "
            f"(id INTEGER PRIMARY KEY, payload INTEGER NOT NULL){storage}")
    payload_by_id = [0] * len(ids_by_payload)
    for payload, key in enumerate(ids_by_payload, 1):
        payload_by_id[key] = payload
    for first in range(0, len(payload_by_id), 1000):
        execute("BEGIN")
        for key in range(first, min(first + 1000, len(payload_by_id))):
            execute("INSERT INTO dsadb_bench_items VALUES (?, ?)", (key, payload_by_id[key]))
        execute("COMMIT")
    if "pk_join" in kinds or "filtered_join" in kinds:
        execute(f"CREATE {temporary}TABLE dsadb_bench_group "
                f"(k INTEGER PRIMARY KEY, weight INTEGER NOT NULL){storage}")
        execute("BEGIN")
        for group in range(1, min(97, len(ids_by_payload)) + 1):
            execute("INSERT INTO dsadb_bench_group VALUES (?, ?)", (group, group * 11))
        execute("COMMIT")
        if engine == "postgres":
            execute("ANALYZE dsadb_bench_group")
    if engine == "postgres":
        execute("ANALYZE dsadb_bench_items")
    return payload_by_id


WORKLOADS = {
    "point": "SELECT payload FROM dsadb_bench_items WHERE id = ?",
    "point_miss": "SELECT payload FROM dsadb_bench_items WHERE id = ?",
    "pk_join": ("SELECT d.weight FROM dsadb_bench_items i JOIN dsadb_bench_group d "
                "ON d.k=i.payload WHERE i.id=?"),
    "filtered_join": ("SELECT COUNT(*) FROM dsadb_bench_items i CROSS JOIN dsadb_bench_group d "
                      "WHERE i.payload BETWEEN ? AND ? AND d.k <= ?"),
    "range_count": "SELECT COUNT(*) FROM dsadb_bench_items WHERE id BETWEEN ? AND ?",
    "scan": "SELECT SUM(payload) FROM dsadb_bench_items",
    "topn": "SELECT id FROM dsadb_bench_items ORDER BY payload LIMIT ? OFFSET ?",
}


def workload(kind, ids_by_payload, payload_by_id, rng):
    rows = len(ids_by_payload)
    if kind == "point_miss":
        return (rows + rng.randrange(rows),), []
    if kind == "point":
        key = rng.randrange(rows)
        return (key,), [(payload_by_id[key],)]
    if kind == "pk_join":
        group = rng.randint(1, min(97, rows))
        return (ids_by_payload[group - 1],), [(group * 11,)]
    if kind == "filtered_join":
        first = rng.randint(1, rows)
        last = min(first + 3, rows)
        groups = rng.randint(1, min(97, rows))
        return (first, last, groups), [((last - first + 1) * groups,)]
    if kind == "range_count":
        start = rng.randrange(rows)
        end = min(start + 63, rows - 1)
        return (start, end), [(end - start + 1,)]
    if kind == "scan":
        return (), [(rows * (rows + 1) // 2,)]
    offset = rng.randrange(min(32, rows))
    count = min(10, rows - offset)
    return (count, offset), [(key,) for key in ids_by_payload[offset:offset + count]]


def measure(execute, kind, cases, warmup):
    sql = WORKLOADS[kind]
    latencies = []
    checksum = 0
    for i, (args, expected) in enumerate(cases):
        start = time.perf_counter_ns()
        actual = execute(sql, args)
        elapsed = time.perf_counter_ns() - start
        if actual != expected:
            raise RuntimeError(f"{kind} with {args}: got {actual!r}, expected {expected!r}")
        if i >= warmup:
            latencies.append(elapsed)
            checksum += sum(int(value) for (value,) in actual)
    latencies.sort()

    def percentile(fraction):
        return latencies[math.ceil(fraction * len(latencies)) - 1] / 1000

    return {
        "workload": kind, "samples": len(latencies), "errors": 0, "checksum": checksum,
        "query_time_seconds": sum(latencies) / 1e9,
        "ops_per_query_second": len(latencies) * 1e9 / sum(latencies),
        "p50_us": percentile(0.50), "p95_us": percentile(0.95), "p99_us": percentile(0.99),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", choices=("dsadb", "sqlite", "postgres", "mariadb"))
    parser.add_argument("--library", default=Path(__file__).resolve().parents[1] / "build/libdsadb.so")
    parser.add_argument("--workload", choices=(*WORKLOADS, "all"), default="all")
    parser.add_argument("--rows", type=int, default=10_000)
    parser.add_argument("--queries", type=int, default=1_000)
    parser.add_argument("--warmup", type=int, default=100)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--seed", type=int, default=2023)
    args = parser.parse_args()
    if not 1 <= args.rows <= 65_535 or min(args.queries, args.repeat) < 1 or args.warmup < 0:
        parser.error("rows must be 1..65535, queries and repeat positive, warmup nonnegative")
    connection_setting = {"postgres": "PG_DSN", "mariadb": "MARIADB_DEFAULTS"}.get(args.engine)
    if connection_setting and not os.environ.get(connection_setting):
        parser.error(f"use nix run .#benchmark-{args.engine} to start a private server, "
                     f"or set {connection_setting} to use your own")
    kinds = WORKLOADS if args.workload == "all" else (args.workload,)
    with ExitStack() as stack:
        execute, mode, version = connect(stack, args.engine, args.library)
        ids_by_payload = list(range(args.rows))
        random.Random(args.seed).shuffle(ids_by_payload)
        payload_by_id = load(execute, args.engine, ids_by_payload, kinds)
        for kind in kinds:
            for repeat in range(args.repeat):
                rng = random.Random(args.seed + repeat)
                cases = [workload(kind, ids_by_payload, payload_by_id, rng)
                         for _ in range(args.warmup + args.queries)]
                result = measure(execute, kind, cases, args.warmup)
                result.update(engine=args.engine, version=version, mode=mode,
                              rows=args.rows, warmup=args.warmup, data_seed=args.seed, seed=args.seed + repeat,
                              repeat=repeat + 1, platform=platform.platform(),
                              python=platform.python_version())
                print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
