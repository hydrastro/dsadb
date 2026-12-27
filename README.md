<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo-dark.svg">
  <img src="docs/images/logo-light.svg" alt="dsadb" width="296">
</picture>

**An embedded multi-model database in strict C89, built on [dsa](https://github.com/hydrastro/dsa).**
SQL:2023, graphs, documents, wide columns, cubes and key-value maps over the
same rows, in memory or durable on disk, larger than memory when it has to
be, and fluent in PostgreSQL's wire protocol.

[Quick start](#quick-start) · [Features](#what-is-in-it) · [Performance](#performance) ·
[Documentation](#documentation)

![dsadb's shell on a database: a table created, a million rows inserted, grouped with a window function, described with \d and looked up by key](docs/images/shell.gif)

## Why dsadb

- **One engine, many models.** SQL, GQL on property graphs, CQL with
  Cassandra's protocol, MongoDB's document calls with its protocol, MDX on cubes,
  key-value maps and Redis's protocol all compile into the same plans, over the same rows,
  indexes and transactions. A change made through one is there for the
  others at once.
- **Fast.** Queries compile to bytecode that runs over dsa's hash maps, trees
  and vectors. In the complete benchmark it answers faster than SQLite in 83
  of 84 queries, and than PostgreSQL and MariaDB in every one.
- **Durable.** A live database is a directory: a write-ahead log synced at
  every commit, checkpoints, compaction in the background while you go on
  writing, and recovery that is tested by crashing it. Encrypted page by
  page and compressed, if you ask.
- **Larger than memory.** Past its memory limit, rows move to a heap file
  that a buffer pool caches under LRU, FIFO, CLOCK or SIEVE. A paged writer
  commits small transactions to indexed stores of any size, keeps its recent
  changes in an LSM-style tail written out by a background process, and
  spills transactions larger than memory to disk.
- **Fluent.** Most of SQL:2023's relational language, from window functions
  and recursive queries to MATCH_RECOGNIZE, temporal tables and SQL/PSM;
  JSONB with PostgreSQL's jsonpath, and vectors with HNSW indexes.
- **Speaks PostgreSQL.** psql, libpq, psycopg, JDBC and pgbench connect to
  `dsadb --serve`; PostgreSQL's and MySQL's dumps load as they are written,
  and PostgreSQL's subscribers and Debezium follow its logical replication.
- **A shell of its own.** `dsadb shop` opens psql's shell on the database,
  with no server; `dsadb postgresql://...` takes it to any PostgreSQL server.
  Its output is psql's byte for byte, from `\x` to `\d+`, with history,
  Tab completion and colors, and without readline or libpq.
- **Tunable to the bone.** Every trade-off is a setting, with a build-time
  default: seven hash maps and seven ordered structures to choose from,
  pessimistic, optimistic or adaptive concurrency control per session, row
  or column storage per table, commits synced at once or a moment later.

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

Serve it to PostgreSQL's clients, the shell among them, and to Cassandra's:

```sh
./build/dsadb --database shopdb --serve --port 5433 --cql-port 9042
./build/dsadb -h localhost -p 5433 -d shopdb               # or psql, with the same options
```

<p align="center">
  <img src="docs/images/cql.gif" alt="Cassandra's cqlsh on dsadb's CQL port: a keyspace, a table in clustering order, rows inserted with a TTL, a set updated and write times read back, then the same rows from SQL over PostgreSQL's protocol" width="820">
</p>

The same rows answer every language, in the same shell:

```sql
CREATE TABLE person(id INT PRIMARY KEY, name TEXT, age INT);
CREATE TABLE knows(id INT PRIMARY KEY, a INT, b INT);
CREATE PROPERTY GRAPH friends
  VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name, age))
  EDGE TABLES (knows KEY (id) SOURCE KEY (a) REFERENCES person (id)
               DESTINATION KEY (b) REFERENCES person (id) LABEL knows);
INSERT INTO person VALUES (1, 'ann', 34), (2, 'bob', 29), (3, 'cy', 41);
INSERT INTO knows VALUES (1, 1, 2), (2, 2, 3);

USE friends
MATCH (a {name: 'ann'})-[:knows]->{1,3}(b) RETURN b.name, b.age;   -- GQL: bob and cy

db.createCollection("events");                                     -- MongoDB's calls
db.events.insertOne({kind: "login", user: "ann"});
SELECT JSON_VALUE(doc, '$.kind') FROM events;                      -- the same rows, in SQL
```

<p align="center">
  <img src="docs/images/models.gif" alt="dsadb's shell: two tables walked as a property graph with GQL, a sales table answered as a cube with MDX, notes stored with MongoDB's calls, and one SQL join over all of them" width="820">
</p>

Or embed it: link `libdsadb` from C ([examples/embedded.c](examples/embedded.c),
[include/db.h](include/db.h)), or import the Python module (`make python`, or
`nix build .#dsadb-python`), which also hands rows to pyarrow, polars and
pandas as Arrow streams:

![Python: a million rows of about 200 MB loaded into a database limited to 64 MB of memory, then counted and looked up](docs/images/python.gif)

Build the standalone C library with `nix build .#dsadb-embedded`.

For stores much larger than memory, [`--compact-paged`](docs/paged-writer.md#offline-migration-and-compaction)
builds an index on a closed live directory; `--database DIR --paged-write`
then commits small transactions under a memory limit, readers in other
processes open the same directory, and `VACUUM` on the writer
[compacts online](docs/paged-writer.md#online-compaction) while they keep
the files they opened.

## What is in it

| Area | What you get |
| --- | --- |
| **Storage** | In memory, or durable in a live directory: write-ahead log, checkpoints, small commits sharing pages, compaction in the background while the writer commits. Encryption at rest, page by page (ChaCha20-Poly1305), with keys changed in place; data files compressed (LZ4). Snapshots as single files, queried in place or loaded. A buffer pool for data larger than memory, and a paged writer for indexed stores of any size, its recent changes in durable runs merged as they grow. SQL dumps, `COPY`, `LOAD DATA`, `INTO OUTFILE`, Arrow streams in and out. [More](docs/storage.md) |
| **Transactions** | READ COMMITTED, REPEATABLE READ (snapshot isolation) and SERIALIZABLE (serializable snapshot isolation), all beside other sessions. Pessimistic, optimistic or adaptive concurrency control; deadlocks detected, or avoided with NO_WAIT, WAIT-DIE or WOUND-WAIT. Row and advisory locks, savepoints, two-phase commit whose prepared transactions wait on disk, transactional DDL, and one transaction across every model. [More](docs/transactions.md) |
| **SQL** | Window functions, recursive queries with SEARCH and CYCLE, MERGE, LATERAL, grouping sets, MATCH_RECOGNIZE, delta tables. System-versioned and application-time tables, ledger tables, assertions, domains, triggers, SQL/PSM functions and procedures, cursors, sequences, generated columns, arrays and multisets, collations, named time zones, regular expressions. Full-text search, JSON and JSONB with PostgreSQL 16's jsonpath, vectors with HNSW indexes, spatial functions, partitioned tables, materialized views kept incrementally, foreign tables, roles, privileges and row-level security. [More](docs/sql.md) |
| **Graphs** | Property graphs over ordinary tables: SQL/PGQ's `GRAPH_TABLE` and [GQL](docs/gql.md), with quantified paths, data changes, and shortest paths searched natively over a compressed adjacency. Graph analytics from C and Python: paths, components, closures, partitions, nearest vertices and topological rounds. [More](docs/property-graphs.md) |
| **Other models** | [CQL](docs/cql.md) with Cassandra's native protocol: keyspaces, clustering order, counters, collections, tuples, user types, static columns, write times and TTLs for each cell and collection element; DataStax's driver and cqlsh connect. MongoDB's [document calls](docs/documents.md) compiled into SQL, and its wire protocol, so pymongo connects. [MDX](docs/mdx.md) on cubes declared over star schemas, answered from the tables or from aggregates kept up to date. Ordered [key-value maps](docs/integer-maps.md) with expiry and atomic batches, and [Redis's protocol](docs/redis.md) for redis-cli and Redis's clients: strings, hashes, lists, sets, sorted sets, transactions, blocking pops and publish/subscribe, in tables SQL reads. |
| **Shell** | psql's shell, embedded or connected: aligned, expanded, unaligned and CSV output identical to psql's, `\d` and its kin, `\x`, `\timing`, `\watch`, `\copy`, `\gset`, variables, a pager. A line editor with history, reverse search, Tab completion, highlighting and bracketed paste. SCRAM, md5 and TLS connections to dsadb or PostgreSQL; Ctrl-C cancels on the server. [More](docs/shell.md) |
| **Compatibility** | PostgreSQL's protocol, `pg_catalog`, `information_schema` and psql's `\d`. Cassandra's protocol for its drivers. PostgreSQL's and MySQL's dumps; syntax and functions from PostgreSQL, MySQL, Oracle (CONNECT BY, PIVOT, format models) and others. [More](docs/compatibility.md) |
| **Server** | SCRAM-SHA-256 passwords, TLS, group commit; the sockets on I/O threads, and reads and slow writes on engine threads, each with a copy of the database. Streaming replication with hot and synchronous standbys, automatic failover, archiving and point-in-time recovery, incremental base backups, rewinding an old primary. Logical replication through `pgoutput`, which PostgreSQL's subscribers and Debezium follow. `pg_stat_activity`, `pg_stat_statements`, cancelling and terminating, statement logs. [More](docs/server.md) |
| **Tuning** | Runtime settings for what the engine trades off, and build-time defaults for all of them (`-DDSADB_DEFAULT_<NAME>=value`). A cost-based join order from statistics, bitmap OR scans, column mirrors for aggregates, parallel scans, simple queries at the speed of prepared ones. Smaller builds leave out graphs, vectors, text search and more (`make OMIT=...`). [More](docs/performance.md) |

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
are in [docs/performance.md](docs/performance.md#benchmark-results). Each
benchmark below checks its answers and writes a report:

| Run | What it measures |
| --- | --- |
| `nix run .#benchmark-quick` | seven read workloads on dsadb, SQLite, PostgreSQL and MariaDB |
| `nix run .#benchmark-durable` | committed write batches, synced |
| `nix run .#benchmark-hybrid -- --quick` | [hybrid search](docs/hybrid-search.md) (range, text and point indexes intersected) against single-index plans |
| `nix run .#benchmark-window-hybrid -- --matrix` | regional totals and [nearest matches per region](docs/hybrid-search.md#nearest-matches-per-region) across point updates |
| `nix run .#benchmark-indexed` | [indexed snapshots](docs/indexed-snapshots.md) against paged ones: reopen time, memory and size |
| `nix run .#benchmark-live-index` | [live indexed recovery](docs/live-index.md) against replay, on dense and shuffled keys |
| `nix run .#benchmark-paged-writer` | [paged writes](docs/paged-writer.md) against the resident writer |
| `nix run .#benchmark-paged-spill` | commits and rollbacks of [transactions larger than memory](docs/paged-writer.md#transactions-larger-than-the-memory-limit) |
| `nix run .#benchmark-live-views` | how [paged readers](docs/live-views.md) in other processes affect the writer |
| `nix run .#benchmark-ranges` | [ordered scans](docs/live-index.md#ordered-scan-benchmark) forward and back, before and after updates |
| `nix run .#benchmark-kv` | [key-value maps](docs/integer-maps.md) against SQL, and [atomic batches](docs/integer-maps.md#atomic-batches) |
| `nix run .#benchmark-expiry` | [deadline-aware reads](docs/integer-maps.md#key-expiry) and their cleanup |

## Documentation

**Start here**

| Guide | What it covers |
| --- | --- |
| [Building](docs/building.md) | Nix and Make builds, the demos, snapshots |
| [Shell](docs/shell.md) | the interactive shell, on a database or a server |
| [SQL](docs/sql.md) | the language, statement by statement |
| [Embedding](docs/embedding.md) | the C API, Python (Arrow streams too), SQL/CLI, how dsa is used |
| [Compatibility](docs/compatibility.md) | PostgreSQL's, MySQL's and other engines' SQL, drivers and tools |
| [Server](docs/server.md) | the server, replication, failover, backups, two-phase commit, monitoring |

**Models**

| Guide | What it covers |
| --- | --- |
| [One transaction, every model](docs/multimodel.md) | how the models share rows, indexes and transactions |
| [GQL](docs/gql.md) and [property graphs](docs/property-graphs.md) | queries and data changes over graphs declared on tables |
| [Graph analytics](docs/graph-api.md) | paths, [components](docs/graph-components.md), [closures](docs/graph-closures.md), [partitions](docs/graph-partition.md), [nearest vertices](docs/graph-nearest.md) and [topology](docs/graph-topology.md), from C and Python |
| [CQL](docs/cql.md) | Cassandra's query language and native protocol, for Cassandra's drivers |
| [Documents](docs/documents.md) | MongoDB shell calls as statements: `db.users.find({age: {$gte: 30}})`, compiled into SQL; MongoDB's drivers on `--mongo-port` |
| [Redis](docs/redis.md) | Redis's protocol on `--redis-port`: redis-cli and redis-py keep their keys in tables, with MULTI/EXEC/WATCH, blocking pops and PUBLISH bridged to LISTEN/NOTIFY |
| [JSON](docs/sql-json.md) | JSON text, SQL/JSON's constructors and JSONB with jsonpath |
| [MDX](docs/mdx.md) | OLAP cubes over star schemas, MDX queries and `DRILLTHROUGH` to the fact rows |
| [Key-value maps](docs/integer-maps.md) | C and Python access to integer, text, binary, JSON and numeric values: ordered scans, range deletion, atomic batches and [UTC expiry](docs/integer-maps.md#key-expiry) |
| [Hybrid search](docs/hybrid-search.md) and [vectors](docs/vector-ann.md) | range, text, spatial and vector search, plans and benchmarks |

**Storage and scale**

| Guide | What it covers |
| --- | --- |
| [Storage](docs/storage.md) | live directories, snapshots, the buffer pool, encryption, compression, dumps |
| [Transactions](docs/transactions.md) | isolation levels, schedulers, locks |
| [Paged writes](docs/paged-writer.md) | small transactional writes to large indexed stores, durable runs, compaction, transactions larger than memory |
| [Live views](docs/live-views.md) | concurrent paged readers, a single paged writer, checkpoint pressure and WAL limits |
| [Live indexes](docs/live-index.md) and [indexed snapshots](docs/indexed-snapshots.md) | indexed vacuum, rebuilds, replay, lazy opens and bulk lookups |
| [Paged secondary keys](docs/paged-secondary.md) | experimental equality, ranges, IN lists, text search and UNIQUE checks on paged tables |
| [Formats](docs/live-storage.md) | the live directory and the [snapshot format](docs/snapshot-format.md) |

**Inside**

| Guide | What it covers |
| --- | --- |
| [Performance](docs/performance.md) | settings, structures, the optimizer, benchmarks |
| [Engines and costs](docs/engines.md) | `dsadb_engines`: the engines behind every model, and the cost units the planner weighs them in |
| [Architecture](docs/architecture.md) | the modules and their boundaries |
| [Identity](docs/identity.md) | how row IDs, stream positions and stores keep their identity across writes, rewrites and forks |
| [Build profiles](docs/build-profiles.md) | `make OMIT=...`: builds without GQL, graph search, periods, spatial, text, vectors or key-value |
| [Tests](docs/testing.md) | the test suites and the release gate |
| [Roadmap](docs/roadmap.md) | what each area does now, and the little that is left |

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
src/              the engine, the command line, the shell and the servers
include/          db.h (the C API), db_arrow.h and sqlcli.h (SQL/CLI)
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
