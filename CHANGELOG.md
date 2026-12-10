# 0.48.0 — generated primary keys and ANY_VALUE

- Generate an omitted INTEGER or BIGINT primary key from a per-table high
  mark, noted wherever a key enters the primary index and rebuilt when
  snapshots or the WAL load. Report exhausted key space as DB_RANGE.
- Add the SQL:2023 ANY_VALUE aggregate.
- Cover rollback, upserts, BIGINT keys beyond 32 bits, WAL replay,
  checkpoints and allocation failures.

# 0.47.0 — correlated subqueries

- Let scalar, EXISTS, IN, ANY and ALL subqueries read columns of enclosing
  queries at any depth. Names a subquery cannot bind become outer
  references, which the parser turns into operands of the subquery node, so
  the enclosing query binds and evaluates them in its own scope (including
  grouping columns) and types them for the subquery.
- Re-execute a correlated subquery only when its outer values change, copy
  its TEXT results into the enclosing statement's text arena and refresh
  subqueries in upsert RETURNING after each row.
- Build a transient sorted index (DSA merge sort, binary search) for an
  equality between a subquery's first-table column and an outer value, once
  per enclosing execution: 2,000 outer rows over 20,000 inner rows run in
  13 ms instead of 2.5 s (SQLite: 1.1 s).
- Plan primary-key lookups for computed keys that are constant for one
  execution, such as `id = ? + 1` or a key computed from an outer value.
- Compare 104 queries and writes with SQLite and sweep 255 allocation
  failures through correlated execution.

# 0.46.0 — RETURNING and CHECK constraints

- Add RETURNING to INSERT, INSERT ... SELECT, UPDATE, DELETE and upserts.
  The list is evaluated over each written row before the change is
  published, then served through `db_next` from owned copies; errors in
  it abort the statement. Output vectors are allocated before the write.
- Add column and table CHECK constraints with optional CONSTRAINT names,
  PostgreSQL-style generated names and SQL three-valued semantics. Writers
  reparse the stored source and compile it against their row layout.
  Validate definitions at CREATE TABLE and refuse renaming a referenced
  column. Accept an explicit NULL column constraint.
- Persist CHECK sources in snapshots and WAL table images, and list them in
  information_schema.table_constraints and the new check_constraints view.
- Allow subqueries in RETURNING after ON CONFLICT DO UPDATE.
- Compare 1,500 random writes with SQLite (827 accepted, 673 rejected) and
  sweep 261 allocation failures through RETURNING and CHECK.

# 0.45.0 — DOUBLE PRECISION and math functions

- Add DOUBLE PRECISION (also DOUBLE, FLOAT, FLOAT(p), FLOAT4, FLOAT8 and
  REAL) with exponent literals, mixed comparisons and arithmetic, finite
  results only, CAST in both directions and `db_bind_double`.
- Add SQRT, CBRT, EXP, LN, LOG10, LOG, the trigonometric functions,
  DEGREES, RADIANS, PI and DOUBLE POWER, plus STDDEV, STDDEV_SAMP,
  STDDEV_POP, VARIANCE, VAR_SAMP and VAR_POP with DISTINCT and FILTER.
- Return DOUBLE from AVG and SUM of DOUBLE and from PERCENT_RANK and
  CUME_DIST. Hash DOUBLE values like equal exact values.
- Store eight little-endian IEEE 754 bytes in snapshots, WAL and sort
  runs. Format results as the shortest round-trip decimal in any locale.
- Compare 21 query groups with SQLite and a Python statistics oracle, and
  cover WAL replay, checkpoints, snapshots, paged reads and external sorts.

# 0.44.0 — recursive queries and comma joins

- Add WITH RECURSIVE: the first union arm seeds a working table and later
  arms run until a round adds no rows. UNION removes rows equal to earlier
  ones through a DSA Swiss map; UNION ALL keeps all of them. Support several
  recursive arms, joins and subqueries in arms, body LIMIT and OFFSET,
  parameters and recursive definitions in CREATE TABLE AS and INSERT.
- Reject mixed UNION kinds, ORDER BY in a recursive body, untyped first arms
  and arms that change a column type. Label recursive plans in EXPLAIN.
