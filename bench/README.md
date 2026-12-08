# Benchmarking DSADB

`make bench` measures CPU time for a prepared primary-key lookup versus a
forced full scan inside DSADB. Run it when changing the planner or lookup path.

`compare.py` measures a warm single-client read workload through each engine's
normal interface. It checks every result and emits one JSON line per workload
and repeat. It times each query through fetching its last row, including binds,
adapter overhead and any transport. Setup, warmup, result verification and
reporting are outside the measured query time. An incorrect result or database
error aborts the run. The reported rate divides successful operations by the
sum of measured query latencies.

| Workload | Operation |
| --- | --- |
| `point` | Select one value by uniformly sampled primary key |
| `scan` | Sum one column across every row |
| `topn` | Sort by an unindexed value and return a small parameterized page |

The integer payload is a seeded permutation. Primary keys are inserted in
ascending order. All adapters use the same schema, rows, query parameters and
expected results for a given seed. DSADB and SQLite use in-memory connections.
PostgreSQL and MariaDB use session-local temporary tables on running servers.
The PostgreSQL adapter prepares parameterized queries. The MariaDB adapter uses
PyMySQL's text protocol. The output records these differences.

## Run on NixOS

From the repository root, build against the project's pinned DSA.

```sh
nix develop -c make -j"$(nproc)" all
nix develop -c python3 bench/compare.py dsadb > dsadb.jsonl
nix develop -c python3 bench/compare.py sqlite > sqlite.jsonl
```

With a sibling DSA checkout at the pinned revision, use
`make -j"$(nproc)" DSA_DIR=../dsa all`. The two embedded adapters need only
Python's standard library.

Use disposable PostgreSQL and MariaDB databases on the same host as the driver
for a local reference run. The accounts need permission to create temporary
tables. Set `PG_DSN` to a libpq connection string for the test database and
`MARIADB_DEFAULTS` to the path of a client option file containing a `[client]`
section with connection settings and the test database. Keep credentials
outside the command line and benchmark logs.

```sh
nix-shell -p 'python3.withPackages (ps: [ ps.psycopg ps.pymysql ])'
python3 bench/compare.py postgres > postgres.jsonl
python3 bench/compare.py mariadb > mariadb.jsonl
```

Use identical `--rows`, `--queries`, `--warmup`, `--repeat`, and `--seed`
settings. Start with the defaults and inspect the per-run median, p95 and p99.
Rotate engine order across independent runs and keep the raw JSON. Record CPU,
RAM, storage, server settings and socket or TCP transport alongside it. Collect
RSS and CPU separately for the driver and each server when comparing resource
costs. Verify execution plans on the actual test schema when explaining a gap.

For durable write and concurrency measurements, use persistent tables on the
same storage, equivalent isolation and durability settings, the same commit
batch size and the same initial data for each run. Report commits per second
and commit latency separately for one client and increasing concurrency.
Confirm committed data survives recovery before publishing throughput. Add
working sets larger than the configured buffer budget once DSADB supports
live page-backed scans. Keep these results separate from the warm read suite.
