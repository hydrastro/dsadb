<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo-dark.svg">
    <img src="docs/images/logo-light.svg" alt="dsadb" width="296">
  </picture>
</p>

<p align="center">
  <b>An embedded relational database in strict C89, built on <a href="https://github.com/hydrastro/dsa">dsa</a>.</b><br>
  In memory or durable on disk, larger than memory when it has to be,<br>
  fluent in SQL:2023 and in PostgreSQL's wire protocol.
</p>

<p align="center">
  <a href="#quick-start">Quick start</a> ·
  <a href="#what-is-in-it">Features</a> ·
  <a href="#performance">Performance</a> ·
  <a href="#documentation">Documentation</a>
</p>

<p align="center">
  <img src="docs/images/shell.gif" alt="dsadb's shell on a database: a table created, a million rows inserted, grouped with a window function, described with \d and looked up by key" width="820">
</p>

## Why dsadb

- **Fast.** Queries compile to bytecode that runs over dsa's hash maps, trees
  and vectors. In the complete benchmark it answers faster than SQLite in 83
  of 84 queries, and than PostgreSQL and MariaDB in every one.
- **Durable.** A live database is a directory: a write-ahead log synced at
  every commit, checkpoints, a store that compacts itself, and recovery that
  is tested by crashing it.
- **Larger than memory.** Past its memory limit, rows move to a heap file
  that a buffer pool caches under LRU, FIFO, CLOCK or SIEVE.
- **Fluent.** Most of SQL:2023's relational language, from window functions
  and recursive queries to MATCH_RECOGNIZE, temporal tables and SQL/PSM.
- **Speaks PostgreSQL.** psql, libpq, psycopg, JDBC and pgbench connect to
  `dsadb --serve`; PostgreSQL's and MySQL's dumps load as they are written.
- **A shell of its own.** `dsadb shop` opens psql's shell on the database,
  with no server; `dsadb postgresql://...` takes it to any PostgreSQL server.
  Its output is psql's byte for byte, from `\x` to `\d+`, with history,
  Tab completion and colors, and without readline or libpq.
- **Tunable to the bone.** Every trade-off is a setting: seven hash maps and
  seven ordered structures to choose from, and pessimistic, optimistic or
  adaptive concurrency control per session.

## Quick start

With Nix, no checkout needed:

```sh
nix run github:hydrastro/dsadb                # the shell, on a database in memory
nix run github:hydrastro/dsadb -- -e "SELECT 1 + 2 * 3 AS result"
```

With Make (this fetches and builds the pinned dsa revision first):

```sh
git clone https://github.com/hydrastro/dsadb && cd dsadb
make deps && make -j4
./build/dsadb -e "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);
                  INSERT INTO t VALUES (1, 'ann'); SELECT * FROM t"
```

A durable database is a directory, and every commit is synced. Give the
directory to `dsadb` and you are in its shell:

```sh
./build/dsadb shopdb -f shop.sql                           # load a dump (PostgreSQL's and MySQL's too)
./build/dsadb shopdb                                       # the shell: \d, \x, \timing, Tab, history
./build/dsadb shopdb -At -c "SELECT count(*) FROM orders"  # scripts, as with psql
```

Serve it to PostgreSQL's clients, the shell among them:

```sh
./build/dsadb --database shopdb --serve --port 5433
./build/dsadb -h localhost -p 5433 -d shopdb               # or psql, with the same options
```

Or embed it: link `libdsadb` from C ([examples/embedded.c](examples/embedded.c),
[include/db.h](include/db.h)), or import the Python module (`make python`, or
`nix build .#dsadb-python`):

<p align="center">
  <img src="docs/images/python.gif" alt="Python: a million rows of about 200 MB loaded into a database limited to 64 MB of memory, then counted and looked up" width="820">
</p>