- Parse comma-separated FROM items as left-deep CROSS JOINs.
- Compare 144 queries with SQLite, including random cyclic graphs, and sweep
  allocation failures through recursive evaluation.

# 0.43.0 — window functions

- Add ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE, LAG,
  LEAD, FIRST_VALUE, LAST_VALUE and NTH_VALUE, and every aggregate as a
  window call with FILTER. LAG, LEAD and the value functions accept
  IGNORE NULLS and RESPECT NULLS.
- Support PARTITION BY, ordered windows, ROWS, RANGE and GROUPS frames with
  every bound form, RANGE offsets on numeric and DATE keys, EXCLUDE, named
  WINDOW definitions and refinements, and QUALIFY with output aliases.
- Buffer phase-one operands per row, share one stable DSA merge sort per
  distinct key list, grow running frames incrementally, count any frame with
  prefix sums and slide MIN and MAX with the DSA monotonic queue.
- Keep LIMIT, OFFSET, DISTINCT, row-ID streaming and paged block skipping
  after window evaluation. Show WINDOW, WINDOW SORT and QUALIFY in EXPLAIN.
- Compare 839 window queries with SQLite per sort mode, including random
  frames, and sweep allocation failures through window execution.

# 0.42.0 — SQL set operations

- Support UNION, INTERSECT and EXCEPT with ALL or DISTINCT, SQL precedence,
  parenthesized inputs and final ordering, offsets and limits.
- Stream UNION ALL, reuse the spill sorter for final UNION and count
  duplicate tuples using the DSA Swiss map for the other operations.
- Support compound inputs in CTEs, derived tables, subqueries and writes.
  Include nested reads in page statistics.

# 0.41.0 — indexed subquery lookups and execution timing

- Probe resident primary keys, row IDs and eligible page ranges from
  positive membership or scalar equality. Reuse sorted candidates for
  reads, eligible identity-group HAVING predicates and staged writes.
- Append setup and total time, actual subquery access and candidate count
  to EXPLAIN ANALYZE. Existing column positions are unchanged.
- Add `nix run .#benchmark-subqueries` with automatic fixtures, result
  checks, an HTML comparison and raw JSONL profiles.

# 0.40.0 — subqueries in expressions

- Add uncorrelated scalar subqueries, EXISTS and NOT EXISTS, membership
  and quantified comparisons in reads and ordinary writes.
- Cache results lazily. Use binary searches over sorted single-column
  query results and short-circuit simple existence scans.
- Delay catalog publication in CREATE TABLE AS until its source finishes.

# 0.39.0 — common table expressions and derived tables

- Add nonrecursive WITH, chained definitions, nested scopes and query
  inputs in FROM and JOIN. Support SELECT, TABLE and VALUES as sources.
- Share each referenced definition across aliases within an execution.
  Release intermediate rows at cursor completion or reset.
- Preserve positional binding order, include child plans in EXPLAIN and
  count nested page reads. Support the same queries in INSERT and CREATE AS.
- Distinguish WITH NO DATA from WITH ORDINALITY after a series generator.

# 0.38.0 — transactional CREATE TABLE AS

- Materialize SELECT, TABLE and VALUES with optional column names,
  IF NOT EXISTS and WITH [NO] DATA. Report the copied row count.
- Keep source type modifiers on direct projections, infer bound types on
  each execution and preserve fractional computed decimals.
- Reuse the CREATE and INSERT journal records for atomic recovery and
  savepoint rollback. The snapshot and WAL formats are unchanged.

# 0.37.0 — primary-key dependencies and indexed HAVING

- Use dependent columns from a table grouped by its primary key or ROW_ID
  in SELECT, HAVING and ORDER BY. Resolve dependencies per input alias.
- Use eligible HAVING equality, membership, tuple and interval predicates
  to narrow the left source for streaming groups. Retain the complete
  post-aggregation condition and any independent WHERE filters.

# 0.36.0 — streaming aggregation by row identity

- Stream singleton GROUP BY keys and reuse one aggregate state. Eliminate
  the group sort or hash table and avoid collecting DISTINCT arguments
  when a group can contain at most one input row.
