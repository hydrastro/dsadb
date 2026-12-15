# Tests

All the suites are Makefile targets. They need a C89 compiler, GNU Make
and Python 3 with its `sqlite3` module (SQLite is only a test oracle,
never a dependency of the engine). psql, pgbench and psycopg are used
where they are installed; the tests that need them say so and skip.

| command | what it runs |
| --- | --- |
| `make test` | The C suites. `test-db` makes hundreds of millions of checks through the C API, many of them with an allocation failure injected at each allocation in turn. `test-sqlcli` checks the SQL/CLI layer, and `test-sort-io`, `test-snapshot-io`, `test-live-io` and `test-wal-crash` check storage faults and crashes, simulated by wrapping fsync, writes, truncation and renames. Then the header check, `examples/demo.sql` and `examples/embedded.c`. |
| `make test-differential` | Randomized suites that compare dsadb's answers with SQLite's or with exact Python models (joins, grouping, windows, indexes, constraints, triggers, periods, regular expressions, intervals and more), then `make test-python`. |
| `make test-python` | The Python module, the server over PostgreSQL's protocol, sessions side by side under every scheduler and isolation level, replication and point-in-time recovery, monitoring, parallel scans and the buffer pool. Last, the shell (`tests/shell.py`): scripts and their output, the terminal side through a pseudo-terminal (prompts, history, Ctrl-C, Tab, Ctrl-R, paste), connections with each password method and TLS, and, where psql is installed, the same scripts through psql with the output compared byte for byte. |
| `./scripts/sanitize.sh` | The engine and DSA built with AddressSanitizer and UndefinedBehaviorSanitizer (leak detection on), then the C suites and a selection of the Python ones against the instrumented library. |
| `make test-torture` | The C suites and `test-differential` again with `DSADB_EVICT_TORTURE=1`: every database gets a buffer pool and evicts every row it can at every statement, so every read path meets evicted rows. |
| `nix flake check` | Builds the package in the Nix sandbox, whose check phase runs `make test test-differential`. |

## The sanitizers

```sh
make deps                              # fetch and build the pinned DSA revision
./scripts/sanitize.sh
DSA_DIR=../dsa ./scripts/sanitize.sh   # with an existing DSA checkout
```

The script respects `ASAN_OPTIONS` and `UBSAN_OPTIONS`. It needs a
writable DSA source tree, including inside a Nix shell: the archive in
the Nix store is not an instrumented build.

## Benchmarks

The benchmarks measure; they are not tests. `make bench` runs a small
checked index-against-scan microbenchmark (`./build/bench 10000 10000`
repeats it). The complete benchmark, against SQLite, PostgreSQL and
MariaDB, is described in [performance.md](performance.md#the-complete-benchmark)
and [bench/README.md](../bench/README.md).
