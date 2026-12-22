# Tests

All the suites are Makefile targets. They need a C89 compiler, GNU Make
and Python 3 with its `sqlite3` module (SQLite is only a test oracle,
never a dependency of the engine). psql, pgbench and psycopg are used
where they are installed; the tests that need them say so and skip.

| command | what it runs |
| --- | --- |
| `make test-release-core` | A focused portable-storage, graph, SQL/JSON, KV, native ANN, and loopback replication gate. See the scope below. |
| `make test` | The C suites. `test-db` makes hundreds of millions of checks through the C API, many of them with an allocation failure injected at each allocation in turn. `test-sqlcli` checks the SQL/CLI layer, and `test-sort-io`, `test-snapshot-io`, `test-live-io` and `test-wal-crash` check storage faults and crashes, simulated by wrapping fsync, writes, truncation and renames. Then the header check, `examples/demo.sql` and `examples/embedded.c`. |
| `make test-differential` | Randomized suites that compare dsadb's answers with SQLite's or with exact Python models (joins, grouping, windows, indexes, constraints, triggers, periods, regular expressions, intervals and more), then `make test-python`. |
| `make test-python` | The Python module, the server over PostgreSQL's protocol, the CQL front end and Cassandra's protocol, MDX over cubes against a model in Python, sessions side by side under every scheduler and isolation level, replication and point-in-time recovery, the change stream under seeded [failures](#failure-simulation), monitoring, parallel scans and the buffer pool. Last, the shell (`tests/shell.py`): scripts and their output, the terminal side through a pseudo-terminal (prompts, history, Ctrl-C, Tab, Ctrl-R, paste), connections with each password method and TLS, and, where psql is installed, the same scripts through psql with the output compared byte for byte. |
| `./scripts/sanitize.sh` | The engine and DSA built with AddressSanitizer and UndefinedBehaviorSanitizer (leak detection on), then the C suites and a selection of the Python ones against the instrumented library. |
| `make test-torture` | The C suites and `test-differential` again with `DSADB_EVICT_TORTURE=1`: every database gets a buffer pool and evicts every row it can at every statement, so every read path meets evicted rows. |
| `make test-profile` | Builds the smallest [build profile](build-profiles.md) (`OMIT` with every item) into `build/profile-min` and runs `tests/build_profile.sh`: the core engine answers and every left-out feature fails with SQLSTATE `0A000`. |
| `nix flake check` | Builds the package in the Nix sandbox, whose check phase runs `make test test-differential`. |

## Release report

Run this in a clean checkout after `make deps`, as a non-root account
on a disposable runner. For an offline archive with the dependency
already present, use `make -C deps/dsa`. Use a new output directory on
each run.

```sh
python3 scripts/release_check.py --jobs 4 --output build/release-report \
  --jdbc /path/to/postgresql-42.7.13.jar --jdbc /path/to/postgresql-42.7.15.jar
```

The runner asks Make to expand the standard Python recipes. Each
script gets its own exit code and log, so a failed server test cannot
hide a later failure. The runner also checks their prerequisite suites,
the core and hybrid targets, a full → minimal → full build in one
directory, worker startup after a simulated fork guard failure, each
supplied JDBC driver, real Debezium recovery and the Nix flake.
`report.json` includes the checks, explicit skip messages, build flags,
and binary and JDBC jar digests. Any failure, missing JDBC or Nix
check, or reported skip leaves the result incomplete and returns a
nonzero exit code. This separate report preserves the default behavior
of optional checks in `make test-differential`.

For full coverage supply Java, JPype, pydbzengine, psycopg, PostgreSQL
server and client tools, OpenSSL, Arrow and Polars, the Cassandra Python
driver and cqlsh. Use a host with loopback, Unix sockets and access to
the test processes' own file descriptors. Some fixtures use temporary
servers with trust authentication. A check which has no explicit skip
message can require additional verification. The report does not
certify third-party frameworks or the full roadmap.

For targeted runs use `make test-paged-undo`, `make test-fork-guard`,
`make test-debezium-resume` and `make test-jdbc JDBC_JAR=/path/to/driver.jar`.
The first two use the linker's --wrap option as the storage failure tests do.

## Core release gate

`make test-release-core` runs the capability report, standalone C and
SQL/CLI checks, named-graph catalog, traversal, metadata authorization
and property projection, GRAPH_TABLE invalidation, graph/JSON/vector
backup round trips, transactional index and foreign-key replay, paged
layout support/refusal, named dump publication, integer map and
cross-model regressions, JSON
oracles, and loopback TCP replication. Its fixtures use temporary stores, not `demo.db`. It
requires the Python module, Python's `sqlite3`, a writable temporary
directory, a filesystem which supports POSIX hard links, and loopback
socket permission. A test failure fails the target. For a list of the
actual tests, inspect the target in [Makefile](../Makefile).

For page-eviction regressions, also run the focused integration tests
with a writable temp directory and `DSADB_EVICT_TORTURE=1`:

```sh
make test-release-core
DSADB_EVICT_TORTURE=1 make test-graph-table test-multimodel-dump \
  test-graph-inspect test-graph-properties test-dump-expratomic \
  test-dump-constraints test-paged-expr test-paged-layout \
  test-atomic-indexed-restore test-atomic-fk-restore \
  test-json-array test-json-object test-json-format test-json-serialize \
  test-vector-ann test-vector-ann-python test-vector-roundtrip
```

Record the revision, build options, test commands, and any tests skipped.
Use the capability JSON below to record artifact hashes and sampled
features. This gate intentionally does not stand in for the full C and
differential suites, full ASan/UBSan, Nix builds, external clients, TLS,
cross-host failover or performance experiments.

## Capability and deployment report

Run `make test-conformance` for the metadata and SQL samples, the
standalone C example, the SQL/CLI suite, and a shell smoke test that
commits, rolls back, reopens and reads a paged snapshot. These gates use
temporary fixtures; they never open the repository's `demo.db`. The
PostgreSQL wire protocol, TLS, Nix packaging and performance are outside
this report; run the corresponding broader suites for them.

To save the same evidence in JSON (use the actual module filename):

```sh
python3 tests/conformance.py build/python/dsadb*.so --json --require-complete \
  --cli build/dsadb --embedded build/embedded --sqlcli build/test-sqlcli > capability.json
```

The version 2 report records a separate example for each top-level
feature declared supported. Examples run in fresh databases, check
exact results or SQLSTATE values and report the assertion count.
`supported_without_sample_probe` lists new declarations needing tests.
Examples cover selected behavior within each feature. They cannot
establish full standards compliance.

With only the module, the four deployment gates show `not_run` and
the report status is `incomplete`. Use `--require-complete` to exit
nonzero on an incomplete run, as `make test-conformance` does. Failed
assertions always cause a nonzero exit.

## Reliability checks

The server fixtures normally exercise TCP and Unix sockets. Set
`DSADB_TEST_TCP=1` on hosts without Unix sockets. This explicitly
omits local trust, local TLS exemption and socket connection checks.
The private PostgreSQL subscription and foreign key clusters then
require a generated password over loopback. Missing optional drivers
can still skip parts of the broader suites.

- `make test-arrow-stream` tests the C stream directly on LP64, including
  split batches, array ownership and an error after partial delivery.
- `make test-spill-sealing` uses GNU linker wrapping in a test executable
  to inspect anonymous files before close. It checks the marker in a
  plain run and its absence under encryption, without polling `/proc`.
- `make test-debezium-resume` interrupts the connector before, during and
  after a SQLite sink transaction. A raw delivery log, an applied-mutation
  ledger and final rows are checked independently. The fixture uses
  unique revisions to distinguish repeated mutations. Production sinks
  need their own stable identities. LSNs alone can repeat within a large
  commit. This integration requires Java, pydbzengine and psycopg.
- `python3 tests/pgoutput.py build/dsadb` checks a first slot across
  restart before any flush, out-of-range feedback and catalog text
  boundaries. PostgreSQL subscription checks also need initdb and psycopg.

## The sanitizers

```sh
make deps                              # fetch and build the pinned DSA revision
./scripts/sanitize.sh
DSA_DIR=../dsa ./scripts/sanitize.sh   # with an existing DSA checkout
```

The script respects `ASAN_OPTIONS` and `UBSAN_OPTIONS`. It needs a
writable DSA source tree, including inside a Nix shell: the archive in
the Nix store is not an instrumented build.

## Failure simulation

```sh
make test-simulation                                   # eight seeds
python3 tests/simulation.py build/libdsadb.so 200 1    # two hundred
python3 tests/simulation.py build/libdsadb.so --replay /tmp/dsadb-simulation-7.json --shrink
```

`tests/simulation.py` drives a primary and two replicas in one process
through the change stream, under a schedule drawn from a seed:
statements on the primary, alone and in blocks committed or rolled
back; a network to each replica that drops, doubles and swaps records,
and is cut off for a while; and crashes, a replica or the primary
closed and opened again from its directory at any step. A replica
applies only the next serial: a gap is refused with 55000 and the
replica asks again from its own serial, as a reconnected one does, and a
duplicate is passed over. After every event each replica holds exactly
what the primary held at its serial and refuses writes, and a reopened
database holds what it held; once the network heals, every replica
holds what the primary holds.

The schedule is made as the run goes and kept: a failing seed writes
its events to a file and prints the command that replays it, exactly.
With `--shrink` the replay first removes events, halves, then quarters,
down to single ones, for as long as the same kind of failure stays, and
prints the minimal history it found: a failure planted on one statement
shrank from 44 events to that one. Eight seeds run in `make test-python`
in about a second (7281 checks); sixty seeds made 54293 checks, through
779 crashes, 293 gaps and 203 duplicates.

## Benchmarks

The benchmarks measure; they are not tests. `make bench` runs a small
checked index-against-scan microbenchmark (`./build/bench 10000 10000`
repeats it). The complete benchmark, against SQLite, PostgreSQL and
MariaDB, is described in [performance.md](performance.md#the-complete-benchmark)
and [bench/README.md](../bench/README.md).

## TCP-only replication smoke

`make test-server-tcp` launches two same-host servers, binds only to
`127.0.0.1`, disables Unix-domain sockets, and uses the built DSADB shell
as the PostgreSQL-protocol client. It needs Python and permission to bind
loopback TCP. It does not need psycopg, psql, or an external server.

The smoke checks a base backup, read-only hot standby, commit/replay
agreement, recovery after standby restart, explicit promotion, and the
promoted database reopening independently after a forced process exit.
A graph created after the standby starts must still protect its vertex
table after both promotion and recovery. The source and promoted copy
are deliberately allowed to diverge in the test. This is not a failover
fencing, TLS, cross-host replication, or SQL protocol conformance test.
The same target deliberately forks two disposable stores, rewinds the stopped
former primary, confirms its abandoned graph and row changes are gone, and
checks the old primary receives new commits as a standby. It also checks a
second rewind is a no-op. It logically dumps the recovered store to a
fresh database and checks a nonowner's row policy over TCP. A second
restore with a late error must roll back earlier data and graph DDL
when imported with `-1 -v ON_ERROR_STOP=1`. The supported expression-index
case also verifies a unique lookup and a duplicate-key rejection after
logical restore. A separate two-peer transaction creates a table and
expression indexes before inserting rows; the standby must see both
surviving indexes and their rows, but not a savepoint-rolled-back index.
Three concurrent native-client readers also check that a two-table ledger
moves through complete committed prefixes, never sees rolled-back rows,
and has the exact final row set after the replica reopens.
The rewind-and-restore fixture also checks declared graph properties,
mapped-column denial, RLS visibility and property-column dependencies.
A separate standby receives late UNIQUE and FOREIGN KEY records after
earlier row changes, then enforces the keys and a cascading delete
after promotion; a failed constraint transaction does not advance WAL.
No real database is rewound.
Use the full server suite for the other checks.