- Aggregate contiguous matches of a left row across one-to-many joins,
  including NULL-extended rows. Copy group keys and text extrema before
  advancing. Keep the general aggregation paths for interleaved groups.
- Stream grouped ROW_ID order in either direction when trailing order keys
  allow it. LIMIT and OFFSET apply after HAVING.
- Expose the selected group operator in EXPLAIN and EXPLAIN ANALYZE.

# 0.35.0 — streaming ordered joins and scaling reports

- Stream left ROW_ID ordering across eligible INNER, LEFT and CROSS joins
  on resident tables, live paged readers and snapshots. Stop after a bounded
  result or the last tied left-row group. Recognize uniqueness through joins
  on a right primary key for DISTINCT, distinct aggregates and FETCH.
- Add a Nix scaling runner that provisions private PostgreSQL and MariaDB
  alongside DSADB and SQLite. Add offline throughput and p95 plots, median
  summaries, single-worker speedup, and partial reports on measurement errors.
- Run the durable update, rollback and mixed workloads on DSADB live
  databases with one worker. Check the final counter after reopening the
  database. Use shared snapshots for parallel DSADB reads.
- Compute benchmark reference sums and ordered results from the generated
  data pattern, avoiding row-sized setup arrays and full sorts.

# 0.34.0 — staged join filters and runtime counters

- Move eligible WHERE conjuncts to the earliest completed join prefix,
  including tuple tests, membership, NULL tests and boolean combinations.
  Retain outer-join null extension. Keep right-preserving queries and
  potentially throwing expressions on the original filter path.
- Use primary-key or row-ID lists and short resident primary-key ranges on
  the first join input. Recheck tuple and residual conditions on candidates.
- Show filter placement in EXPLAIN and aggregate candidate, match, rejection
  and streaming counts in EXPLAIN ANALYZE.
- Add a selectively filtered cross join to the four-engine read benchmark.

# 0.33.1 — process scaling and shared-table TCP benchmarks

Eight verified read workloads and three transaction workloads, per-process connections, a start barrier, CSV/JSONL, Compose services and configurable local server readiness timeouts.

# 0.33.0 — wildcard output aliases

- Add RENAME to qualified and unqualified star projections, individually
  or as a parenthesized list. Match original input names, preserve output
  positions, and support REPLACE plus RENAME on the same column.
- Expose the resulting aliases to ORDER BY and prepared result metadata.

# 0.32.0 — indexed tuple predicates and uniqueness-aware queries

- Recognize key components in tuple equality, NULL-safe equality and
  positive tuple membership lists. Probe resident keys or ordered page
  intervals and retain the full predicate. OR branches can contribute
  separate indexed candidate lists even when they have additional filters.
- Use inclusive leading-key bounds for lexicographic row comparisons and
  row BETWEEN, including SYMMETRIC. Join row equality can use the existing
  primary-key and composite hash-join paths.
- Skip redundant DISTINCT work for unique output keys and COUNT, AVG or
  BIT_XOR of distinct primary keys or row IDs. Recognize tie-free ordering
  on a unique key and stream ROW_ID ordering with simple trailing keys.
  Uniqueness deductions apply to single stored inputs and existence joins.

# 0.31.0 — ordered VALUES and composite predicates

- Route ordered VALUES through the existing sort, spill, top-N and FETCH
  WITH TIES operators. Preserve streaming for unordered rows and unify
  each output column's type on prepared statement execution.
- Add row IN/NOT IN, quantified ANY/SOME/ALL comparisons over VALUES,
  and row BETWEEN/NOT BETWEEN with symmetric and asymmetric bounds.
  Support explicit ROW constructors in these predicates.
- Accept one-column VALUES lists inside scalar IN and NOT IN predicates.

# 0.30.0 — semi and anti joins

- Add SEMI and ANTI joins to resident and paged query execution, including
  LEFT SEMI/ANTI, NATURAL and USING. Stop after the first qualifying match.
- Reuse primary-key probes, hash joins and streaming scans. Hash existence
  tests on a single equality or named keys need one representative per key.
  Conditions with residual predicates retain duplicate candidates.
