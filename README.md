# DSA DB 0.2.0

An embedded SQL database in C89 built on [hydrastro/dsa](https://github.com/hydrastro/dsa).
The CLI and C API support explicit snapshots. A snapshot contains table
definitions and rows and can be reopened in a new process. The SQL subset
also supports named target columns in multi-row inserts.

## Build on NixOS

From this directory, with Nix flakes enabled:

```sh
nix build
nix flake check
nix run -- -e "SELECT 1 + 2 * 3 AS result;"
```

Or run the supplied example:

```sh
nix run < examples/demo.sql
nix develop
make -j4 test test-differential
make bench
```

The flake builds the engine, static and shared libraries, and CLI. The lock
file records the exact nixpkgs and DSA inputs. The x86_64-linux package and
checks were built with Nix. The flake also declares an aarch64-linux output.

### Save and reopen a database

Run these commands from the extracted source directory. Use a fresh path for
the example. A successful save replaces any existing file at that path.

```sh
nix run . -- --save accounts.snap -e "
  CREATE TABLE accounts(id INTEGER PRIMARY KEY, label TEXT, active BOOLEAN);
  INSERT INTO accounts(label,id) VALUES ('Ada',7),('Linus',8);"
nix run . -- --load accounts.snap -e "SELECT * FROM accounts WHERE id=7;"
```

The second process returns `7`, `Ada`, and `NULL`. To publish further edits,
supply both `--load accounts.snap` and `--save accounts.snap`. The CLI saves
only after the whole SQL script succeeds. Every opened snapshot is a separate
in-memory database. Coordinate writers externally when they share a destination.
The format, API and failure behavior are specified in
[docs/snapshot-format.md](docs/snapshot-format.md).

If putting the sources in a new Git repository, add the source files before
running Nix: flakes ignore files that Git does not track.

## Build with Make

Requires a modern GCC-compatible compiler, GNU Make 4.3+, Git for fetching DSA,
and Python 3 with sqlite3 for the differential tests. No SQL runtime dependency
on SQLite exists; it is only a test oracle.

```sh
make deps                  # Fetch and build the pinned DSA revision
make -j4
make test test-differential
./build/dsadb < examples/demo.sql
make bench
```

With an existing checkout of the pinned DSA revision:

```sh
make -C ../dsa -j4
make -j4 DSA_DIR=../dsa test test-differential
```

For an installed DSA library, set `DSA_CFLAGS` and `DSA_LIBS`. Use a fresh
`BUILD_DIR` when changing compiler flags, dependencies, or instrumentation.
`make install PREFIX=/desired/prefix` installs the CLI, header, and libraries.

All new C sources, including tests and examples, compile with:

```text
-std=c89 -pedantic-errors -Wall -Wextra -Werror
-Wdeclaration-after-statement -Wstrict-prototypes -Wmissing-prototypes
```

All DBMS implementation sources, the snapshot codec, the CLI, examples, and
C tests use C89. The file adapter uses POSIX.1-2008 interfaces on Linux.
Python and SQLite are used by the external test harness.

The public header includes only C89 `<stddef.h>`. The pinned upstream DSA also
builds in C89 mode, but its headers use `<stdbool.h>` and parts of its full
library rely on newer system facilities. This is a C89 source-language target
on a modern toolchain; an ISO-C89-only historical standard library is not a
validated target. No C11 atomics, compiler TLS, variable-length arrays, or
`long long` are used in the new engine.

## SQL supported now

| Area | Implemented subset |
| --- | --- |
| Schema | `CREATE TABLE`, up to 64 columns, `INTEGER`/`INT`, `TEXT`, `BOOLEAN`, `NOT NULL`, one inline integer `PRIMARY KEY` |
| Writes | `INSERT INTO table [(col, ...)] VALUES (...)`, multiple rows, anonymous `?` bindings |
| Reads | `SELECT *` or expression projections, optional `FROM`, `WHERE`, `AS` aliases, literal `LIMIT`/`OFFSET` |
| Expressions | Parentheses, unary `+`/`-`, `+ - * /`, `= <> != < <= > >=`, `AND OR NOT`, `IS [NOT] NULL` |
| Literals | Integers, `TRUE`, `FALSE`, `NULL`, single-quoted text with doubled quotes |
| Names | ASCII unquoted identifiers folded to lowercase; double-quoted identifiers preserved; 1–63 bytes |
| Plans | `EXPLAIN SELECT ...` and `db_explain()` |
| Input | Whitespace, `--` comments, nonnested `/* ... */` comments; one statement per prepare |

`INTEGER` has fixed signed 32-bit semantics on both 32-bit and 64-bit `long`
hosts. Overflow and division by zero return `DB_RANGE`; division truncates
toward zero. `BOOLEAN` is distinct from `INTEGER`: there are no implicit casts.
Text comparison is binary and length-aware, including embedded NULs supplied
through bindings. There is no Unicode collation. SQL input itself is a
NUL-terminated string.

SQL three-valued logic is implemented. A WHERE predicate retains only TRUE.
Expression evaluation is eager; logical operators do not promise to avoid
errors in their other operand. Rows have no guaranteed order. `LIMIT` and
`OFFSET` apply after filtering.

Unsupported syntax fails explicitly. There are no joins, aggregates, sorting,
subqueries, `UPDATE`, `DELETE`, `ALTER`, `DROP`, `BEGIN`, `COMMIT`, or `ROLLBACK`
yet. A CLI invocation starts empty unless given `--load`. Closing the database
releases its working state. Use `--save` to publish a snapshot.

## Embed it

The complete example is [examples/embedded.c](examples/embedded.c).
The API is in [include/db.h](include/db.h). The basic lifecycle is:

1. `db_config_init()` and `db_open()`.
2. `db_prepare()` once; bind parameters by one-based position.
3. `db_execute()` to run a write or open a read cursor.
4. `db_next()` until `DB_DONE`; each `DB_ROW` contains a bounded column batch.
5. Rebind and execute again, or `db_finalize()`; finally `db_close()`.

```c
db_stmt_t *stmt;
const db_batch_t *batch;
db_status_t status;

status = db_prepare(db, "SELECT balance FROM accounts WHERE id = ?", &stmt);
/* Check each status; the complete example demonstrates error cleanup. */
if (status == DB_OK) {
    status = db_bind_integer(stmt, 1, 7);
    if (status == DB_OK) status = db_execute(stmt);
    while (status == DB_OK || status == DB_ROW) {
        status = db_next(stmt, &batch);
        if (status == DB_ROW) {
            /* Consume batch->columns[c], checking valid[r] before the value. */
        }
    }
    db_finalize(stmt);
}
```

The static archive contains the engine objects; consumers must also link DSA:

```sh
cc -std=c89 -pedantic-errors -Iinclude examples/embedded.c \
  build/libdsadb.a deps/dsa/build/libdsa.a -lm -o embedded
```

The shared library incorporates its required DSA objects. The API does not
expose DSA types. Text bindings are copied, and prepared statements retain
their own SQL data. Result batches and their text views are borrowed until
the next fetch, execute, reset, or finalize on that statement. Check validity
before reading a vector element; the unused data pointer can be NULL.

Calls on one database require external serialization. Multiple read cursors
may coexist; an active cursor blocks all writes with `DB_BUSY` until consumed
to `DB_DONE`, reset, cancelled and fetched, or finalized. Cancellation is a
same-thread cooperative operation between fetches, not a cross-thread flag.
It does not interrupt an individual long scan. Closing with unfinalized
statements returns `DB_BUSY` and keeps the database alive.

Every engine/DSA allocation is charged to a per-database budget, including
allocation headers, statement scratch space, retained data, and result
buffers. The default is 16 MiB, configurable without recompilation.
Allocator-internal overhead, C stack, and CLI input/output buffers are outside
that budget. Reallocation charges the temporary overlap of old and new
blocks. SQL size, AST nodes, nesting, output columns, and batch size are also
bounded. `DB_LIMIT` and `DB_NOMEM` are distinct.

Names in an INSERT target list determine the assignment order. Omitted nullable
columns receive NULL. Omitting a required column, naming a column twice, or
supplying the wrong number of values raises an error. Without an explicit
target list, each row must supply a value for every column in schema order.

An INSERT stages all its rows and validates constraints before publishing any
of them. Failure preserves the logical table contents; reserved capacities
may have grown. This is statement atomicity in memory, not durable commit or
multi-statement transaction isolation.

## DSA integration

| DSA component | Engine use |
| --- | --- |
| `ds_context_t` | Custom allocation, memory accounting, hard budget |
| `ds_arena_t` | Statement SQL data, syntax tree, compilation objects |
| `ds_vec_t` | Schema, row directory, instructions, parameters, projections, staged rows |
| `ds_swiss_map_t` | Table catalog |
| `ds_pager_t`, POSIX page store, `ds_crc32` | Stream snapshot pages through two frames, sync the file and verify page checksums |
| `ds_rh_map_t` | Integer primary-key index and pending INSERT duplicate detection |

Expressions compile into bytecode during prepare. The first executor
interprets that bytecode per row and emits column batches. It is not yet a
vectorized expression engine. A direct primary-key equality with a bound
parameter or recognized literal selects a hash lookup; more complex
predicates use a scan. Query scans allocate their result buffers at execute
time and allocate no memory in the row loop.

[TPCAS](https://github.com/hydrastro/tpcas) is not a build dependency. The
inspected revision is a C11 logic parser, not a SQL parser. Meeting the C89
requirement currently means using a small native SQL lexer and Pratt parser;
a future TPCAS port can be assessed behind the frontend boundary.

## Tests and measurements

The x86_64 Linux run included 29,920 C API assertions, 1,452 SQLite
differential comparisons, 5,000 deterministic parser mutations, and 21 CLI
cases. The allocator tests cover 111 failures on the existing engine paths
and 41 on snapshot save/open. Six publication cases cover file writes,
file sync, rename, directory sync, and process termination on either side
of rename. See [docs/validation.txt](docs/validation.txt) for commands, scope
and environment.

Run the sanitizer suite on your machine:

```sh
make deps
./scripts/sanitize.sh
# Existing source checkout:
DSA_DIR=../dsa ./scripts/sanitize.sh
```

The script enables leak detection by default and respects `ASAN_OPTIONS` and
`UBSAN_OPTIONS` overrides. It needs a writable DSA source tree, including
inside a Nix shell; the store-installed archive is not an instrumented build.

`make bench` runs a checked index-versus-scan microbenchmark, not a DBMS
performance ranking. [bench/baseline.json](bench/baseline.json) records three
0.1.0 build-host runs and their conditions. It measures process CPU time for
prepared bind/execute/consume cycles, excluding setup and prepare. It has no
disk, durability, concurrency, or network costs. Use
`./build/bench 10000 10000` to repeat that configuration.

See [docs/architecture.md](docs/architecture.md) for the module boundaries and
milestones. The next storage milestone is incremental page updates backed by
DSA's WAL, with a durable single-writer commit protocol and recovery tests.
