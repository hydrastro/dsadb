# Implementation decisions and next steps

Status: 0.2.0, 2026-12-07. This increment supersedes the earlier design plan's
C17 assumption: **the engine and its public API target C89**.

## Current execution flow

```mermaid
flowchart TD
  SQL[SQL and parameters] --> Parse[Lexer and syntax tree]
  Parse --> Bind[Names and type checking]
  Bind --> Code[Expression bytecode]
  Code --> Plan{Access path}
  Plan --> Hash[Primary-key lookup]
  Plan --> Scan[Row scan]
  Hash --> Eval[Filter and projections]
  Scan --> Eval
  Eval --> Batch[Column batches]
```

`db_prepare` parses, resolves names, checks known types, and compiles expression
programs. Parameter-dependent types are checked again at execute. Execution
does not traverse the AST. The current planner recognizes direct primary-key
equality with a literal/parameter; it is a rule-based path selector, not a
cost-based optimizer. Unary arithmetic and composite predicates can fall back
to scans. The row loop produces bounded column batches but evaluates scalar
bytecode; actual vectorized kernels and selection vectors are future work.

| Module | Responsibility |
| --- | --- |
| `include/db.h` | Opaque handles, statuses, configuration, bindings, borrowed result batches |
| `src/memory.c` | Budgeted allocator, DSA context, statement arena chunks, text ownership |
| `src/sql.c` | SQL lexer/parser, name binding, expression compilation, access-path choice |
| `src/value.c` | Type rules, three-valued logic, overflow checks, bytecode interpreter |
| `src/db.c` | Catalog, rows/index, schema and INSERT publication, statement/cursor lifecycle |
| `src/snapshot.c` | Versioned page, catalog and row codecs using the DSA pager and CRC |
| `src/snapshot_file.c` | POSIX file adapter, atomic snapshot publication and reopen |
| `src/cli.c` | Script splitting and TSV display; no engine semantics |

There is deliberately no artificial manager class hierarchy. Interfaces are
introduced where ownership or behavior changes. Splitting `db.c` into catalog,
storage, and execution modules is appropriate when live tables move to persistent pages;
the public API remains opaque so those internals can evolve.

## Ownership and errors

The database owns tables and their copied names/rows/text. The catalog stores
pointers to these tables. Prepared statements reference table metadata;
schema deletion is not implemented, so those references remain valid until
database close. The engine refuses close while statements remain alive.

Statements own their SQL data, AST, programs, copied bindings, and batch
buffers. Arena chunks serve the syntax/compiler objects; instruction vectors
are explicitly destroyed before the arena. All DSA containers use the same
per-database context. No engine state or error buffer is process-global.

Errors include a status, bounded message, and zero-based SQL byte offset.
Lexer and expression errors have token offsets; some catalog/constraint/API
errors use offset zero. Successful operations do not all clear the previous
error; inspect `db_last_error` after a failing status. No error path aborts
the embedding process.

The engine uses recursion only while parsing/compiling bounded expression
trees. SQL and AST limits are configurable within implementation ceilings.
Public results are views, not individually allocated cell objects. Internal
row storage is currently an array of owned row pointers; it is not an on-disk
representation and must never be serialized by copying C structs.

## Statement atomicity and read protection

An INSERT first evaluates/copies all new rows into a staging vector. A DSA
Robin Hood map detects duplicate primary keys inside that statement as well
as against the existing table. Only after validation does execution reserve
the row directory and primary index, install index entries, and append the
staged rows. Unexpected publication errors remove staged index entries.
No allocation is expected after reservations succeed.

The logical table is unchanged after a failed INSERT, though capacity can
grow. The explicit snapshot operation persists the resulting state.
Individual writes execute in memory. SQL transactions and MVCC are future work. Write operations finish in `db_execute`; `db_changes` is zero
after a failure.

Read cursors hold a database-level read guard, including while the caller
owns a returned batch. Writes return BUSY until all guards are released.
This keeps borrowed text views stable without pretending that single-threaded
C89 code has an implemented concurrent reclamation protocol. The API requires
external serialization even for separate statements on the same database.

## C89 and future platforms