- Preserve left ROW_ID order through sequences of semi/anti joins, allowing
  ordered LIMIT queries on that ID to stream directly.

# 0.29.0 — projection, grouping and ordering shorthand

- Add SELECT * EXCLUDE (names), EXCEPT (names) and REPLACE (expr AS name).
  Expand modifiers per wildcard, including qualified stars and merged USING
  columns. Preserve output order and reject unknown or conflicting targets.
- Add GROUP BY ALL for row-dependent, nonaggregate projections and GROUP BY ()
  for an explicit global group.
- Add ORDER BY ALL, with shared ASC/DESC and NULLS FIRST/LAST options, over
  the final select-list positions after wildcard expansion.

# 0.28.0 — low-memory joins and query profiling

- Stream paged right inputs when projected rows exceed the available memory.
  Extend ordered primary-key probes to RIGHT and FULL joins. Expose streaming
  scan counts through the C API and CLI.
- Count fully covered blocks using live-row metadata. Use block bounds for
  primary-key MIN and MAX. Limit integrity-check key sets to one block when
  ordered, disjoint bounds permit it.
- Probe short resident INTEGER and BIGINT primary-key ranges for SELECT,
  UPDATE and DELETE, including strict bounds and additional predicates.
- Add EXPLAIN ANALYZE for SELECT, TABLE and VALUES with measured fetch time,
  output rows, batches, page reads, decoded rows and metadata-counted rows.
- Add a cooperative C progress handler and per-statement CLI timeouts.
  Cancelled staged mutations preserve earlier transaction work.

# 0.27.0 — page-backed joins and adaptive primary-key ranges

- Run INNER, LEFT, RIGHT, FULL, CROSS, NATURAL and USING joins on snapshot
  and live paged readers. Eligible right primary-key lookups cache one block.
  Other right inputs materialize projected rows within the connection budget.
  EXPLAIN identifies the access path and page counters include right inputs.
- Probe short resident primary-key BETWEEN ranges through the DSA map.
  Exact range and membership matches can supply COUNT and ROW_ID extrema.
- Add a logical integrity check to the C API and CLI, including primary-key
  uniqueness across page-backed rows and resident index position checks.
- Add the quick four-engine Nix benchmark and an embedded adapter runner.
  Reports include an offline HTML index, workload plots and per-engine status.
  Add indexed joins and range counts to the read suite, and plot durable
  commit latency and rows per second.

# 0.26.0 — prepared scalar and bulk point reads

- Add db_lookup_integers for resident primary-key or ROW_ID probes. Preserve
  input order and repeated keys, report missing rows separately from NULLs,
  and retain the final binding for regular SQL execution.
- Read single INTEGER results directly from stored rows in db_lookup_integer.
  Reuse fixed projection buffers and shorten restart and cleanup for repeated
  regular point cursors. Include ROW_ID() in direct point projections.
- Compute integer ROW_ID positions directly when the row directory is dense.
  Sparse IDs continue using exact numeric comparisons and binary search.
- Extend the native Nix benchmark with separate DSADB cursor, scalar and
  bulk hit/miss series and a throughput SVG alongside the block JSONL files.

# 0.25.0 — primary-key pruning and reverse paged reads

- Build primary-key zone maps during the existing paged open. Prune blocks
  for equality, inequalities and BETWEEN, including symmetric parameter bounds.
  Search ordered block intervals by binary search and use them for IN, equality
  OR and ANY/SOME probes. Handle unordered inserts and key-changing live edits.
- Stream descending ROW_ID order on paged files with a bounded block-local
  directory. LIMIT can finish before reading earlier blocks.
- Keep live counts for each block. Skip fully deleted blocks and skip whole
  blocks for unfiltered OFFSET. Dense resident scans and exact resident
  membership lists can jump directly to their offset.
- Decode only columns referenced by a paged SQL statement. Read past
  unused variable-length payloads without allocating their text buffers.
  These indexes live in memory and require no migration of stored files.

# 0.24.0 — row-ID probes and table aggregates