Build the standalone C library with `nix build .#dsadb-embedded`.
Run `nix run .#benchmark-hybrid -- --quick` for a checked [hybrid search
comparison](docs/hybrid-search.md) and latency plot. Hybrid search, which
intersects range, text and point indexes, is on by default
(`SET hybrid_search = off` compares against single-index plans).
Use `nix run .#benchmark-window-hybrid -- --matrix` to check regional
totals and measure memory and CPU time across point updates. Pass
`--selectivity` to compare [nearest matches per region](docs/hybrid-search.md#nearest-matches-per-region)
across different price ranges and map areas.

Run `nix run .#benchmark-indexed` to compare [indexed snapshots](docs/indexed-snapshots.md)
with ordinary paged snapshots. The report includes a plot of reopen time,
peak engine memory and file size.

Run `nix run .#benchmark-live-index` to compare [live indexed recovery](docs/live-index.md)
with ordinary replay before and after updates. The report includes both dense
and shuffled primary keys, verified queries, SVG plots and raw timings.

Run `nix run .#benchmark-paged-writer` to compare [paged writes](docs/paged-writer.md)
with the resident writer. The offline report plots elapsed time and peak
memory for the same durable transaction on identical indexed databases.

Run `nix run .#benchmark-paged-spill` to compare commit and rollback for
[transactions larger than memory](docs/paged-writer.md#transactions-larger-than-the-memory-limit).
The report separates staging time, completion time, engine memory and temporary writes.

Run `nix run .#benchmark-kv` to compare [integer maps](docs/integer-maps.md)
with SQL for single and batch reads, put and compare-exchange.
The report also compares autocommit with [atomic batches](docs/integer-maps.md#atomic-batches)
and verifies each synchronous write stream on reopen.

Run `nix run .#benchmark-expiry` to compare [deadline-aware reads](docs/integer-maps.md#key-expiry)
with equivalent SQL and measure ordered cleanup on resident and paged writers.

Run `nix run .#benchmark-ranges` to measure [ordered scans](docs/live-index.md#ordered-scan-benchmark)
over sequential and shuffled keys. The offline report compares forward
and reverse reads before and after live updates and deletes.

Run `nix run .#benchmark-live-views` to see how [concurrent paged readers](docs/live-views.md)
affect the writer. The offline report plots WAL growth and measures update latency,
deferred checkpoints and the time to drain the WAL after readers close.

On a closed live directory, [`--compact-paged`](docs/paged-writer.md#offline-migration-and-compaction)
builds the first index or merges committed changes into a fresh base.
Then use `--database DIR --paged-write` for small writes under a memory limit;
`VACUUM` on that writer [compacts online](docs/paged-writer.md#online-compaction)
while readers keep the files they opened.

## What is in it

| Area | What you get |
| --- | --- |
| **Storage** | In memory, or durable in a live directory: write-ahead log, checkpoints, small commits sharing pages, compaction. Encryption at rest, page by page (ChaCha20-Poly1305), with keys changed in place; data files compressed (LZ4). Snapshots as single files, queried in place or loaded. A buffer pool for data larger than memory. SQL dumps, `COPY`, `LOAD DATA`, `INTO OUTFILE`. [More](docs/storage.md) |
| **Transactions** | READ COMMITTED, REPEATABLE READ (snapshot isolation) and SERIALIZABLE (serializable snapshot isolation), all beside other sessions. Pessimistic, optimistic or adaptive concurrency control; deadlocks detected, or avoided with NO_WAIT, WAIT-DIE or WOUND-WAIT. Row and advisory locks, two-phase commit, transactional DDL. [More](docs/transactions.md) |
| **SQL** | Window functions, recursive queries with SEARCH and CYCLE, MERGE, LATERAL, grouping sets, MATCH_RECOGNIZE, delta tables. System-versioned and application-time tables, assertions, domains, triggers, SQL/PSM functions and procedures, cursors, sequences, generated columns, arrays and multisets, collations, named time zones, regular expressions. Full-text search, vectors, spatial functions, partitioned tables, materialized views kept incrementally, foreign tables, roles, privileges and row-level security. [More](docs/sql.md) |
| **Shell** | psql's shell, embedded or connected: aligned, expanded, unaligned and CSV output identical to psql's, `\d` and its kin, `\x`, `\timing`, `\watch`, `\copy`, `\gset`, variables, a pager. A line editor with history, reverse search, Tab completion, highlighting and bracketed paste. SCRAM, md5 and TLS connections to dsadb or PostgreSQL; Ctrl-C cancels on the server. [More](docs/shell.md) |
| **Compatibility** | PostgreSQL's protocol, `pg_catalog`, `information_schema` and psql's `\d`. Cassandra's protocol for its drivers. PostgreSQL's and MySQL's dumps; syntax and functions from PostgreSQL, MySQL, Oracle (CONNECT BY, PIVOT, format models) and others. [More](docs/compatibility.md) |
| **Languages** | SQL, and over the same rows and transactions: [GQL](docs/gql.md) on property graphs, [CQL](docs/cql.md) with Cassandra's protocol and cell TTLs, MongoDB's [document calls](docs/documents.md), and [MDX](docs/mdx.md) on cubes declared over star schemas. |
| **Server** | SCRAM-SHA-256 passwords, TLS, group commit. Streaming replication with hot and synchronous standbys, archiving and point-in-time recovery, incremental base backups, rewinding an old primary, logical replication. `pg_stat_activity`, `pg_stat_statements`, cancelling and terminating, statement logs. [More](docs/server.md) |
| **Tuning** | Runtime settings for what the engine trades off, and build-time defaults for all of them (`-DDSADB_DEFAULT_<NAME>=value`). A cost-based join order from statistics, bitmap OR scans, column mirrors for aggregates, parallel scans, simple queries at the speed of prepared ones. [More](docs/performance.md) |

## Performance

The complete benchmark (`nix run .#benchmark-complete`) runs each kind of
query with keys drawn at random against SQLite, PostgreSQL and MariaDB, all
from Python, and checks that every engine returns the same answers. On
100,000 rows, dsadb in memory was faster than SQLite in memory in 83 of 84
queries (6.3 times on the geometric mean), than PostgreSQL in all 85 (11.4
times) and than MariaDB in all 84 (27.8 times). PostgreSQL and MariaDB answer
over a local socket, so part of their gap is the round trip.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/speedup-dark.svg">
  <img src="docs/images/speedup-light.svg" alt="How many times faster dsadb answers each kind of query than SQLite, PostgreSQL and MariaDB" width="820">
</picture>

Synced to disk at every commit, a 100-row transaction took 2.9 ms, about half
of SQLite's time in WAL mode and well under PostgreSQL's and MariaDB's; a
one-row commit took 2.1 ms, between MariaDB's 1.9 and PostgreSQL's 2.4.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/durable-dark.svg">
  <img src="docs/images/durable-light.svg" alt="Median latency of a one-row commit and of a 100-row transaction for dsadb, SQLite, PostgreSQL and MariaDB" width="820">
</picture>

The numbers behind the charts, the C benchmark and the other measurements
are in [docs/performance.md](docs/performance.md#benchmark-results).

## Documentation

| Guide | What it covers |
| --- | --- |
| [Building](docs/building.md) | Nix and Make builds, the demos, snapshots |
| [Shell](docs/shell.md) | the interactive shell, on a database or a server |
| [SQL](docs/sql.md) | the language, statement by statement |
| [Compatibility](docs/compatibility.md) | PostgreSQL's, MySQL's and other engines' SQL, drivers and tools |
| [Transactions](docs/transactions.md) | isolation levels, schedulers, locks |
| [Paged writes](docs/paged-writer.md) | small transactional writes to large indexed stores, savepoints and recovery |
| [Integer maps](docs/integer-maps.md) | C and Python key-value access to integer, text, binary, JSON and numeric values: ordered scans, range deletion, atomic batches and [UTC expiry](docs/integer-maps.md#key-expiry) over SQL tables |
| [Live views](docs/live-views.md) | concurrent paged readers, a single paged writer, checkpoint pressure and WAL limits |
| [Live indexes](docs/live-index.md) | indexed vacuum, offline rebuild, WAL replay and bulk lookups |
| [Paged secondary keys](docs/paged-secondary.md) | experimental integer equality, ranges and IN lists, sparse edits, paged UNIQUE checks and benchmark |
| [Indexed snapshots](docs/indexed-snapshots.md) | lazy paged open, B+ tree probes, recovery and benchmark |
| [Storage](docs/storage.md) | live directories, snapshots, the buffer pool, dumps |
| [Server](docs/server.md) | the server, replication, backups, monitoring |
| [Performance](docs/performance.md) | settings, structures, the optimizer, benchmarks |
| [Hybrid search](docs/hybrid-search.md) | range, text, spatial and exact vector search, plans and benchmarks |
| [Embedding](docs/embedding.md) | the C API, Python, SQL/CLI, how dsa is used |
| [Tests](docs/testing.md) | the test suites |
| [Architecture](docs/architecture.md) | the modules and their boundaries |
| [Formats](docs/live-storage.md) | the live directory and the [snapshot format](docs/snapshot-format.md) |
| [GQL](docs/gql.md) | queries and data changes over property graphs, next to SQL |
| [Graph paths](docs/graph-paths.md) | batched minimum-hop paths and distances in C and Python, SQL multigraph reference and benchmarks |
| [Graph topology](docs/graph-topology.md) | native dependency rounds, blocked vertices and a deterministic cycle witness |
| [Engines and costs](docs/engines.md) | `dsadb_engines`: the engines behind every model, and the cost units the planner weighs them in |
| [Documents](docs/documents.md) | MongoDB shell calls as statements: `db.users.find({age: {$gte: 30}})`, compiled into SQL |
| [CQL](docs/cql.md) | Cassandra's query language: keyspaces, partitions and clustering order, counters, collections, Cassandra's tokens, and its native protocol for Cassandra's drivers |
| [MDX](docs/mdx.md) | OLAP cubes over star schemas: `CREATE CUBE` with stored and calculated measures, MDX queries (calculated members, named sets, slicers, `NON EMPTY`, over a hundred functions) answered by SQL over the tables, and `DRILLTHROUGH` to the fact rows |
| [Build profiles](docs/build-profiles.md) | `make OMIT=...`: builds without GQL, graph search, periods, spatial, text, vectors or key-value |
| [Roadmap](docs/roadmap.md) | what is still open |

## Tests

```sh
make test                  # the C suites: the C API, storage faults and crashes
make test-differential     # randomized comparisons with SQLite and Python models, then the Python suites
./scripts/sanitize.sh      # the same under AddressSanitizer and UndefinedBehaviorSanitizer
make test-torture          # again, with every row evicted at every statement
make test-profile          # the smallest build profile and its smoke test
nix flake check            # the Nix build, which runs make test test-differential
```

[docs/testing.md](docs/testing.md) says what each suite covers.

## Layout

```text
src/              the engine, the command line, the shell and the server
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