- SQL INTEGER is signed 32-bit, carried by a C `long`. The build explicitly
  requires `long` to cover -2147483648 through 2147483647; historic 32-bit
  sign-magnitude/ones'-complement hosts do not meet that requirement.
  Arithmetic checks preserve the SQL range on wider hosts too.
  Portable wider SQL types will require explicit representations, not an
  accidental dependency on LP64 or `long long`.
- No compiler atomics, TLS, or C11 memory-model assumptions appear in the
  engine. A future host layer must define mutex/atomic/thread/time/I/O
  contracts, with platform-specific implementations and a single-threaded
  embedded implementation. C89 alone cannot specify those capabilities.
- The source and public header compile as C89. Modern system headers used
  by upstream DSA remain an explicit dependency; a freestanding or historic
  C89 runtime is not claimed to work.
- CPU count and RAM size are runtime deployment inputs and benchmark
  metadata, not fixed architecture requirements. Performance claims still
  need the actual machine, workload, cache state, and durability settings.
- Distributed support will require versioned codecs, independently testable
  storage/transport boundaries, replication and recovery semantics. It is
  not achieved by sending process pointers, treating DSA's WAL as consensus,
  or equating local write completion with replicated commit.

## TPCAS decision

The inspected revision `b5a060552bdb7d1bdb255b19e51bf43eb34759cb` is a C11
logic parser with useful arena/AST ideas. It does not provide a complete SQL
grammar, binder, optimizer, or execution engine. Requiring it now would make
the language requirement ambiguous. It is excluded from all build outputs.

A later integration experiment should independently demonstrate: a C89
build, explicit allocation-failure behavior, bounded parsing, a SQL grammar,
and query-frontend benchmarks against this implementation. Preserve the same
typed intermediate interface so adopting it does not change storage or the
public API. No upstream sources were changed in this increment.

## Snapshot milestone

Version 0.2.0 implements the first persistent representation and pager adapter.
On open, the decoder validates the page stream, builds a fresh catalog, and
reconstructs the primary-key indexes before returning a database handle.
SELECT and INSERT continue to use resident rows. A save is a full traversal,
with two pager frames in addition to the live database. See the
[snapshot format](snapshot-format.md) for byte layout and publication order.

## Next milestones and acceptance gates

| Order | Work | Evidence required before expanding scope |
| --- | --- | --- |
| 1 (delivered) | Explicit snapshots using versioned page, row and schema codecs and the DSA pager | Golden bytes, cross-page values, fresh-process reopen, corruption rejection and atomic replacement tests |
| 2 | DSA WAL adapter and durable single-writer transactions | Explicit commit record and flush ordering; fault injection at every write/flush boundary; recovery exposes only committed state; handle ambiguous I/O outcomes |
| 3 | SQL BEGIN/COMMIT/ROLLBACK, UPDATE/DELETE, schema epochs | Atomic multi-statement commit/rollback, invalidation of stale prepared plans, repeatable recovery after repeated crashes |
| 4 | Bounded buffer pool and persistent access methods | Dirty-page accounting, pin/unpin discipline, eviction invariants, warm/cold scan and point-query measurements; assess DSA pager flush behavior |
| 5 | Richer SQL and planning | Join/aggregate/sort semantics, statistics, explainable plans, spill under memory pressure, substantially broader differential corpus |
| 6 | Concurrent transactions and vector execution | Defined isolation level, conflict/visibility rules, garbage collection, stress schedules, p50/p95/p99 latency, contention and memory-reclamation tests |
| 7 | Replication and distribution | Stable storage/transport interfaces, failover correctness, consensus/commit semantics, partitions, idempotency, backup/restore and upgrade compatibility |

WAL integration is not a promise that an arbitrary sequence of DSA WAL writes
already provides SQL transactions. The database commit/recovery protocol is
the unit that must be designed and tested. Keep single-node correctness and
embedded ownership constraints in place as these capabilities arrive.

Performance development should first separate parse/prepare, bind/execute,
index traversal, expression evaluation, allocation, and storage costs. Use
both prepared and ad hoc queries, a defined warmup, multiple runs, equivalent
durability/isolation, and real workload distributions. The included benchmark
is only a starting check that the primary-key access path avoids a full scan.
