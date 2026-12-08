# Continuing from 0.16.0

Run the new row-ID and bitmask example with
`nix run . -- --sort-memory 1 < examples/row-ids.sql`.

## Storage and execution

A table's DSA row vector now contains slots with a cell-array pointer and
an immutable unsigned ID. Live slots remain in ascending ID order. Undo
releases IDs allocated by rolled-back inserts. VACUUM moves whole slots
and fixes primary-key positions. Table images store a high-water mark and
individual IDs when deletion creates gaps. Normal WAL inserts derive IDs in
replay order. The format details are in [snapshot-format.md](snapshot-format.md).

The SQL planner seeks a stable ID or bounds a range by binary search.
Unqualified ROW_ID() requires one table. A join can use ROW_ID(alias)
and null-extends the absent input's ID. One row-ID sort key on a
single-table, ungrouped, non-DISTINCT SELECT uses slot order. EXPLAIN
shows its direction. Compare effects across point seeks, range reads,
GROUP BY, outer joins and prepared parameter rebinding in the new tests.

The public C visitor reads pages from immutable exported snapshots. It
decodes a row, calls the client and releases the row before advancing.
It checks page integrity, row-ID order and schema/cell encoding. Primary-key
uniqueness is checked by the full loader. A callback can cancel a scan.
The live SQL engine still uses resident rows and primary-key maps.

## Verification

The x86_64-linux strict C89 and Nix flake checks passed against the locked
DSA. The C suite reported 115,703 checks. Additional suites passed 3,376
SQLite comparisons, 1,200 exact numeric oracle cases and 660 DSA simulated
crashes. The crash test also checks the next ID after recovery from a
transaction that inserted and deleted the highest ID.

A visitor regression scans 4,095 rows under a 64 KiB engine heap cap, with
binary text, exact decimals and a nullable timestamp. Full load of the
same snapshot exceeds that cap. The Python oracle checks 32-bit and 64-bit
bitwise results, filtered and spilled DISTINCT aggregates, legacy and
malformed ID images, and exhaustion at 4,294,967,295. ASan/UBSan ran with
instrumented DSA and leak detection disabled. A separate Valgrind run of
the C API suite reported zero errors and zero outstanding blocks. The
aarch64-linux target remains unverified for this release.

## Next storage milestone

Give live SQL scans a page-backed row source. Replace borrowed TEXT pointers
in group spill records with owned bytes or validated durable references
before permitting eviction during a query. Use stable IDs as secondary
index payloads once live record lookup can locate rows across eviction.

## Previous release 0.15.0

The latest example groups events by ISO week and sums elapsed microseconds.

    nix run . -- --sort-memory 1 < examples/event-report.sql

Temporal values store a day ordinal, seconds within the day and fractional
microseconds. `src/temporal.c` owns the calendar and clock rules. Query
operators share the existing sort and DSA hash paths. DATE and TIMESTAMP
use the same hash domain for midnight comparisons. The public batch formats
values at its boundary. Snapshot and WAL codecs use integer fields.

Execution captures a UTC instant for statements that need a clock. An
INSERT SELECT shares that instant with its source. Clock defaults are
schema metadata, and the WAL records the resulting values of each write.

The static library, shared library and CLI built against the pinned DSA.
Runtime tests and Nix checks were skipped for this release. The next
storage milestone is stable row identifiers and page-backed scans before
persistent secondary indexes.

## Previous release 0.14.0

This release integrates the join checkpoint at d7d9256 and the numeric
branch at 671283f. The build uses the existing Nix flake and pinned DSA.
The new example exercises defaults, mixed numeric joins and grouped
decimal averages in a single import and report.

    nix run . -- --join-stats --sort-memory 1 < examples/invoice-report.sql

Column defaults use the typed cell codec in snapshot.c. CREATE owns the
catalog values. Prepared writes borrow them under their table reference.
AVG allocates its widened sum and count inline in each group's state. Its
offset from the result slot survives hash-map relocation and sorted-group
reuse. DISTINCT uses the same value sorter as COUNT.

The Linux Make build completed. The runtime suites and Nix checks were
not run for this release. Historical results below describe earlier
revisions. Next storage work is stable row identifiers and page-backed
scans, followed by secondary indexes.

## Where to continue

- src/select.c owns the sorted group iterator, its one-row lookahead and its
  read guard. Unordered GROUP BY streams when sort memory is positive and
  SELECT DISTINCT is absent. Ordered or DISTINCT output consumes the same
  iterator into the output operator. Aggregate input sorting scans the
  source in full before any group is returned.