- Use sparse bookmarks for paged ROW_ID membership. Read each candidate
  block once and apply the SQL predicate to rows, including live edits.
- Probe resident primary keys and row IDs for IN, equality OR chains and
  equality ANY/SOME over VALUES. Use these paths for SELECT, UPDATE and
  DELETE, including lists combined with other conditions using AND.
- Project stored columns directly for a resident ROW_ID equality. The
  one-call integer lookup API now also accepts these prepared queries.
- Resolve ROW_ID BETWEEN SYMMETRIC bounds at execution for resident and
  page-backed tables, including reversed parameter values.
- Answer eligible unfiltered combinations of COUNT, MIN(ROW_ID()) and
  MAX(ROW_ID()) from table cardinality and live endpoints. Counts include
  non-null columns, distinct primary keys, row IDs and literals. Paged
  extrema fall back to a scan when the corresponding edge was deleted.

# 0.23.0 — indexed point and membership reads

- Directly project stored columns for exact, single-table, in-memory primary-key
  equality lookups. Allocate one output slot per projected column on this path.
- Add db_lookup_integer for one-call nullable scalar reads with an INTEGER key
  binding. The DSADB Python point adapter uses it for hit and miss queries.
- Resolve positive IN lists and OR chains of primary-key equalities or IN lists
  through the DSA Robin Hood index. Accept literals and bound parameters,
  deduplicate physical slots, and honor ROW_ID scan direction. EXPLAIN shows
  PRIMARY KEY MULTI-PROBE. Paged files keep their existing scan paths.
- Add point misses to the native and adapter benchmarks; report block-timed
  native throughput for hits and misses separately from per-query percentiles.

# 0.22.0 — page-backed single-table SQL

Read live directories and snapshots with two pager frames per cursor, sparse ROW_ID bookmarks and a committed edit overlay. The CLI exposes page-scan counters.

# 0.21.0 — self-contained external group records

Group spills serialize counted TEXT bytes. In-memory runs own their text,
including arguments to aggregate-local DISTINCT. The run target counts text
payload bytes. Group keys, extrema, projected batches and grouped top-N entries
retain independent copies. Grouped expressions reuse per-row working memory.

# 0.20.1 — measurable engine heap budgets

The CLI accepts an explicit engine heap budget and reports peak bytes for SQL, live opens and sequential snapshot visits. The C visitor can return the same statistics.

# 0.20.0 — transactional DDL and SQL catalog queries

- Add DROP TABLE IF EXISTS, ALTER TABLE RENAME TO and RENAME COLUMN.
  Commit, rollback, savepoints, snapshot export and live recovery preserve
  catalog and row identities through name reuse.
- Add read-only information_schema views for tables, columns, primary-key
  constraints and key columns. Accept public-qualified user relation names.
- Add TRUNCATE RESTART IDENTITY. Both modes retire the old row directory and
  primary-key index as one journal entry and one WAL operation.
- Add a four-engine durable insert benchmark, exact verification on reopen,
  throughput and commit latency percentiles by batch size. The native read
  harness checks individual values and ordering and reports p99 and rate.

# 0.19.0 — generated tables and reproducible benchmark runs

- Stream integer and date series, including aliases, prepared arguments and
  WITH ORDINALITY. Use them as the first FROM source in joins and reports.
- Support VALUES pagination and TABLE sources for INSERT.
- Add combined and per-server Nix runners, isolated output directories,
  CSV summaries, p50/p95 plots and Git ignores for local artifacts.
  Move historical benchmark data to bench/reference.

# 0.18.0 — row expressions, string processing and conversions

- Standalone VALUES streams rows in input order. Corresponding columns
  share a result type, including numeric widening and DATE to TIMESTAMP.
  Prepared bindings participate in type inference on each type change.
- Compare row constructors with =, <>, <, <=, >, >= and IS [NOT] DISTINCT
  FROM. Ordering compares fields lexicographically.
- TABLE name supports ORDER BY, LIMIT, OFFSET and FETCH. TRUNCATE [TABLE]
  name [CONTINUE IDENTITY] uses transactional deletion and preserves the
  row ID sequence.
