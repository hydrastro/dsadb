# dsadb

An embedded relational database in strict C89, built on
[dsa](https://github.com/hydrastro/dsa). One library keeps a database in
memory or durably in a directory (write-ahead log, pages, checkpoints),
spills past memory into a buffer pool, and speaks most of SQL:2023's
relational language. The same library is a command-line tool, a Python
module, and a server that PostgreSQL's clients connect to.

> **Status:** young (the first commit is from December 2026) and not yet
> proven in production. The test suites are extensive (see
> [Tests](#tests)); keep another copy of data you cannot lose.

## Quick start

With Nix, no checkout needed:

```sh
nix run github:hydrastro/dsadb -- -e "SELECT 1 + 2 * 3 AS result"
```

With Make (this fetches and builds the pinned dsa revision first):

```sh
git clone https://github.com/hydrastro/dsadb && cd dsadb
make deps && make -j4
./build/dsadb -e "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);
                  INSERT INTO t VALUES (1, 'ann'); SELECT * FROM t"
```

A durable database is a directory; every commit is synced:

```sh
./build/dsadb --database shopdb < shop.sql            # create it from a dump (PostgreSQL's and MySQL's load too)
./build/dsadb --database shopdb -e "SELECT count(*) FROM orders"
./build/dsadb --database big --memory-limit 8GB --buffer-pool 2GB < load.sql   # larger than memory
```

As a server, for psql, libpq, psycopg, JDBC and pgbench:

```sh
./build/dsadb --database shopdb --serve --port 5433
psql -h 127.0.0.1 -p 5433 -c "SELECT count(*) FROM orders"
```

From Python (`make python`, or `nix build .#dsadb-python`):

```python
import dsadb
db = dsadb.connect(live="shopdb")                 # or dsadb.connect() for one in memory
db.execute("INSERT INTO t VALUES (?, ?)", (2, "bo"))
print(db.execute("SELECT * FROM t WHERE id > ?", (1,)))
```

From C, link `libdsadb` and follow [examples/embedded.c](examples/embedded.c);
the API is [include/db.h](include/db.h) and the guide is
[docs/embedding.md](docs/embedding.md).

## What is in it

**Storage** ([docs/storage.md](docs/storage.md))
- In memory, or durable in a live directory: write-ahead log, checkpoints,
  small commits sharing pages, a store that compacts itself. Snapshots as
  single files, read in place or loaded.
- A buffer pool for data larger than memory: rows leave for a heap file
  that DSA's pager caches under LRU, FIFO, CLOCK or SIEVE.
- SQL dumps, `COPY`, `LOAD DATA` and `INTO OUTFILE`.

**Transactions** ([docs/transactions.md](docs/transactions.md))
- READ COMMITTED, REPEATABLE READ (snapshot isolation) and SERIALIZABLE
  (serializable snapshot isolation), all beside other sessions.
- Pessimistic, optimistic or adaptive concurrency control, chosen per
  session; deadlocks detected, or avoided with NO_WAIT, WAIT-DIE or
  WOUND-WAIT.
- Row locks, advisory locks, two-phase commit, transactional DDL.

**SQL** ([docs/sql.md](docs/sql.md))
- Window functions, recursive queries with SEARCH and CYCLE, MERGE,
  LATERAL, grouping sets, MATCH_RECOGNIZE, delta tables.
- System-versioned and application-time tables, assertions, domains,
  triggers (INSTEAD OF too), SQL/PSM functions and procedures, cursors,
  sequences, generated columns, arrays and multisets, collations, named
  time zones, regular expressions.
- Full-text search, vectors, spatial functions, partitioned tables,
  materialized views, foreign tables, roles, privileges and row-level
  security.

**Compatibility** ([docs/compatibility.md](docs/compatibility.md))
- PostgreSQL's protocol, `pg_catalog`, `information_schema` and psql's
  `\d`; PostgreSQL's and MySQL's dumps load as they are written.
- Syntax and functions from PostgreSQL, MySQL, Oracle (CONNECT BY,
  PIVOT, format models) and others.

**Server and operations** ([docs/server.md](docs/server.md))
- `dsadb --serve`: SCRAM-SHA-256 passwords, TLS, group commit.
- Streaming replication with hot and synchronous standbys, archiving and
  point-in-time recovery, incremental base backups, rewinding an old
  primary, logical replication.
- `pg_stat_activity`, `pg_stat_statements`, cancelling and terminating,
  statement logs.

**Performance and tuning** ([docs/performance.md](docs/performance.md))
- What the engine trades off is a setting (`SET synchronous_commit`,
  `concurrency_control`, `join_collapse_limit`, ...); a build changes any
  default with `-DDSADB_DEFAULT_<NAME>=value`.
- Choose the structures: seven of DSA's hash maps for joins, grouping,
  DISTINCT and keys; a sorted array or one of six of DSA's trees for each
  index's ordered view.
- A cost-based join order from statistics, bitmap OR scans, column
  mirrors for aggregates, parallel scans, simple queries at the speed of
  prepared ones.

## Performance

On a 2-core VM in December 2026, through the Python module, with keys
drawn at random from 10,000 rows, against SQLite in memory and, for
durable commits, in WAL mode with `synchronous=FULL` (medians):

| operation | dsadb | SQLite |
| --- | --- | --- |
| point lookup | 0.5 µs | 1.0 µs |
| 100-row range | 11 µs | 20 µs |
| primary-key join | 0.6 µs | 1.2 µs |
| durable one-row commit | 43 to 58 µs | 106 to 121 µs |

Over the benchmark's 44 such comparisons dsadb was faster in all of them
in one run, and in all but one (within noise) in another. Past memory, on
400,000 rows of 300 bytes with a 64 MB limit and a 16 MB buffer pool
(SQLite with a 16 MB page cache), random lookups ran even (3.9 µs against
3.8), lookups of a hot 1% twice as fast (1.0 against 2.1), and the load
and full scans slower (1.5 s against 0.5, 0.18 s against 0.13).

Figures move with the machine. The benchmarks, against PostgreSQL and
MariaDB too, and every earlier measurement are in
[docs/performance.md](docs/performance.md); pgbench against PostgreSQL is
in [docs/server.md](docs/server.md).

## Tests

```sh
make test                  # the C suites: the C API, storage faults and crashes
make test-differential     # randomized comparisons with SQLite and Python models, then the Python suites
./scripts/sanitize.sh      # the same under AddressSanitizer and UndefinedBehaviorSanitizer
make test-torture          # again, with every row evicted at every statement
nix flake check            # the Nix build, which runs make test test-differential
```

What each suite covers is in [docs/testing.md](docs/testing.md).

## Documentation

| guide | what it covers |
| --- | --- |
| [docs/building.md](docs/building.md) | Nix and Make builds, the demos, snapshots |
| [docs/sql.md](docs/sql.md) | the SQL language |
| [docs/compatibility.md](docs/compatibility.md) | PostgreSQL's, MySQL's and other engines' SQL, drivers and tools |
| [docs/transactions.md](docs/transactions.md) | isolation levels, schedulers, locks |
| [docs/storage.md](docs/storage.md) | live directories, snapshots, the buffer pool, dumps |
| [docs/server.md](docs/server.md) | the server, replication, backups, monitoring |
| [docs/performance.md](docs/performance.md) | settings, structures, the optimizer, benchmarks |
| [docs/embedding.md](docs/embedding.md) | the C API, Python, SQL/CLI, how DSA is used |
| [docs/testing.md](docs/testing.md) | the test suites |
| [docs/architecture.md](docs/architecture.md) | the modules and their boundaries |
| [docs/live-storage.md](docs/live-storage.md), [docs/snapshot-format.md](docs/snapshot-format.md) | the on-disk formats |
| [docs/roadmap.md](docs/roadmap.md) | what is still open |

## Layout

```text
src/              the engine, the command line and the server
include/          db.h (the C API) and sqlcli.h (SQL/CLI)
bindings/python/  the Python module
tests/            C and Python suites
bench/            benchmarks against SQLite, PostgreSQL and MariaDB
examples/         SQL scripts and an embedding example
scripts/          fetching dsa, the sanitizer run, table generators
docs/             the guides above
```

## License

See [LICENSE](LICENSE). Code ported from PostgreSQL keeps the PostgreSQL
License, quoted with the other third-party notices in
[DEPENDENCIES.md](DEPENDENCIES.md).