- src/distinct.c owns each aggregate's argument runs. COUNT deduplicates on
  value. SUM sorts (value, ordinal), keeps the earliest ordinal, then adds
  in ordinal order. Small sums reuse their in-memory vector. Large sums use
  a second sorter. FILTER runs before argument evaluation. Non-NULL
  arguments contribute to the diagnostic input count. Replay contributes
  run and pass counts. A zero sort target uses the earlier hash execution.
- For live page-backed scans, build on the 0.16.0 stable IDs.
  The existing group-input temp codec borrows process-local text references
  under a read guard. Replace those with owned text or validated page/slot
  references before introducing eviction or concurrent writers.
- Each active sorter has its own run target. Many simultaneous DISTINCT
  aggregates can still consume the connection's memory or file-descriptor
  budget. A shared per-query run budget and bounded scheduling across
  aggregates would extend this work.

## Reproducing the tests

```sh
nix flake check --no-write-lock-file -L
nix develop -c make test test-differential
# For a sibling checkout of the locked DSA
make -C ../dsa
make -j4 DSA_DIR=../dsa test test-differential
DSA_DIR=../dsa ./scripts/sanitize.sh
```

tests/test_db.c covers the 128 KiB budget, 2,500 groups, restart after
cancellation and SUM overflow order. tests/sort_io.c sweeps temp-file
failures and retries the same prepared query. tests/differential.py compares
global and grouped DISTINCT results against SQLite across four run targets.
See [validation](validation-0.12.0.txt) for the executed checks.

## Historical implementation notes

## SQL and execution in 0.9.0

RIGHT and FULL joins use a match bitmap and drain the unmatched right rows
of each stage into the remaining joins. WHERE follows all ON matching.
Conditional programs build operand links after group-key rewrites and parameter
binding. The common eager path still evaluates its compact postfix program.
INSERT SELECT owns a prepared source with the same DSA allocation context
as its target. It copies results before publishing rows and uses the existing
INSERT journal, including for self-inserts and conflict skips.
See the README for SQL semantics and validation-0.9.0.txt for executed checks.

## External grouping from 0.8.0

Nonzero sort targets select SORT GROUP instead of HASH GROUP. Group keys
and aggregate argument values are evaluated once during the input scan.
FILTER precedes evaluation; rejected arguments are represented by NULL.
The input sorter uses DSA vectors and the existing four-tape merge
algorithm. A source ordinal preserves scan order within each group,
including checked SUM overflow semantics. Only one aggregate state tuple
and its distinct sets need to be active at a time. Zero selects the
previous hash grouping operator.

Group input text refers to existing immutable row or parameter text held
by the parent cursor's read guard. The private anonymous grouping tapes
encode these process-local references, not portable text records. They
are never reopened, shared, recovered, or used for persisted data. This
avoids dangling text in output and unbounded copying; it also means these
tapes must be trusted, and should be redesigned to use validated stable
record identifiers before introducing page eviction, concurrent writers
or untrusted temporary storage. The normal output sort still serializes
text by value. Snapshot and WAL formats remain unchanged.

In 0.8.0 the largest aggregate-local DISTINCT set and unordered group output
still occupied RAM. The 0.12.0 changes above address both limits.

## Roadmap toward a complete modern embedded relational DBMS

1. Execution memory: stable spill references, a shared run budget and memory accounting for all
   operators; cancellation during blocking operators.
2. Storage: DSA page-backed records with buffer-pool pinning and
   eviction, persistent ordered secondary/composite indexes, free-space
   management and storage format migration tests.
3. Transaction isolation: concurrent readers, snapshot isolation/MVCC,
   transaction visibility, conflict handling, checkpoint horizons and
   multi-process locking; crash consistency on every transition.
4. SQL completeness: approximate numerics, intervals, time zones,
   constraints and foreign keys, ALTER/DROP, subqueries and CTEs,
   set operations, windows and schema evolution.
5. Optimizer: catalog statistics, selectivity, cost-based join ordering,
   range and index scans, predicate pushdown, EXPLAIN ANALYZE.
6. Production hardening: fuzzing, corrupted-page validation, reproducible
   benchmarks, resource and cancellation controls, backup/restore,
   NixOS cross-architecture CI and compatibility testing.
7. Optional server layer: protocol, authentication and authorization,
   isolated sessions and observability. Keep the embedded engine
   independently usable.

These are future milestones, not features claimed by this release.