- Add ||, CONCAT, CONCAT_WS, UPPER, LOWER, REPEAT, REVERSE, REPLACE,
  SPLIT_PART, HEX, UNHEX, LPAD, RPAD, OVERLAY and ILIKE. Casing and ILIKE
  fold ASCII. REVERSE, padding and OVERLAY count UTF-8 scalar values.
  CONCAT skips NULLs. The || operator propagates NULL. SPLIT_PART accepts
  negative field numbers counted from the end.
- Add TYPEOF and TEXT and BOOLEAN cast targets. TRY_CAST returns NULL on
  value conversion failure. Unsupported source/target pairs are type errors.
  BOOLEAN accepts TRUE/FALSE or 1/0 with ASCII case-insensitive spelling.
- Add GCD, LCM, integer FACTORIAL (0 through 12), and POWER with a
  nonnegative INTEGER exponent and an exact numeric base. Add LAST_DAY,
  DAYS_IN_MONTH and IS_LEAP_YEAR on DATE and TIMESTAMP.
- Computed strings share an execution arena. Simple scans release prior
  batch strings on the next fetch. Materialized operations can retain
  computed strings until restart, reset or finalization.

# 0.17.0 — aggregate scans and prepared queries

- Read unrestricted COUNT(*) from the table's slot and deletion counts. Use
  a single pass for standalone SUM, MIN, MAX and COUNT on INTEGER columns.
- Reuse bound expression types across executions until parameter types change.
  Skip expression interpretation for single leaves. Reject losing top-N rows
  before projection for a single sort column and plain column projections.
- Add COUNT_IF(boolean), IF/IIF, IFNULL/NVL, LENGTH, SUBSTR and calendar field
  functions YEAR, QUARTER, MONTH, DAY, DAYOFYEAR, HOUR, MINUTE and SECOND.
- Compare against one-column VALUES lists using ANY, SOME or ALL and the six
  ordinary comparison operators, for example `v >= ALL (VALUES (1),(2))`.
- Ship native embedded benchmarks, latency plots and a Nix runner for
  temporary PostgreSQL and MariaDB servers.

- Choose a bounded DSA heap at execution time for eligible prepared queries
  with parameterized LIMIT or OFFSET. Rebound windows that exceed the run
  target use the regular sorter. See `db_sort_stats()` for the executed method.
- Add a verified single-client read benchmark with DSADB, SQLite, PostgreSQL
  and MariaDB adapters and JSON Lines output.

# 0.16.0 — stable row IDs and page-backed snapshot reads

- Add table-local row identities across transactions, recovery and compaction.
  SQL supports qualified IDs, point and range seeks, and forward and reverse
  single-table ID ordering.
- Add a bounded-memory C snapshot visitor and CLI table listing and scanning.
  Readers assign implicit IDs to legacy images and verify explicit IDs in
  sparse images.
- Add scalar and aggregate bit operations on 32-bit and 64-bit integers,
  plus the ANY and SOME boolean aggregate spellings.

# 0.15.0 — temporal types and calendar arithmetic

- Add native DATE, TIME and TIMESTAMP, optional fractional precision, ISO
  typed literals, casts, constructors and C bindings.
- Support UTC statement clocks and clock defaults, including INSERT SELECT
  and conflict updates. Store temporal schemas, defaults and values in
  snapshots, WAL and checkpoints.
- Add EXTRACT, DATE_TRUNC, TIMESTAMPADD, TIMESTAMPDIFF, date arithmetic and
  ISO week calculations. Promote DATE to midnight in timestamp comparisons
  and named joins. Extend BETWEEN with SYMMETRIC and ASYMMETRIC bounds.

# 0.14.0 — schema defaults and exact reporting

- Integrate composite and named joins, streaming groups, spillable DISTINCT
  aggregates, BIGINT and DECIMAL. Promote mixed numeric keys in named joins.
- Store typed column defaults and apply them to omitted insert columns,
  DEFAULT VALUES and explicit DEFAULT in writes and conflict updates.
