# Building

## Build on NixOS

Without a checkout, with Nix flakes enabled:

```sh
nix run github:hydrastro/dsadb -- -e "SELECT 1 + 2 * 3 AS result;"
```

From a checkout:

```sh
nix build
nix flake check
nix run -- -e "SELECT 1 + 2 * 3 AS result;"
```

Or run an example:

```sh
nix run < examples/demo.sql
nix develop
make -j4 test test-differential
make bench
```

The flake builds the engine, static and shared libraries, and CLI. The lock
file pins nixpkgs and DSA. The build targets x86_64-linux and aarch64-linux.

Try the joins and aggregation example in a fresh in-memory session.

```sh
nix run . < examples/sales.sql
```

It totals each customer's orders, includes customers with no orders, then
shows the plan and result for the two largest orders.

### Standalone embedded profile

```sh
nix build .#dsadb-embedded
PKG_CONFIG_PATH="$PWD/result/lib/pkgconfig" pkg-config --cflags --libs dsadb
```

This package installs `db.h`, `libdsadb.a` and a pkg-config file linking
the pinned dsa library. It excludes the command-line program, wire server,
OpenSSL and Python binding. The SQL core still supports threads and local
storage. Its independent check runs the example, header check, C API and
storage fault suites. With a checkout of dsa, the corresponding targets
are `make TLS=0 embedded` and `make TLS=0 test-embedded`.

### Open the demo

The checkpoint includes three accounts. Ada's balance in this copy is 140.
From the repository root, query it and run the external DISTINCT example:

```sh
nix run . -- --database "$PWD/demo.db" -e 'SELECT name,balance FROM accounts WHERE id=1;'
nix run . -- --sort-memory 1 --sort-stats < examples/spill.sql
```

To create a separate demo populated from SQL, choose a fresh directory name
and run `nix run . -- --database new-demo.db < examples/demo.sql`.
The SQL seed gives Ada a balance of 120.

### Import a snapshot and commit a change

Save the example as a snapshot, then import it into a live directory
(pick fresh names). The freshly opened database shows Ada's balance
as 120.

```sh
nix run . -- --save demo.snap < examples/demo.sql
```

```sh
nix run . -- --database imported-demo.db --load demo.snap -e "SELECT name,balance FROM accounts WHERE id=1"
nix run . -- --database imported-demo.db -e "
  START TRANSACTION;
  UPDATE accounts SET balance=balance+10 WHERE id=1;
  SAVEPOINT keep_accounts;
  DELETE FROM accounts WHERE id=1;
  ROLLBACK TO SAVEPOINT keep_accounts;
  COMMIT;"
nix run . -- --database imported-demo.db -e "SELECT name,balance FROM accounts WHERE id=1"
```

The last process reads `Ada` and `130`. The import copies the snapshot into
the live database. Later runs use only `--database imported-demo.db`. To start with
an empty live database, omit `--load`. Export a standalone snapshot with
`nix run . -- --database imported-demo.db --save backup.snap </dev/null`.

Resident opens take an exclusive directory lock.
[Paged readers can share a store with one paged writer](live-views.md).
Successful writes outside
an explicit transaction commit individually. A script that reaches EOF with
an open transaction reports an error and discards that transaction.
[Live storage, transaction semantics and recovery](live-storage.md)

### Use standalone snapshots

Run these commands from the repository root. Use a fresh path for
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
[docs/snapshot-format.md](snapshot-format.md).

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
