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

## Native and isolated comparisons

Run `nix run .#benchmark` in a fresh output directory (use the absolute
flake path in place of the dot if running outside the source tree).
The two C executables link to the flake's DSADB and SQLite. They use 10,000
in-memory rows and four prepared queries. Each timed interval covers binds,
execution and consuming the integer results, with ten warmups per repeat.
Setup and compilation are outside timing. The app writes raw JSONL and p50
and p95 SVG files to the current directory. Times are per operation. The
SUM and top-N statements process the full table per operation.

Run `nix run .#benchmark-servers -- --queries 200 --repeat 3` as a normal
user for the four-engine Python comparison. It starts private Unix-socket
PostgreSQL and MariaDB instances under a fresh temporary directory. The
driver saves logs, JSONL and a comparison plot in a new results directory.
Its Python adapter timings measure a different interface than the C suite.

The checked-in native measurements are from a shared Linux host, running the
uploaded tree, this revision, and the host SQLite library sequentially. They
are warm, single-client reads. The Nix applications are supplied for repetition
on the target machine. The Nix applications were not executed on this host.

Host SQLite 3.53.1. Kernel 6.18.64, x86_64.