- Add exact AVG, AVG(DISTINCT), FILTER, ROUND, TRUNC, FLOOR and CEILING.
- Add Unicode LEFT and RIGHT, directional TRIM, BIT_LENGTH, STARTS_WITH
  and ENDS_WITH.

# 0.13.0 — named joins and composite hash keys

- Support USING lists and NATURAL joins for INNER, LEFT, RIGHT and FULL joins.
- Build DSA Swiss maps on multiple ON equalities, including NULL-safe keys.
- Show composite hash plans in EXPLAIN and expose per-stage join counters.

# 0.12.0 — streaming group output and spillable DISTINCT aggregates

- Stream unordered completed groups into column batches after the GROUP BY
  input sort. EXPLAIN shows SORT GROUP STREAM for this execution path.
- Use the existing DSA-backed sorter for global and grouped COUNT(DISTINCT)
  and SUM(DISTINCT). SUM replays first occurrences in source order.
- Expose aggregate sort diagnostics through db_distinct_sort_stats() and
  --sort-stats. Add constrained-memory, cancellation, overflow, SQLite
  differential, I/O failure and retry coverage.

# 0.12.0 — BIGINT and exact DECIMAL

- Support signed 64-bit integer keys, exact decimals up to 38 digits,
  numeric casts, checked arithmetic, comparisons and aggregates.
- Add exact string C bindings and result views, and encode both types in
  snapshots, WAL and temporary sort runs.

# 0.11.0 — typed columns and conditional upserts

- Add CHAR(n) and CHARACTER(n) with UTF-8 validation, space padding and
  consistent comparison keys for joins, ordering, DISTINCT and grouping.
- Add signed 16-bit SMALLINT columns and primary keys with compact
  snapshot/WAL encoding and assignment range checks.
- Add Unicode SUBSTRING and POSITION. POSITION calls DSA's two-way search.
- Extend ON CONFLICT DO UPDATE with simultaneous scalar assignments, access
  to both row versions, an optional WHERE and indexed primary-key changes.
- Bind INSERT SELECT and conflict parameters in SQL order. Verify statement
  rollback, reopen, compatibility and corruption rejection.

# 0.10.0 — VARCHAR and import upserts

- Persist optional VARCHAR character limits in the catalog, snapshots and WAL.
- Validate UTF-8 and enforce limits on assignments and persisted rows.
- Add CHAR_LENGTH and CHARACTER_LENGTH.
- Support atomic primary-key conflict updates from excluded columns.

# 0.9.0 — outer joins, conditional SQL and inserts from queries

- RIGHT and FULL OUTER JOIN support hash, integer primary-key and nested-loop
  plans. Unmatched rows flow through later joins before WHERE.
- INSERT SELECT, DEFAULT VALUES and ON CONFLICT DO NOTHING use the existing
  atomic write and recovery path. CREATE TABLE accepts IF NOT EXISTS and a
  single-column integer PRIMARY KEY table constraint.
- Add simple and searched CASE, COALESCE, NULLIF, GREATEST and LEAST.
- Add IN lists, BETWEEN and bytewise LIKE with optional ESCAPE, and their
  negated forms. Add ABS, SIGN, MOD, %, OCTET_LENGTH and space trimming.
- Add EVERY/BOOL_AND and BOOL_OR with FILTER and NULL handling.
- Accept parameters for LIMIT, OFFSET and FETCH, LIMIT ALL, END, and
  COMMIT TRANSACTION / ROLLBACK TRANSACTION.

# 0.8.0 — spillable GROUP BY input

- Nonzero sort budgets select external sort grouping; zero retains DSA hash grouping.
- Sort evaluated group keys and FILTER-qualified aggregate arguments, using
  source ordinals to preserve checked integer SUM order.
- Reuse DSA Swiss DISTINCT maps across groups instead of retaining every
  group’s keys simultaneously. A single large DISTINCT set remains resident.
- Separate group input diagnostics via db_group_sort_stats and --sort-stats.
- Preserve the C89 API, DSA pin, WAL and snapshot formats.

# 0.7.0 — external DISTINCT, row limiting and compaction

- SELECT DISTINCT shares the external ORDER BY sorter. It removes duplicate
  projected tuples within each run and again when merging pairs of runs.
