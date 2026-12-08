# Continuing from 0.11.0

This release descends from 0.10.0 at d53b629. It targets strict C89 and
pins hydrastro/dsa at 89d67ce1417fa0e2f115034e9b329c5fc9841486.
POSITION uses ds_mem_find from that revision. CHAR comparison and hashing
share a single key-length function. Private sort records carry fixed-width
character semantics through disk-backed sorting and grouping.

## Next implementation steps

1. Introduce a portable signed 64-bit value and C API for BIGINT. Cover the
   endpoints, literal parsing, checked operations, comparisons, sorting and
   both storage codecs before enabling BIGINT columns in DDL.
2. Build exact DECIMAL(p,s) with explicit precision, scale, rounding and
   overflow rules. Add boundary and cross-version storage fixtures.
3. Spill aggregate-local DISTINCT sets and stream unordered completed groups.
4. Introduce stable row identifiers, DSA page-backed scans and persisted
   secondary indexes. Build transaction visibility and concurrent writers
   on that storage layer.

## Reproduce on NixOS

    nix flake check --no-write-lock-file -L
    nix run . -- < examples/stock-import.sql
    nix run . -- --sort-memory 1 < examples/stock-import.sql
    nix develop -c make test test-differential

See [0.11.0 validation](validation-0.11.0.txt) for executed checks.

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

The group input run size is a target, not a hard working-memory bound.
Distinct arguments within a single large group, global distinct
aggregates and unordered materialized output still consume resident
memory. Group input counters are separate from output counters.

## Roadmap toward a complete modern embedded relational DBMS

1. Execution memory: fully external aggregate-local DISTINCT, streaming
   group output, stable spill references and memory accounting for all
   operators; cancellation during blocking operators.
2. Storage: DSA page-backed records with buffer-pool pinning and
   eviction, persistent ordered secondary/composite indexes, free-space
   management and storage format migration tests.
3. Transaction isolation: concurrent readers, snapshot isolation/MVCC,
   transaction visibility, conflict handling, checkpoint horizons and
   multi-process locking; crash consistency on every transition.
4. SQL completeness: real and decimal numerics, dates/timestamps,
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