- FETCH FIRST/NEXT supports ONLY and WITH TIES. Peer comparisons use the
  user-specified ORDER BY keys across batch and temporary-file boundaries.
- IS [NOT] DISTINCT FROM and Boolean truth tests work in expressions and
  predicates. Primary-key and hash joins can use equality conjuncts alongside
  residual ON or WHERE conditions. NULL-safe hash joins retain matching NULLs.
- Embedders can choose a temporary directory per prepared plan and inspect
  execution counters. The CLI exposes `--temp-dir` and `--sort-stats`.
- VACUUM compacts committed history and deleted row slots in the existing
  live format. The supplied demo includes its readiness marker in Git clones.
- Added real stdio fault injection, allocator sweeps, constrained-memory and
  text-lifetime checks, cross-version reads, crash trials and SQLite comparisons.

# 0.6.0 — disk-backed ORDER BY

Full ordering can spill to temporary runs using the existing SQL comparator.
The embedded API and CLI accept a run-size target. Oversized top-N windows
can use the external sort. Snapshot and WAL formats remain compatible.

# 0.5.0 — hash joins and grouped expressions

Unindexed column equality joins build a temporary hash table through DSA.
Repeated right-side keys retain all matching rows. NULL keys, deleted rows,
nested left joins and repeated execution are covered by the tests. A build
that hits the database memory budget falls back to a scan.

GROUP BY accepts expressions, output aliases and ordinals. Aggregates accept
FILTER predicates, including in HAVING and ORDER BY. Filtered-out rows skip
argument evaluation. Distinct arguments are tracked within each group after
filtering.

# 0.4.0 — relational queries

The query executor supports chained inner, left outer and cross joins,
including self-joins and qualified wildcards. Simple joins on the right
input's integer primary key use its DSA Robin Hood index.

GROUP BY and HAVING support grouped reporting with COUNT, SUM, MIN and MAX.
DSA Swiss maps hold groups and DISTINCT sets. Multi-key ORDER BY supports
direction, NULL placement, expressions, aliases and ordinals. With a finite
LIMIT, a DSA min-max heap bounds sorting space by LIMIT + OFFSET.
EXPLAIN identifies the access path, join method, grouping and sorting strategy.

The on-disk formats and DSA pin are compatible with 0.3.1. The source archive
contains the supplied demo database. Extract into a fresh directory when an
existing checkout also holds a working database.

# 0.3.1 — prepared-read buffer reuse

This update starts from the user-supplied `dsa-db-0.3.0.zip`, verified against
its SHA-256 manifest. SQL features, transactions, storage formats, and pinned
dependencies are preserved.

Previously, every `db_execute()` freed and allocated the result vectors even
when a prepared SELECT retained the same projection types and batch size.
The engine now restarts the cursor while keeping reusable vector capacity.
Binding-dependent type changes rebuild the affected data arrays. Allocation
failure releases the partial batch and permits a later retry.

`db_reset()` still frees the buffers and releases the read guard.
`db_finalize()` still frees all statement resources. Borrowed results expire
at the same API boundaries. Cached capacity remains charged to the database's
memory budget. After `DB_DONE`, bind and execute again directly to reuse it.

New tests verify 1,000 lookups without allocation after warmup, explicit reset
returning memory, restarting an active cursor, INTEGER/NULL/TEXT/BOOLEAN type
transitions, embedded-NUL text, allocation failure and retry, and cleanup.
This removes a concrete source of overhead; no throughput improvement or
comparison with another database is claimed.

## Updating

Extract into a new source directory, or apply the separate patch from the
root of an unmodified 0.3.0 checkout. Keep database and snapshot files outside
the source replacement. Existing 0.3.0 storage formats remain unchanged.
The supplied `flake.lock` is unchanged; the package version is now 0.3.1.

```sh
nix flake check
nix run -- --database demo.db -e "SELECT name,balance FROM accounts WHERE id=1;"
```

Current validation is in `docs/validation.txt`. The original supplied release
record is retained in `docs/validation-0.3.0.txt` as historical evidence.
Nix checks were not rerun on this update host because Nix is unavailable.
