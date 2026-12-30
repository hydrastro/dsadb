# Performance and tuning

The settings that trade one cost for another, the structures you can choose, the optimizer, and the measurements.

**On this page:** [Settings: SET, SHOW and RESET of what the engine trades off](#settings-set-show-and-reset-of-what-the-engine-trades-off) · [Choose your structures: DSA's hash maps and ordered views](#choose-your-structures-dsas-hash-maps-and-ordered-views) · [Indexes](#indexes) · [Indexes on expressions, and UNIQUE indexes with WHERE](#indexes-on-expressions-and-unique-indexes-with-where) · [Statistics and the cost-based join order](#statistics-and-the-cost-based-join-order) · [Bitmap OR scans: disjunctions over indexes](#bitmap-or-scans-disjunctions-over-indexes) · [Column mirrors: aggregates a column at a time](#column-mirrors-aggregates-a-column-at-a-time) · [Simple queries at the speed of prepared ones, and stores that compact themselves](#simple-queries-at-the-speed-of-prepared-ones-and-stores-that-compact-themselves) · [Measure memory on your machine](#measure-memory-on-your-machine) · [Grouping wide and computed strings](#grouping-wide-and-computed-strings) · [Measure and interrupt a query](#measure-and-interrupt-a-query) · [Prepared integer point reads](#prepared-integer-point-reads) · [Ordered VALUES and composite predicates](#ordered-values-and-composite-predicates) · [Indexed tuple predicates](#indexed-tuple-predicates) · [Ordered joins](#ordered-joins) · [Streaming groups](#streaming-groups) · [Join filtering and profiling](#join-filtering-and-profiling) · [COUNT(DISTINCT) by radix sort, and sorts of 64-bit keys](#countdistinct-by-radix-sort-and-sorts-of-64-bit-keys) · [Primary key order, faster expressions, computed join keys](#primary-key-order-faster-expressions-computed-join-keys) · [Filtered scans, and subqueries in WHERE](#filtered-scans-and-subqueries-in-where) · [Period indexes: valid at a time, overlapping a range](#period-indexes-valid-at-a-time-overlapping-a-range) · [Keys pushed into views, subqueries and history](#keys-pushed-into-views-subqueries-and-history) · [Joins written in WHERE, and repeated correlated subqueries](#joins-written-in-where-and-repeated-correlated-subqueries) · [Run the benchmarks on NixOS](#run-the-benchmarks-on-nixos) · [The complete benchmark](#the-complete-benchmark) · [Benchmark indexed subqueries](#benchmark-indexed-subqueries) · [Latency against SQLite, PostgreSQL and MariaDB](#latency-against-sqlite-postgresql-and-mariadb) · [Latency: the Python module, fast filters and cached page blocks](#latency-the-python-module-fast-filters-and-cached-page-blocks) · [Benchmark results](#benchmark-results)

The sections below were written as each feature landed. Measurements name the machine and, in parentheses, the release they were taken on.

## Settings: SET, SHOW and RESET of what the engine trades off

The engine's switches are settings, for a connection: `SET name =
value`, `SET LOCAL` (to the end of the transaction), `RESET name | ALL`,
`SHOW name | ALL`, `current_setting(name [, missing_ok])`,
`set_config(name, value, is_local)`, `db_set_setting`/`db_get_setting`
from C, `--set name=value` on the command line. A rollback undoes a SET
made in its transaction, as PostgreSQL's does. A build changes a default
with `-DDSADB_DEFAULT_<NAME>=value` (a structure's as a string:
`-DDSADB_DEFAULT_GROUP_MAP='"robin_hood"'`).

A time (`wal_writer_delay`, `statement_timeout`, `lock_timeout`,
`log_min_duration_statement`) takes PostgreSQL's units: a number of
milliseconds, or a number with `us`, `ms`, `s`, `min`, `h` or `d`
(`SET lock_timeout = '1.5s'`), rounded to the nearest millisecond. `SHOW`
gives it in the largest unit it is a whole number of (`1500ms`, `2min`),
and `pg_settings` its milliseconds with the unit `ms`.

| setting | default | what it switches |
| --- | --- | --- |
| `synchronous_commit` | on | off: a commit returns once its log is written, synced at the next checkpoint, synchronous commit or close, or once the last sync is `wal_writer_delay` old: a system crash can lose those commits, never consistency (a killed process loses none) |
| `wal_writer_delay` | 200 | milliseconds: with synchronous_commit off, the most a crash can lose of an active database's commits |
| `checkpoint_pages` | 1024 | try a checkpoint after a commit once its log holds this many 4 KiB pages. Zero disables this trigger |
| `paged_wal_pages` | 0 | optional [paged writer limit](live-views.md#checkpoint-pressure-and-retries) in 4 KiB WAL pages including two metadata pages. Zero disables this limit |
| `statement_timeout` | 0 | milliseconds of processor time a statement may run before it is cancelled (57014); 0: no limit |
| `columnar_scans` | on | off: aggregate queries read rows, never the [column mirrors](#column-mirrors-aggregates-a-column-at-a-time) |
| `track_statements` | off (a server: on) | on: pg_stat_statements counts each statement an application prepares |
| `compact_ratio` | 2 | a live database rewrites its store after a commit once its log holds more than this many changes per live row, plus 65,536 (the server: at a moment with no transaction open); 0: only on VACUUM |
| `compaction_background` | on | a live store's automatic compaction (a resident store's or a paged writer's) runs in a forked child while the writer goes on ([background compaction](live-storage.md#compact-in-the-background)); off: the writer waits for it |
| `index_order` | auto | the ordered view of an index made without `WITH (order = ...)` ([structures](#choose-your-structures-dsas-hash-maps-and-ordered-views)) |
| `index_map` | swiss | the map of an index made without `WITH (map = ...)`: swiss, robin_hood or open |
| `unique_map` | swiss | the map of a UNIQUE key or primary key made from now on: swiss, robin_hood or open |
| `join_map` | swiss | the map a hash join builds: any of the seven |
| `group_map` | swiss | the map GROUP BY gathers its groups in: any of the seven |
| `distinct_map` | swiss | the map DISTINCT, set operations and DISTINCT aggregates keep the rows seen in: any of the seven |
| `concurrency_control` | pessimistic | how this session's transactions keep the rows they wrote: pessimistic, optimistic or adaptive(hot, window) ([schedulers](transactions.md#choose-your-scheduler-pessimistic-optimistic-or-adaptive)) |
| `deadlock_policy` | detect | what a statement does on a locked row: detect, no_wait, wait_die or wound_wait |
| `lock_timeout` | 0 | milliseconds a statement waits in the server for a locked row before it fails (55P03); 0: no limit |
| `hll_precision` | 12 | approx_count_distinct's sketch: 2^p one-byte registers per group (4 to 16), error about 1.04 / sqrt(2^p) |
| `join_collapse_limit` | 8 | a SELECT of up to this many base tables joined by inner and comma joins takes them in the order that costs least ([statistics](#statistics-and-the-cost-based-join-order)); 1: as written |
| `default_statistics_target` | 100 | ANALYZE samples 300 times this many rows and keeps up to this many most common values and histogram buckets per column |
| `default_transaction_isolation` | read committed | the level of a transaction that names none, and of an autocommit statement: read uncommitted, read committed, repeatable read or serializable |
| `serializable_isolation` | ssi | how SERIALIZABLE runs: ssi, beside the others with its dependencies watched ([serializable](transactions.md#serializable-beside-other-sessions-serializable-snapshot-isolation)); exclusive, keeping the database until it ends |
| `max_pred_locks_per_relation` | 256 | SERIALIZABLE: past this many keys of one table read or rows written, the whole table is held |
| `predicate_lock_map` | swiss | the map a SERIALIZABLE transaction keeps its holds in: any of the seven |
| `vector_index_scans` | on | off: `ORDER BY` a vector distance ranks every row instead of the rows an [HNSW index](sql.md#hnsw-indexes) proposes |
| `hnsw_ef_search` | 40 | the candidates an HNSW search weighs (at least the LIMIT): more finds more of the true nearest rows, slower |
| `hnsw_m` | 16 | links per node on each layer of an HNSW graph made from now on (twice that on the bottom layer) |
| `hnsw_ef_construction` | 64 | candidates weighed for each node an HNSW graph made from now on takes |
| `hnsw_keep_graphs` | on | snapshots and compactions keep each HNSW graph, so opening them finds it made; off: the first search after an open makes it |
| `hnsw_quantization` | none | int8: the nodes of an HNSW graph made from now on keep their vectors in eight bits each and a scale, half the graph's memory; the rows it proposes are still ranked exactly |
| `default_null_order` | nulls_first_on_asc_last_on_desc (a server: nulls_last_on_asc_first_on_desc) | where a sort key without NULLS FIRST or LAST puts NULLs: below every value as SQLite does, above every value as PostgreSQL does, or `nulls_first` or `nulls_last` either way (DuckDB's names); statements prepared after a change use it (`DSADB_DEFAULT_NULL_ORDER`) |
| `timestamptz_model` | standard (a server: postgresql) | how a TIMESTAMP WITH TIME ZONE reads: in its own displacement, as SQL has it, or as PostgreSQL's timestamptz, an instant shown, extracted, truncated, formatted and moved by days and months in the session's zone (`DSADB_DEFAULT_TIMESTAMPTZ_MODEL`) |
| `boolean_text` | standard (a server: postgresql) | how a BOOLEAN reads as text: `TRUE` and `FALSE`, as SQL's CAST writes them, or PostgreSQL's `true` and `false` from a cast or `\|\|` and `t` and `f` from `concat` (`DSADB_DEFAULT_BOOLEAN_TEXT`) |
| `interval_model` | standard (a server: postgresql) | what `INTERVAL` means: SQL's year-month or day-time interval, or PostgreSQL's interval of months, days and microseconds ([PostgreSQL's interval](sql.md#postgresqls-interval)); statements prepared after a change use it (`DSADB_DEFAULT_INTERVAL_MODEL`) |
| `at_time_zone` | standard (a server: postgresql) | what `AT TIME ZONE` means: SQL's (the instant in the zone) or PostgreSQL's (a timestamptz becomes the zone's local timestamp, a timestamp the instant whose local time it is); statements prepared after a change use it (`DSADB_DEFAULT_AT_TIME_ZONE`) |
| `graph_adjacency` | auto | how MATCH ANY's native search finds the edges: `index` follows an index on the edge table's source column (and its destination, both ways), reading only the edges it reaches; `build` reads every edge into a compressed sparse row; `auto` follows the index unless the starts are many or the search has read a quarter of the edges ([graph queries](named-graph-query.md)) |
| `incremental_maintenance` | statement | when incremental materialized views are kept: after each statement, or once at COMMIT from all of a transaction's changes ([incremental views](sql.md#incremental-materialized-views)) |

With synchronous_commit off a one-row commit through the Python module
took 15 µs at the median (on: 53 to 64 µs, the fsync's). `db_sync`
makes every commit durable at once; `db_set_group_commit` leaves the
syncs owed to it, which is how the server commits.

## Choose your structures: DSA's hash maps and ordered views

Every hash map the engine builds is one of DSA's seven, with its own
parameters, and every index keeps its values in order in a structure you
choose, among a sorted array and six of DSA's trees that count their
subtrees:

```sql
SET join_map = 'cuckoo(ways=3, slots=8)';      -- hash joins
SET group_map = robin_hood;                      -- GROUP BY
SET distinct_map = 'extendible(bucket=32)';      -- DISTINCT, UNION, INTERSECT, EXCEPT, COUNT(DISTINCT)
SET unique_map = 'open(probe=double)';           -- UNIQUE keys and primary keys made from now on
CREATE INDEX orders_day ON orders (day) WITH (map = robin_hood, order = 'ab(a=16, b=64)');
CREATE INDEX orders_ref ON orders USING hash (ref);       -- equality only: no ordered view
ALTER INDEX orders_day SET (order = avl);                 -- rebuilt, in the transaction
ALTER INDEX orders_day RESET (map, order);                -- back to the defaults
SELECT * FROM dsadb_indexes;     -- each index: method, map, ordered view, its entries and height
SELECT * FROM dsadb_structures;  -- every kind, its parameters, the settings that take it
```

The maps (`join_map`, `group_map`, `distinct_map`; `unique_map` and
`index_map`, and an index's `WITH (map = ...)`, for the three whose
reserved room is a promise):

| map | parameters | what it is |
| --- | --- | --- |
| `swiss` (default) | | Swiss table: open addressing that matches a word of control bytes at a time (Abseil, hashbrown) |
| `robin_hood` | | linear probing whose entries yield to ones further from home; deletion shifts back, no tombstones |
| `open` | `probe=linear\|quadratic\|double`, `discipline=fcfs\|lcfs\|robin_hood` | open addressing with a chosen probe sequence and collision discipline |
| `cuckoo` | `ways=2..4`, `slots=1..8`, `stash=0..120` | d-ary bucketized cuckoo hashing (Pagh and Rodler): a lookup probes at most ways × slots places |
| `coalesced` | `insertion=late\|early`, `address=1..100` (% of the table) | coalesced hashing (Williams; Vitter): chains through the table's own slots, overflow to a cellar |
| `linear` | `split=load\|overflow`, `bucket=1..120`, `load=1..100` (%) | linear hashing (Litwin): grows and shrinks one bucket at a time |
| `extendible` | `bucket=1..120` | extendible hashing (Fagin et al.): a directory of buckets that split one at a time |

A UNIQUE key's or an index's map takes its rows after they are placed,
from room reserved before, so it must not fail then: `unique_map`,
`index_map` and `WITH (map = ...)` take `swiss`, `robin_hood` or `open`,
the three whose reserve is a promise; cuckoo hashing's room is a
likelihood, and coalesced, linear and extendible hashing reserve none.
The engine's hashes are 32 bits wide, so a cuckoo or extendible map can
meet more keys with one full hash than its buckets and stash take: it
then moves its entries to a Swiss table and goes on.

A number hashes as the comparisons that meet it see it: an integral one
within 64 bits as its integer, a `DOUBLE PRECISION` that is not integral
by its bits, and a `DECIMAL` that is not integral by the double it
converts to, made from its digits by one division when it has at most 15
of them. Nothing is formatted as text on the way, so an index over a
vector column of 128 elements is kept 25 times faster than when each
element was hashed by its shortest decimal digits: a snapshot of 20,000
such rows with an HNSW index loads in 0.09 s instead of 2.3 s.

Distances between vectors and a column mirror's integer sums run in four
lanes, so four additions are under way at once instead of each waiting
for the last ([SIMD loops](build-profiles.md#simd-loops)): on 100,000
vectors of 128 dimensions an exact `ORDER BY embedding <+> ? LIMIT 10`
went from 71 to 24 ms and `<->` from 27 to 24 ms, and `SELECT SUM(x)`
over a million rows from 5.5 to 0.7 ms. A sum that cannot leave the
INTEGER range (the column's largest magnitude times its values) skips
the check per value; one that can goes on as the BIGINT it is past it.

The ordered views (`index_order`, and an index's `WITH (order = ...)`),
which ranges, `IN` lists, `LIKE 'prefix%'`, `ORDER BY ... LIMIT` and
`MIN`/`MAX` read:

| order | parameters | what it is |
| --- | --- | --- |
| `auto` (default) | | the sorted array while reads dominate; once writes keep coming between reads of a view of 4,096 pairs or more, an `ab(a=16,b=64)` tree |
| `array` | | a sorted array: the cheapest reads; writes are noted and merged in one pass by the next reader |
| `ab` | `a=2..60`, `b=3..120` (2a − 1 ≤ b; 4, 8) | (a,b)-tree (Huddleston and Mehlhorn) with subtree counts and linked levels: rank and select in O(log n), steps in O(1) |
| `weight_balanced` | `delta=1.1..12.7`, `gamma=1.0..12.6` (3, 2) | BB[α] tree (Nievergelt and Reingold), rotations chosen by delta and gamma |
| `randomized` | | randomized binary search tree (Martínez and Roura): balanced in expectation whatever the order of writes |
| `treap` | | treap with subtree sizes (Aragon and Seidel) |
| `avl` | | AVL tree with subtree sizes |
| `chromatic` | `deferred=off\|on`, `routers=pointer\|inline` | chromatic tree (Nurmi and Soisalon-Soininen): a red-black tree with relaxed balance; deferred, a reader takes a burst of writes in and rebalances once |
| `none` | | no ordered view (as `USING hash`): ranges and ORDER BY read the table, equality still uses the map |

Every structure but `none` also takes `keys=1..4`: how many of its index's
columns a pair holds (`avl(keys=1)`, `array(keys=2)`). All of them, up to
four, by default: each one past the first costs a value per row (32 bytes,
a string's copy too) and serves equalities on the columns before it.
`DSADB_ORDER_KEYS_MAX` and `DSADB_ORDER_KEYS` set the most and the default
at compile time. On 200,000 rows with an index on `(u, at)` and 1,000
users, both in memory, prepared once and run with new parameters through
each one's C API, here (queries per CPU second, the median of seven runs):

| query | dsadb | SQLite |
| --- | --- | --- |
| `SELECT id FROM t WHERE u = ? ORDER BY at DESC LIMIT 20` | 317,000 | 503,000 |
| `SELECT count(*) FROM t WHERE u = ? AND at BETWEEN ? AND ?` | 617,000 | 1,018,000 |

Reading only the first column, as before, these ran 34,800 and 102
times a second. What is left of the gap is each execution's fixed cost
(binding, setting up the run, a BIGINT's text).

Writers never touch a view: they note the rows they change, and the next
reader takes the notes in, merged into the array in one pass over it, or
inserted into a tree in O(log n) each; a tree's positions are its ranks,
so every reader (ranges, cursors, ORDER BY's runs of equal values) reads
any of them alike. What that costs and buys, from `bench/structures.py`
on 50,000 rows (operations per second, the median of three runs):

| case | default | others |
| --- | --- | --- |
| an insert, then `ORDER BY k LIMIT 10` from a random key | auto 148,674 | ab(16,64) 155,038; ab 132,071; avl 104,895; weight_balanced 101,345; treap 95,796; randomized 85,285; chromatic 75,393; array 1,331 |
| a 40-key range, no writes | auto 522,502 | array 563,261 (auto's own structure here: the gap is noise); ab(16,64) 458,565; ab 417,390; weight_balanced 354,944; avl 332,190; randomized 305,618; treap 302,048; chromatic 290,979 |
| equality on a text key | swiss 1,248,866 | robin_hood 1,220,368; open(linear, robin_hood) 1,195,899; open(double) 1,105,801 |
| GROUP BY a text key, 5,000 groups | swiss 171 | coalesced 181; open(double) 164; extendible(32) 164; open(linear, robin_hood) 162; robin_hood 149; cuckoo 142; linear 134 |
| a hash join on a text key | swiss 144 | robin_hood 135; extendible(32) 134; open(double) 126; cuckoo 123; coalesced 122; linear 110 |
| COUNT(DISTINCT) of two text columns | swiss 93 | robin_hood 81; open(double) 75; coalesced 68; extendible(32) 68; cuckoo 52; linear 46 |
| bulk inserts under a UNIQUE key | swiss 1,047,255 rows/s | open(double) 976,756; robin_hood 851,755; open(linear, robin_hood) 807,094 |

A sorted array alone merges every write into the
whole view before the next range read: a hundred times slower than a tree
for a table that takes writes between its range reads, which is what
`auto` notices. Swiss tables won every map case but GROUP BY, where
coalesced hashing was 6% ahead, so they stay the default; which map wins
depends on the keys, the memory and the machine, and it can be
measured in place. A single INTEGER key's hash joins and GROUP BY keep
their own open-addressing tables, which no setting changes: the maps
serve text, other types and keys of several columns.

An index's structures are its own: the store and the log keep them,
dumps write `USING` and `WITH`, `pg_indexes`, `pg_get_indexdef` and
psql's `\d` show them, and `pg_class.relam` is the method's (`hash`
405). A build changes any default: `-DDSADB_DEFAULT_INDEX_ORDER='"ab"'`,
`-DDSADB_DEFAULT_JOIN_MAP='"cuckoo(ways=3)"'`. PostgreSQL's own storage
parameters (`fillfactor`, `fastupdate`, `lists`, `m`, ...) are read and
mean nothing here, as before.

## Indexes

```sql
CREATE INDEX orders_customer ON orders (customer_id);
CREATE INDEX ON line (sku, warehouse);                 -- named line_sku_warehouse_idx
CREATE UNIQUE INDEX IF NOT EXISTS customer_email ON customer (email);
EXPLAIN SELECT * FROM orders WHERE customer_id = ?;    -- SEARCH USING INDEX orders_customer
CREATE INDEX orders_placed ON orders (placed_at);
EXPLAIN SELECT * FROM orders WHERE placed_at >= ? AND placed_at < ?;
                                                       -- RANGE USING INDEX orders_placed
EXPLAIN SELECT * FROM orders ORDER BY placed_at DESC LIMIT 20;
                                                       -- ORDER USING INDEX orders_placed | TOP-N IN INDEX ORDER
CREATE INDEX posts_user_at ON posts (user_id, at);
EXPLAIN SELECT * FROM posts WHERE user_id = ? ORDER BY at DESC LIMIT 20;
                         -- RANGE ON 1 COLUMN IN ORDER USING INDEX posts_user_at | TOP-N IN INDEX ORDER
EXPLAIN SELECT count(*) FROM posts WHERE user_id = ? AND at >= ?;
                                                       -- RANGE ON 2 COLUMNS USING INDEX posts_user_at | AGGREGATE
EXPLAIN SELECT count(*) FROM orders WHERE placed_at < CAST(? AS DATE);
                                                       -- RANGE USING INDEX orders_placed | AGGREGATE
CREATE INDEX orders_status ON orders (status);
CREATE INDEX customer_name ON customer (name);
EXPLAIN SELECT * FROM orders WHERE status IN ('new', 'held');
                                                       -- IN-LIST RANGE USING INDEX orders_status
CREATE TABLE members (team INTEGER, member TEXT, PRIMARY KEY (team, member));
EXPLAIN DELETE FROM members WHERE team = ? AND member IN (?, ?, ?);
                            -- DELETE | SEARCH USING UNIQUE KEY members_pkey MULTI-PROBE
EXPLAIN SELECT * FROM customer WHERE name LIKE ? || '%';
                                                       -- PREFIX RANGE USING INDEX customer_name
EXPLAIN SELECT max(placed_at) FROM orders;             -- SCAN TABLE | MIN/MAX FROM INDEX
CREATE INDEX notes_fts ON notes USING GIN (to_tsvector('english', body));
EXPLAIN SELECT id FROM notes WHERE to_tsvector('english', body) @@ websearch_to_tsquery('english', ?);
                                                       -- TEXT SEARCH USING INDEX notes_fts
DROP INDEX IF EXISTS orders_customer;
SELECT * FROM information_schema.indexes;
```

A secondary index maps the hash of its key columns to a chain of the rows
holding that key, kept current by every INSERT, UPDATE, DELETE, upsert,
MERGE, TRUNCATE, VACUUM and ROLLBACK, and rebuilt from the rows when a
database loads. When WHERE has equalities between every column of an index
and constants, parameters, outer references (correlated subqueries) or
values a run computes once from them, the scan reads only that chain; the
whole WHERE still runs on each candidate. A computed value is one such as
`CAST(? AS UUID)`, `?::text`, `lower(?)` or `? + 1`, which is worked out
before the probe (a failure leaves the WHERE to meet it as a scan would);
one that changes from row to row (random(), uuid(), user functions) is not
probed. ORMs and drivers write such casts: on 100,000 rows keyed by UUID,
`WHERE id = ?::uuid` took 2.1 µs instead of 10.7 ms, and `WHERE id IN
(?::int, ?::int, ?::int)` on an INTEGER key 1.2 µs instead of 14.7 ms.
UNIQUE constraints and unique indexes serve the same lookups through their
maps. A WHERE that holds nothing but a UNIQUE key's equalities (and the
IN list it probes) is decided by the map: its rows need no other test, so
`HMGET` of ten fields, one statement `WHERE k = ? AND f IN (...)`, takes
37,000 instructions instead of 66,000. Without a primary-key path the
planner prefers a UNIQUE key, then the widest covered index. An IN list of
constants, parameters or computed values (up to 64)
on one column of a UNIQUE key, or of an index of two columns or more,
the key's other columns equal, probes the key once for each value
(`MULTI-PROBE`, PostgreSQL's array scan of an index); NULLs in the list
match nothing, a repeated value reads its rows once. So does
`col = ANY (array)`, an array parameter or `ARRAY[...]` whose elements are
the list (any number of them), as drivers pass a list in one parameter
(`WHERE id = ANY($1)`); on the primary key, on a UNIQUE key and on an
index's first column it reads only the elements' rows. On 100,000 rows,
`WHERE id = ANY(?)` with three ids took 1.3 µs instead of 8.4 ms, with a
hundred 12 µs instead of 120 ms. A UNIQUE key so
probed comes before an index whose columns are all equal, a listed index
only when it is wider. On a 200,000-row table keyed by `(k, m)`, a
DELETE of two members of one `k` took 0.027 ms instead of 17 ms. Foreign
key actions and checks find referencing rows through an index on the
referencing columns instead of scanning the child table. A unique index
enforces uniqueness like a UNIQUE constraint but is not one: it is
dropped with DROP INDEX and does not appear in `table_constraints`.
Indexed columns cannot be dropped. Index names are unique in the
database. Prepared statements on a table are prepared again after CREATE
INDEX or DROP INDEX on it (C callers see `DB_STATE`, "prepare again"; the
Python module does it for them), so they plan with the indexes the table
has.

Ranges and ORDER BY use an index's columns in order too. The first
statement that needs it builds the index's ordered view: each row's values
of the index's columns (all of them, up to four; `keys=n` in the index's
order spec keeps the first n, as below), in order with NULLs first; later
writes note the rows they link, and the next reader merges them in. WHERE
bounds on the first column (`<`, `<=`, `>`, `>=`, `BETWEEN`, or `=` on the
first column of a longer index) read just the rows between them (`RANGE
USING INDEX`); when the bounds are the whole WHERE the rows need no other
test, and `count(*)` counts them. Equalities on the first columns (to
constants or parameters), then bounds on the next column or ORDER BY it,
read just the rows that agree with them (`RANGE ON n COLUMNS USING
INDEX`), as equalities on two columns or more do alone: a timeline's
`WHERE user_id = ? ORDER BY at DESC LIMIT 20` reads twenty rows, and the
WHERE still judges each. A range
that holds much of the table scans it instead. A bound may be computed,
as `CAST(? AS DATE)`, `? + 1`, `lower(?)` or `now() - INTERVAL '1' DAY`
(the clock is read once per execution): it is worked out once per
execution, unless it changes from row to row (random(), uuid(), user
functions), when the WHERE reads every row. `col IN (values)` and
`col = ANY (array)` read each value's rows (`IN-LIST RANGE USING INDEX`),
and `col LIKE pattern [ESCAPE
e]` the rows whose text begins with the pattern's literal prefix
(`PREFIX RANGE USING INDEX`; LIKE compares bytes, case-sensitive, and the
WHERE judges the rest of the pattern); a pattern that opens with `%` or
`_` has no prefix. MIN and MAX of the column, alone in an aggregate over
the table or over a range of the same column, come from the ends of the
view without reading rows (`MIN/MAX FROM INDEX`); among values that
compare equal, as times with different zones, the one in the row a scan
meets first. ORDER BY the column under
a LIMIT reads rows in that order, NULLs where the ORDER BY puts them and
ties in the order of the index's later columns, then table order, and
stops once no later row can enter the result
(`ORDER USING INDEX`), with or without a range on the same column. Given
a range on one index and an order on another index or the primary key,
the cheaper is chosen at execution from the range's size. Indexes on an
expression serve all of this on that expression. Strings under a
collation, or of an enumerated type, compare otherwise than as stored, so
their indexes serve none of this, and the WHERE reads the table. `USING
BTREE`, `ASC` and `DESC` are accepted; the view is read either way.

Text searches use an index of tsvectors: an index on `to_tsvector(...)`
(or `setweight`/`strip` of one), on a generated column of tsvectors, or
on a TSVECTOR column. The first `vector @@ query` that names it builds
an inverted index over the rows' tsvectors (the hidden column of an
expression index already holds them, so nothing is split again), and
writes are folded in at the next search. The query's lexemes name the
candidate rows (`TEXT SEARCH USING INDEX`): AND intersects, OR unites,
NOT complements and a prefix (`ab:*`) unites the lexemes it begins.
Those rows are the matches when the query has no phrase and no weights;
otherwise each is judged from a forward index of the rows' lexemes,
positions and weights, built when first wanted, so phrases (`<->`,
`<N>`) need no row either. A query alone in the WHERE then answers
`count(*)` without reading rows, and, while rows have come in ascending
INTEGER primary keys (the inverted index is built in key order), `ORDER
BY` the key `LIMIT n` stops at the first n matches. Where the WHERE has
more conditions, or the search sits under OR or NOT, the WHERE still
checks the rows, reading the stored tsvector instead of splitting each
document again. A TSVECTOR column that holds a value that is no
tsvector, which @@ splits as a document, makes the index give up and the
search read the table, until the next write.
An index on an array column answers PostgreSQL's `a @> b`, `a <@ b`
and `a && b`, either way round, as its GIN over arrays does (`ARRAY
SEARCH USING INDEX`): the first such search builds an inverted index of
the rows' elements (each element that is not NULL, numbers by value, and
a mark for an empty array), and writes are folded in at the next search.
`@>` takes the rows with every element of b, `&&` those with one, `<@`
those with one or none at all; the WHERE then judges them. A `b` with a
NULL element finds nothing for `@>` and an empty one reads the table.
On 200,000 rows of three tags each, here, `tags @> ARRAY['w5']` (200
rows) took 64 µs instead of 28 ms and `tags && ARRAY['w5', 'w6']` 134 µs
instead of 31 ms; building the index took the first search 94 ms.

`USING GIN`, `GIST` and the other methods are accepted alike. On a paged
table (a snapshot or a live store read paged) a `USING GIN` index's
lexeme postings serve the same searches, reading few pages ([paged text
search](paged-secondary.md#text-search)).

MySQL's spellings are read too: `KEY name (columns)`, `INDEX`, `UNIQUE
KEY`, `FULLTEXT KEY` and `SPATIAL KEY` inside CREATE TABLE, `ALTER TABLE
... ADD INDEX | KEY | UNIQUE INDEX` and `DROP INDEX | KEY name`, prefix
lengths (`name(20)`, which index the whole value) and `USING BTREE`
before or after the columns. A MySQL index name already used by another
table's index becomes `table_name`. An index on an expression, and a
UNIQUE index with WHERE, work as "Indexes on expressions" describes; an
ordinary index with WHERE indexes every row, which serves the same
queries.

## Indexes on expressions, and UNIQUE indexes with WHERE

```sql
CREATE UNIQUE INDEX users_email ON users (lower(email));
SELECT * FROM users WHERE lower(email) = 'ann@example.com';  -- SEARCH USING UNIQUE KEY users_email
CREATE UNIQUE INDEX one_live_name ON items (name) WHERE NOT deleted;
ALTER TABLE orders ADD COLUMN total_cents BIGINT GENERATED ALWAYS AS (qty * price_cents) STORED;
```

An index may have one expression among its parts. Its value is kept in
a hidden generated column, computed by every write, so the index is as
current as any other; equalities on the expression use it (EXPLAIN shows
it), a UNIQUE one enforces it, and statements never see the column
(`SELECT *`, INSERT without a column list, MERGE, views, information_schema,
SHOW CREATE TABLE and dumps, which show the index as it was written). A
UNIQUE index with WHERE constrains only the rows its condition keeps. An
ordinary index on more than one expression, or on an expression whose
type a column could round (DECIMAL, intervals), is accepted on its plain
columns as before; a system-versioned table takes no expression index.
`ALTER TABLE ... ADD COLUMN ... GENERATED ALWAYS AS (expr)` computes the
column for the rows already there, and generated columns can be dropped.

## Statistics and the cost-based join order

```sql
ANALYZE;                                   -- or ANALYZE orders, customers
SELECT attname, null_frac, n_distinct, most_common_vals, histogram_bounds, correlation
  FROM pg_stats WHERE tablename = 'customers';
EXPLAIN SELECT count(*) FROM items i JOIN orders o ON i.order_id = o.id
          JOIN customers c ON o.customer = c.id WHERE c.country = 'IT';
-- SCAN TABLE | JOIN ORDER BY COST (c, o, i) | FILTER LEFT INPUT | INNER HASH JOIN | ...
SET join_collapse_limit = 1;               -- the order as written
```

`ANALYZE` reads a sample of each table's rows (all of them up to 300 times
`default_statistics_target`, 100: 30,000; past that a reservoir, Vitter's
algorithm R) and keeps PostgreSQL's statistics per column: the fraction of
NULLs, the average width, the number of distinct values (exact when every
row was read, else Haas and Stokes's Duj1 estimate), the most common values
and their frequencies, an equi-depth histogram of the others, and the
correlation between their order and the rows'. `pg_stats` shows them in
PostgreSQL's form (`n_distinct` negative where it grows with the rows).
The planner analyzes a table of 1,000 rows or more itself when it has no
statistics, when its committed changes since outnumber a tenth of its rows
and 50 (PostgreSQL's autovacuum thresholds), or when its columns changed.

With them a SELECT whose FROM is two to `join_collapse_limit` (8) base
tables joined by inner and comma joins takes its tables in the order that
costs least. The executor runs joins left deep, each table probed by a key
of the tables before it (its primary key or an index, else a hash table
built once) or scanned for each of their rows without one; the cost model
counts those row operations from each table's rows (exact: they are in
memory), the selectivity of its own conditions (most common values and the
histogram, else PostgreSQL's defaults) and, for each equality between two
tables, 1 / the larger number of distinct values. A probe counts the rows
of its key it reads (the table's rows over the column's distinct values),
none past one through a unique key its columns cover, and the search
before them through an ordered index (a composite key's companion, or an
index of more columns than the probe has): log2 of the rows, a comparison
each worth half a scanned row. Q12 joined 15,000 orders to their lines
through the lines' composite key, a search for each order; it now reads
the lines first, keeps the few hundred its dates and modes pass, and
finds each one's order by its primary key (17 ms to 9 ms, PostgreSQL 10
ms).
The table's own conditions read the probed rows after: joining 2,000 parts
first to 60,000 order lines by an index on the part, where a range of
ship dates keeps one line in 80, reads every line and lost to reading
the lines first (25 ms to 11 ms). A dynamic program over
the subsets of tables (Selinger et al., System R) finds the order up to
12 tables, a greedy choice past that. The order changes only when it costs
under half the written order and that is at least 10,000 row operations,
so small queries keep their plans. LEFT JOINs after the inner and comma
joins keep their place while the tables before them move (their input is
the same rows whatever the order); LIMIT (but over grouped rows), LATERAL,
USING, NATURAL, RIGHT and FULL joins and derived tables keep the written
order. Subqueries in WHERE and the select list read the joined rows by
their names, so they move with them: a WHERE that holds one still filters
each table by its own conditions before the next join, then runs whole
after the last. ON conditions go to the first
join where all their tables are; `SELECT *` lists the columns in the order
written; `EXPLAIN` names the order. A correlated subquery's equality with
the outer row reads an ordered index led by its column, or the prefix of
a composite key (its companion), before building an automatic index.

Over 60,000 order lines, `bench/decision.py`'s Q21 (suppliers of one
nation whose lines kept orders waiting, with EXISTS and NOT EXISTS over
the lines of the same order) went from 50 ms to 4 ms (PostgreSQL 6 ms),
Q17 (a correlated average per part) from 12 ms to 0.2 ms, and Q5 (six
tables) from 38 ms to 11 ms.

What it buys: three tables of 3,000 rows written as a cross join first
(`FROM t1, t2, t3 WHERE t1.k = t3.k AND t2.k = t3.k2`) ran in 339 ms, and
in 0.4 ms reordered; items (400,000) to orders (200,000) to customers
(20,000) filtered on the last, with indexes on the join columns, 173 ms
and 41 ms. `tests/optimizer.py` checks the statistics against data whose
statistics are known, then runs random queries over three to six tables
of random sizes and distributions, with and without reordering, and
compares their answers (rows, and columns in order).

## Bitmap OR scans: disjunctions over indexes

```sql
SELECT * FROM orders WHERE customer = 42 OR referrer = 42;   -- two indexes, no scan
EXPLAIN SELECT * FROM t WHERE a IN (1, 2) OR b BETWEEN 10 AND 12 OR id = 7;
--   ... BITMAP OR USING INDEX ta, INDEX tb, INTEGER PRIMARY KEY
```

A WHERE, or one of its conjuncts, that is a disjunction of terms an index
answers (`column = value`, `IN (values)`, `<`, `<=`, `>`, `>=`,
`BETWEEN`) would otherwise scan every row: no single index answers an
OR. Instead, each term's rows come from its own index (the INTEGER primary key's
keymap or key order, a one-column UNIQUE map, an index's hash chains or
ordered view) into a roaring bitmap from DSA; the union is read in slot
order and the WHERE checked again on each row. Up to 64 terms; a term
its index cannot answer for the values given (another type, a
collation), or a union past half the table, leaves the scan to read
every row. On a million rows with indexes on `a` and `b` (median through
Python, the same rows from all three):

| WHERE | every row scanned | bitmap OR | SQLite |
| --- | --- | --- | --- |
| `a = 5 OR b = 7` (17 rows) | 29.9 ms | 0.004 ms | 0.005 ms |
| `a IN (1, 2, 3) OR b BETWEEN 10 AND 12` (54) | 55.6 ms | 0.008 ms | 0.016 ms |
| `a = 5 OR b = 7 ORDER BY id` | 32.1 ms | 0.004 ms | 0.005 ms |
| `id = 77 OR a = 9 OR b < 3` (40) | 37.5 ms | 0.004 ms | 0.003 ms |

`tests/bitmaps.py` builds random tables and disjunctions and compares
every result with a scan's (`(...) IS TRUE`), then runs UPDATE and
DELETE through them against a twin table.

## Column mirrors: aggregates a column at a time

For an ungrouped aggregate, `EXPLAIN ANALYZE` appends `USED COLUMN MIRROR`
to the plan when the mirror answered it. `USED KEY RANGE` identifies a
resident primary-key range probe that supplied the candidate rows.
These markers describe the current execution. Plain `EXPLAIN` still
shows the plan before binding.

An aggregate query over one table can run over arrays of the table's
INTEGER, DECIMAL, DOUBLE PRECISION, DATE, TIME, TIMESTAMP and VARCHAR
or TEXT columns instead of its rows, as a column store reads them. The
first such query builds an array for each column it reads, in one pass
over the rows; the queries after it read only the arrays, a column at a
time, until a write changes the table. `SET columnar_scans = off` (or a
build with `-DDSADB_DEFAULT_COLUMNAR_SCANS=0`) keeps every query on rows.

Each array holds a column's values as 64-bit keys that sort as the
values do: an INTEGER as itself, a DECIMAL as its digits at the
column's scale (12.34 in a DECIMAL(10,2) as 1234), a DATE, TIME or TIMESTAMP as
microseconds from day 0, a DOUBLE as its bits with the negative ones'
magnitude flipped, a string as its code in the column's dictionary
(each distinct string numbered in the order the rows show it). A column
with a value that has no key (a DOUBLE -0.0, which equals 0.0 but
prints apart; a DECIMAL whose digits pass 63 bits, or whose scale is
not the column's) stays on rows, as do zoned datetimes, whose UTC instant is
not their whole value, and strings under a collation other than the
default, CHAR columns and enumerations, whose equality is not their
bytes'.

What the arrays answer: `COUNT(*)`; `COUNT`, `MIN` and `MAX` of any of
those columns (strings by code point, as the default collation orders
them: the codes the kept rows hold are marked, then their strings
compared once each); `SUM` and `AVG` of INTEGERs; `SUM` and `AVG` of
DECIMALs as the exact total of their keys (grouped too for `SUM`; a
total past 63 bits goes through the fold instead), and of DOUBLEs through the
row path's own fold, over the values in the rows' order, so the
rounding is the same; a WHERE of comparisons (`=`, `<>`, `<`, `<=`,
`>`, `>=`, `BETWEEN`) between a column, or an INTEGER column modulo a
constant, and constants or parameters of the column's type (or INTEGERs
against a DOUBLE, and INTEGERs or DECIMALs of any scale the column holds
exactly against a DECIMAL: `amount > 500.25` in a DECIMAL(10,2), not
`amount > 500.255`, which stays on rows), and `=`, `<>`, `<`, `<=`, `>`, `>=` and `BETWEEN`
between a string column and strings (equality by code; an ordering by a
table of the codes that pass, made once per query from the dictionary;
a string no row holds matches nothing, at once), `IN` and `NOT IN` a list
of such constants or parameters (a table of the keys when they span
65,536 or fewer, a sorted list searched past that, a string column's
codes; with a NULL in the list no row is FALSE), and `IS [NOT] NULL`,
joined by AND, OR and NOT, nested (a conjunction narrows one mask of the
rows for which each term is TRUE; with OR or NOT each operand is a pair
of masks, TRUE and FALSE, combined as three-valued logic combines them);
`GROUP BY` one INTEGER column, such a
column modulo a constant, a DATE column or a string column, or two to
four INTEGER, DATE or string columns (a row's slot combining each key's,
with one slot per key for NULL), with HAVING, ORDER BY, LIMIT and
cursors over the groups. Groups come out in
the order the row scan gives them even without ORDER BY: the mirror
fills the scan's hash map in the scan's order, presizes it where the
scan does, copies string keys as the scan does, and leaves the query to
the scan when the keys' text would pass the sort budget. Anything else (joins, other
expressions, a DATE compared with a TIMESTAMP, an explicit COLLATE, DISTINCT or FILTER, tables of fewer than
64 rows) runs on rows as before. The results are the same either
way, the groups in the same order, and a SUM past the INTEGER range goes
on as a BIGINT as it does on rows; a randomized test compares the two paths after
inserts, updates, deletes, rollbacks, savepoints, cascades, VACUUM,
ALTER TABLE and reopening, with each grouping strategy.

On a million rows of a DECIMAL(10,2) `amount` in 50 regions, `SUM(amount)`
took 0.7 ms on the arrays against 34 ms on rows, `AVG(amount)` 1.2 against
65 ms, `SUM` and `MAX` under `WHERE amount > 500.25` 2.5 against 162 ms,
and `SUM` and `MIN` grouped by region 7 against 131 ms.

Median times through the Python module, a table of `id`, `grp` (100
values) and `val` (1,000 values), on rows and on the arrays:

| query | 10,000 rows | 1,000,000 rows |
| --- | --- | --- |
| `SELECT SUM(val)` | 29 µs, 9.5 µs | 18.5 ms, 0.79 ms |
| `COUNT(*) WHERE val < 1000` | 36 µs, 17 µs | 20.3 ms, 1.5 ms |
| `COUNT(*) WHERE val % 2 = 1` | 59 µs, 39 µs | 24.2 ms, 4.3 ms |
| `MIN(val), MAX(val), COUNT(*) WHERE grp < 50` | 72 µs, 28 µs | 18.2 ms, 3.8 ms |
| `SUM(val) WHERE grp = 7 AND val > 500` | 176 µs, 21 µs | 26.3 ms, 2.8 ms |
| `grp, COUNT(*), SUM(val) GROUP BY grp` | 272 µs, 38 µs | 47.9 ms, 8.4 ms |
| `val % 7, COUNT(*), SUM(grp) GROUP BY val % 7` | 418 µs, 51 µs | 52.0 ms, 8.5 ms |
| `grp, AVG(val), MIN(val), MAX(val) WHERE val < 500 GROUP BY grp` | 552 µs, 127 µs | 61.4 ms, 11.7 ms |

The same through the Python module, a 1,000,000-row table of `g`
(16 values), `d` (365 dates), `ts` (a second apart) and `x` (DOUBLE),
on rows and on the arrays:

| query | rows | arrays |
| --- | --- | --- |
| `COUNT(*), MIN(ts), MAX(x) WHERE d >= DATE '2024-06-01'` | 95.4 ms | 6.8 ms |
| `SUM(x), AVG(x) WHERE ts < TIMESTAMP '2024-01-05 00:00:00'` | 83.2 ms | 16.4 ms |
| `MIN(x), MAX(x) WHERE x BETWEEN 10 AND 20` | 87.6 ms | 3.6 ms |
| `g, MAX(ts), MIN(x), COUNT(d) GROUP BY g` | 135.2 ms | 12.9 ms |
| `d, COUNT(*), MAX(x) GROUP BY d` | 70.5 ms | 9.1 ms |

And 1,000,000 orders with a `status` of four strings and a `country` of
five:

| query | rows | arrays |
| --- | --- | --- |
| `COUNT(*), SUM(amount) WHERE status = 'paid'` | 58.8 ms | 6.7 ms |
| `MAX(price) WHERE status <> 'returned' AND country = 'IT'` | 81.9 ms | 7.7 ms |
| `COUNT(country) WHERE country = 'US'`, a string no row holds | 52.0 ms | 3.4 ms |
| `status, COUNT(*), SUM(amount) GROUP BY status` | 58.7 ms | 9.6 ms |
| `country, MAX(price) WHERE status = 'paid' GROUP BY country` | 78.8 ms | 7.6 ms |
| `COUNT(*), SUM(amount) WHERE status = 'new' OR amount > 990` | 33.3 ms | 4.2 ms |
| `MAX(price) WHERE (status = 'paid' OR status = 'new') AND amount < 100` | 30.4 ms | 5.6 ms |
| `MIN(city), MAX(city)`, 5,000 distinct cities | 39.2 ms | 1.8 ms |
| `SUM(amount) WHERE city BETWEEN 'city1' AND 'city2'` | 34.0 ms | 1.9 ms |
| `country, status, COUNT(*), SUM(amount) GROUP BY country, status` | 71.1 ms | 8.2 ms |
| `day, country, MAX(amount) WHERE status = 'paid' GROUP BY day, country` | 66.4 ms | 4.9 ms |

The trade-off with small writes. An insert does not make the arrays
stale: when every write since the last query only appended rows, the
next aggregate query reads just the new rows into the arrays, which grow
by doubling. Any other write (an update, a delete, an upsert that hit a
key, a rolled-back insert, a trigger that edits the table) makes the
next query build the columns it reads again, in one pass, about what one
scan of the rows costs. When such writes come between every two
aggregate queries, a table with the default policy goes back to rows
until two queries meet with no write between them, so that pattern costs
what it did before. Going back is a cost choice: each table keeps the
number of queries its builds answered (a halving average, 2 to begin
with), and builds again only while that many queries save more than a
build costs, `reuse * (cost_row - cost_column_row) >= cost_column_build`
(defaults 100, 10 and 120: after one wasted build it builds, after two
it does not; see [engines and costs](engines.md)).

A 1,000,000-row table, a one-row insert before every grouped SUM (16
groups), through the shell:

| | per insert and query |
| --- | --- |
| rows only (`columnar_scans = off`) | 28.8 ms |
| arrays rebuilt after each insert, then backing off to rows | 31.6 ms |
| arrays caught up with each insert | 5.8 ms |

The arrays are a cache under the memory
limit: an allocation that would pass the limit frees them first, so as
many rows fit with mirrors as without. The progress handler and
`statement_timeout` interrupt the array passes as they do a scan.

### Storage policies

Each table chooses how it meets column-at-a-time work:

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, kind INTEGER, ms INTEGER) WITH (storage = column);
CREATE TABLE sessions (id INTEGER PRIMARY KEY, user_id INTEGER) USING heap;   -- storage = row
ALTER TABLE events SET (storage = auto);
ALTER TABLE events RESET (storage);
ALTER TABLE events SET ACCESS METHOD columnar;                                 -- storage = column
```

| policy | the column mirror |
| --- | --- |
| `auto` (default) | built when aggregates scan the table; caught up after inserts; given up while other writes keep making it stale |
| `row` | never built: every query reads rows, as with `columnar_scans = off` for this table alone |
| `column` | always kept: rebuilt after any write, never given up |

`USING heap` and `USING columnar` (Citus and Hydra spell it that way),
and PostgreSQL's `SET ACCESS METHOD`, map to `row` and `column`; other
`WITH (...)` parameters such as `fillfactor` are accepted and change
nothing. The policy is a row of a hidden table: it is journaled with
its transaction, logged, kept in snapshots and live directories, follows
`ALTER TABLE ... RENAME` and goes with `DROP TABLE`. `SHOW CREATE TABLE`
and dumps write it as `WITH (storage = ...)`. Rows stay the table's
storage under every policy; the policy decides how its column copy is
kept.

`dsadb_storage` shows each table's policy and mirror:

```sql
SELECT relname, storage, mirror_current, mirror_rows, mirror_columns,
       mirror_bytes, mirror_builds, mirror_catch_ups
FROM dsadb_storage;
```


At the memory limit, `ROLLBACK` (and `ROLLBACK TO SAVEPOINT`) always
runs, with a small reserve past the limit: before, a transaction whose
INSERT filled the budget could not be rolled back.

## Simple queries at the speed of prepared ones, and stores that compact themselves

A simple query (psql's, pgbench's by default, any driver's that writes
its values into the text) costs the server about what a prepared
statement's execution does. The server reads the query's shape: an
integer or string literal where a parameter would mean the same
(compared with something, assigned by SET or VALUES, listed by IN, a
LIMIT or OFFSET, an integer in arithmetic) becomes a parameter, and the
statement prepared for that shape, one of the 64 a connection keeps,
runs with the literals bound. Literals a parameter would change (in a
select list, ORDER BY or GROUP BY, a string in arithmetic, a decimal)
stay in the text, and a statement the shape cannot run runs from its
text, so results and errors are the text's: `tests/shapes.py` runs
thousands of random queries and changes against two servers, one with
`--no-shapes`, and compares every answer. pgbench's select-only ran
24,303 / 87,490 / 121,213 transactions per second with 1 / 4 / 16
clients (21,471 / 58,897 / 75,854 with `--no-shapes`).

A live database rewrites its store, as VACUUM does, once its log holds
more than `compact_ratio` changes per live row (2, plus 65,536 in all):
its file and the log an open replays stay in proportion to its rows,
not to its history. Embedded, the rewrite follows the commit that
crosses the line, in a forked child while the writer goes on
([background compaction](live-storage.md#compact-in-the-background)).
A server starts it at a moment with no transaction open (holding new
ones back for at most two seconds, then trying again later); while a
replica, an archive or a replication slot follows its changes, the whole
rewrite runs in that moment. VACUUM rewrote a store of 340,000 rows and 75 MB of history in
0.55 s, to 18.6 MB, and its open went from 0.83 s to 0.15 s. A server's
`--set` values reach every connection.

## Measure memory on your machine

Use `--memory-limit BYTES` to set the connection's engine heap budget at
open, including during live recovery and snapshot loading. `--memory-stats`
prints the current, peak and configured bytes to stderr after the operation.
The counters cover allocations charged to the engine. OS file cache, process
RSS and the CLI input buffer are outside that accounting.

```sh
nix run . -- --memory-limit 65536 --memory-stats --scan-snapshot accounts.snap accounts
nix run . -- --database demo.db --memory-stats -e 'SELECT count(*) FROM accounts;'
```

## Rows between a statement's own queries

A statement that reads another query's rows takes them as the values
the query computed: INSERT ... SELECT and CREATE TABLE ... AS, COPY ...
FROM (an INSERT of the file's rows), [Arrow imports](embedding.md#arrow),
MERGE's source, the inputs of UNION, INTERSECT and EXCEPT, a recursive
query's steps, derived tables, and the queries of routines and
triggers. Their numbers, datetimes and intervals no longer pass through
text between the two: the inner query's batch holds the values
themselves. On 500,000 rows of BIGINT, DECIMAL(12,2), TIMESTAMP, TEXT
and DOUBLE PRECISION here:

| | before | now |
| --- | --- | --- |
| CREATE TABLE ... AS SELECT | 460 ms | 132 ms |
| INSERT ... SELECT | 473 ms | 135 ms |
| COPY ... FROM a CSV file | 717 ms | 430 ms |
| UNION of two of the columns | 760 ms | 651 ms |
| EXCEPT of the same | 684 ms | 602 ms |

`tests/internal_values.py` sends random tables of every type, NULLs and
unconstrained NUMERIC's own scales included, through each of them.

## Triggers kept from statement to statement

A statement with triggers read them all from the catalog and compiled
each one it fired, and threw them away at its end: a trigger cost every
one-row statement its compilation again. Now a session keeps its
triggers compiled, PL/pgSQL trigger functions' procedures and the
queries inside them too, for its next statements, until the catalog,
the default schema, privileges or policies change; a statement inside a
trigger compiles its own, and a failed statement leaves the kept ones
as they were. A one-row INSERT here, 20,000 times, with a BEFORE trigger
that sets a column:

| | before | now |
| --- | --- | --- |
| no trigger | 0.6 us | 0.6 us |
| SQL trigger (`SET NEW.note = ...`) | 10.3 us | 1.8 us |
| PL/pgSQL trigger function | 17 to 26 us | 2.5 us |

In one INSERT of 5,000 rows the triggers cost 1.0 and 1.5 us a row.

## Grouping wide and computed strings

Group runs store counted TEXT bytes, including embedded NULs and the CHAR
padding flag. Each sorter owns its current run, and the group operator retains
the active key, text extrema and output batch as long as each is needed.
Computed strings can therefore spill within the connection heap budget.

## Measure and interrupt a query

```sh
nix run . -- --paged --database demo.db -e 'EXPLAIN ANALYZE SELECT COUNT(*) FROM accounts WHERE id BETWEEN 1 AND 100;'
```

The result includes the plan, output rows, batches, page reads, decoded rows
and rows counted from block metadata. The first eleven columns retain their
positions. Four additional columns describe timing and the outer access path.

- `setup_us` measures execution setup, including materializing FROM inputs.
- `total_us` combines setup and `fetch_us` before rounding to microseconds.
  SQL preparation, client output and time between API calls are excluded.
- `subquery_access` reports `row slots`, `page ranges`, `scan`, `skipped`
  or `none` for the outer query's adaptive subquery lookup.
- `subquery_candidates` counts unique slots or ranges selected for probing.
  It is zero when no probe list was used.

Use `--timeout-ms 250` to interrupt long statements at execution checkpoints.
C applications can install a callback with `db_set_progress_handler`.
A cancelled staged write discards that statement's changes. Earlier statements
in the same open transaction retain their effects. Timeouts are cooperative
and a blocking system call can run past the deadline.

## Prepared integer point reads

Prepare a query such as `SELECT balance FROM accounts WHERE id=?`
with an INTEGER result column. Resident tables support INTEGER and BIGINT
primary keys. [Indexed snapshots](indexed-snapshots.md) and
[live indexed readers](live-index.md) support INTEGER primary keys.
`db_lookup_integer` reads one result. `db_lookup_integers` accepts a caller's
array of INTEGER keys and writes one result per input position, including
duplicates. Both also accept `WHERE ROW_ID()=?`.

```c
long keys[] = {17, 200, 17};
db_integer_hit_t hits[3];
db_status_t status = db_lookup_integers(stmt, keys, 3, hits);
```

On `DB_OK`, `hits[i].found` indicates that a row matched. Read
`hits[i].value` when `hits[i].valid` is set. A matching row with a SQL NULL
has `found` set and `valid` clear. The statement retains the last key for
ordinary re-execution.

On indexed readers one data pager serves the whole call. Consecutive
equal keys reuse the last answer. Python exposes
`connection.lookup_integers(sql, keys)` as a list of `(found, value)`
pairs. A missing row yields `(False, None)` and SQL NULL yields
`(True, None)`. Use a direct, single-column query with one key parameter.
Additional filters and computed projections require ordinary execution.

Resident SELECT, UPDATE and DELETE can probe the DSA primary-key map for
short INTEGER and BIGINT ranges. The bounds can be inclusive or exclusive.
The executor considers the bound values and table size and probes at most
64 consecutive keys. Additional predicates still apply to each candidate.

## Ordered VALUES and composite predicates

```sql
VALUES (2, 'pear'), (1, 'plum'), (1, 'apple')
ORDER BY column1, column2 FETCH FIRST 2 ROWS ONLY;

SELECT tenant_id, id FROM orders
WHERE (tenant_id, id) IN (VALUES (7, 42), (8, 13));

SELECT tenant_id, id FROM orders
WHERE ROW(tenant_id, id) BETWEEN ROW(7, 10) AND ROW(7, 90)
ORDER BY ALL;
```

Standalone VALUES supports output-column names, one-based ordinals, and ALL
as ordering keys, with direction, NULL placement, OFFSET and FETCH WITH TIES.
Row predicates accept IN, NOT IN, BETWEEN, NOT BETWEEN and quantified
comparisons such as `(a,b) > ALL (VALUES (1,2), (3,4))`. Ordering compares
fields from left to right. For equality, a definite mismatch overrides an
unknown component. SYMMETRIC ranges accept either endpoint order.

## Indexed tuple predicates

For a table with `id BIGINT PRIMARY KEY`, these queries can use the existing
primary-key index even when the key is the second tuple component:

```sql
SELECT * FROM orders WHERE (tenant_id, id) IN ((7, 42), (8, 13));
UPDATE orders SET status = 'paid' WHERE (tenant_id, id) = (7, 42);
```

The index selects candidates and the full SQL predicate checks the other
fields. A tuple comparison or BETWEEN starting with ROW_ID or a primary key
can also narrow a range. Both boundary keys remain candidates so a later
field can decide the match. Row equality in JOIN ON can supply multiple
hash-join keys, including NULL-safe keys for IS NOT DISTINCT FROM.

## Ordered joins

For a join driven by a stored table, ordering on the left ROW_ID can stream
in either direction. A LIMIT can stop after its final row. FETCH WITH TIES
finishes the matching left-ID group when multiple right rows qualify.
Trailing sort keys from the right still require ordering inside a repeated
left ID. An INNER or LEFT join on the right primary key preserves left-key
uniqueness, which can also eliminate redundant DISTINCT work.

## Joins on composite unique keys

A join whose ON condition equates every column of the right table's
composite primary key, or of one of its UNIQUE constraints or UNIQUE
indexes, does not hash the right table. For each row before it, the join
looks the key up in the constraint's own map:

```sql
EXPLAIN SELECT * FROM lines AS l JOIN stock AS s ON s.warehouse = l.warehouse AND s.item = l.item;
-- SCAN TABLE | INNER JOIN USING UNIQUE KEY
```

INNER, LEFT, semi and anti joins (`EXISTS`, `NOT EXISTS`, `IN`) use it,
and so does MERGE, which joins its source to the target this way. Keys of
another numeric or datetime type than the column's, and text under the
key's collation, are found as equals. Values the map cannot find (a
NULL, another type) make the join read every row for that one prefix,
with ON deciding. RIGHT and FULL joins, SERIALIZABLE transactions, and
tables in pages keep the hash join.

On a 50,000-row table keyed by two INTEGER columns, a one-row join went
from 7 ms (building the hash table) to 1.3 µs, and a one-row MERGE from
7 ms to 4.4 µs. `tests/unique_join.py` compares every kind of join with
the same tables without the key, and checks that a probe reads one row.

An index (`CREATE INDEX`) serves a join the same way when ON equates every
one of its columns with columns or expressions of the tables before it:
for each row before, the join reads the rows of that key from the index's
chains instead of hashing the right table first. Among several such
indexes the one of the most columns is read:

```sql
CREATE INDEX items_order ON items (order_id);
EXPLAIN SELECT sum(i.qty) FROM orders o JOIN items i ON i.order_id = o.id WHERE o.id = 7;
-- SEARCH USING INTEGER PRIMARY KEY | FILTER LEFT INPUT | INNER JOIN USING INDEX | AGGREGATE
```

The same joins use it as a UNIQUE key's map, in SELECT; the index holds
its values as they are, so a key under another collation than the
default, or of a type its values are not found as (a DECIMAL beside an
INTEGER column), reads every row for that prefix, ON deciding. Over a
million items, four for each of 250,000 orders, the join of one order
went from 51 ms to about a microsecond, the join of the orders a scan of
250,000 keeps ten of from 53 ms to 1 ms, and the join of every order to
its items from 129 ms to 108 ms: the table is no longer hashed first.
`tests/index_joins.py` compares random joins over a table with indexes
with the same joins over a copy without them, as rows change between
them.

A join that equates only the first columns of an index with an ordered
view reads, for each row before it, the window of the pairs with those
values in the view, as a range after equalities does.

## Prefixes of composite keys

```sql
CREATE TABLE msgs (room INTEGER, seq INTEGER, body TEXT, PRIMARY KEY (room, seq));
EXPLAIN SELECT count(*) FROM msgs WHERE room = 7;   -- RANGE USING INDEX msgs_pkey | AGGREGATE
EXPLAIN SELECT seq FROM msgs WHERE room = 7 ORDER BY seq DESC LIMIT 20;
EXPLAIN SELECT count(*) FROM rooms r JOIN msgs m ON m.room = r.id WHERE r.id = 9;
-- SEARCH USING INTEGER PRIMARY KEY | FILTER LEFT INPUT | INNER JOIN USING INDEX | AGGREGATE
```

The map of a composite PRIMARY KEY or UNIQUE key finds whole keys. The
first time a statement wants a prefix of one (WHERE bounds, lists or
matches its first column, ORDER BY begins with it, or a join equates
it), the key is given a companion: an index of its columns, with the
chains and the ordered view of a `CREATE INDEX`, which every write then
keeps as it keeps the table's indexes. The prefix is then read as an
index's is: ranges after equalities, ORDER BY with LIMIT in the key's
order, joins through the window of each prefix's values. Over a million
rows keyed by two INTEGER columns, `WHERE a = ?` went from 1.6 ms to
about a microsecond, `ORDER BY a, b LIMIT 3` from 16 ms to a microsecond,
and a join of one row on `a` from 44 ms to 2 µs, where PostgreSQL reads
the same prefixes of its key's btree.

An index led by the same column serves instead, and a table of fewer
than 32 rows, a paged table, or a companion that would take more than
half the memory left keep the scan. A companion is never stored or
listed: catalogs, `SHOW CREATE` and dumps show the key alone, a database
opened again makes it again when a statement next wants it, and
TRUNCATE, its undo, and the key's removal or rename drop it (statements
that read it plan again). `tests/key_prefixes.py` compares random prefix
queries and joins over a table with keys with the same ones over a copy
without them, as rows change, with savepoints, rollbacks, TRUNCATE,
VACUUM, columns added and dropped, keys dropped and renamed, and a live
database opened again; an integrity check checks the companions too.

## Streaming groups

GROUP BY a stored left primary key or ROW_ID can use the order in which the
join executor visits each left row. EXPLAIN shows `SINGLE ROW GROUP` when
there is at most one row per group, or `STREAM LEFT GROUP` when several
join matches for the same left row must be aggregated. The latter requires
the other grouping keys to depend only on the left input. A filtered
aggregate, HAVING, or a NULL-extended LEFT join still follows SQL semantics.

```sql
SELECT ROW_ID() AS rid, SUM(v) AS total
FROM g GROUP BY ROW_ID() ORDER BY rid DESC LIMIT 5;
```

With a direct grouped left ROW_ID as its leading order key, this query
can read backwards and stop after five groups. Other final orderings may
still require a sort. Use `--scan-stats --sort-stats` to see the work done.

## Join filtering and profiling

Simple WHERE predicates can run as soon as the referenced inputs are
available. EXPLAIN shows `FILTER LEFT INPUT` or `FILTER JOIN OUTPUT`.
Terms referring to a LEFT join output run after ON matching and null
extension. Queries containing RIGHT or FULL joins retain their final filter.
A term that could fail (arithmetic, a function call, a correlated
subquery) keeps its place after the joins, so it raises its error only
for the rows that reach it; LIKE with a literal pattern (no ESCAPE, no
backslash) and IN of an uncorrelated query, whose rows are made once,
cannot fail and filter their table first. Q9 of `bench/decision.py`
joined every part to its lines and their suppliers, orders and nations
before `p_name LIKE '%green%'` kept one part in twenty: 52 ms, and 16 ms
filtering the parts first (PostgreSQL 30 ms). Q18 joined every order to
its customer and lines before its `o_id IN (SELECT ... HAVING ...)` kept
70 of them: 33 ms, and 5 ms (PostgreSQL 22 ms).

In `EXPLAIN ANALYZE`, `join_candidates` and `join_matches` sum the per-stage
counters, `filtered_prefixes` counts rows rejected by staged WHERE filters,
and `join_stream_scans` counts right-input streaming scans. The columns after
`subquery_candidates` describe hybrid candidate lists; see
[hybrid search](hybrid-search.md#seeing-the-candidate-plan).

Run the selective-join benchmark with
`nix run .#benchmark-quick -- --workload filtered_join`.

## COUNT(DISTINCT) by radix sort, and sorts of 64-bit keys

COUNT(DISTINCT x) of integers (INTEGER, BIGINT, DECIMAL of scale 0) or of
DOUBLEs keeps 64-bit keys, eight bytes a value, and counts the distinct
ones of an LSD radix sort at the group's end: no hash set, no comparison.
Values of another type, or keys past half of `sort_memory`, go on to the
hash set and the sort as before. Sorts (ORDER BY, DISTINCT, the sorted
runs of grouping and window functions) radix-sort BIGINT, DECIMAL of scale
0 and DOUBLE keys too, as they did INTEGERs and short strings, and a
BIGINT hashes from its digits without unpacking them. A million distinct
BIGINTs (best of three, embedded): COUNT(DISTINCT) takes 80 ms where
sorting them takes 1,040 ms (SQLite 1,201 ms); `SELECT DISTINCT` of them
331 ms, against 1,290 ms; in 16 groups 472 ms, against 669 ms (SQLite 542
ms).

## Primary key order, faster expressions, computed join keys

In SELECT, a resident primary-key range and a column mirror can use
integer bounds such as `id BETWEEN ? AND ? + 10000`. They check addition
and subtraction of INTEGER literals and parameters on each execution.
When the operation overflows or needs conversion, the row predicate
handles it. An empty table therefore raises no arithmetic error.

```sql
SELECT id, name FROM items WHERE id > ? ORDER BY id LIMIT 20;   -- reads 20 rows
SELECT COUNT(*) FROM items WHERE id >= ?;                       -- a key range, any length
SELECT COUNT(*) FROM orders o JOIN groups g ON g.weight = o.qty * 10;  -- a hash join
```

A resident table's INTEGER or BIGINT primary key has an ordered key
view: a sorted array of its keys, built when a statement first needs key
order and kept current by inserts (keys inserted out of order wait in a
pending list that the next reader merges). The primary-key hash map stays
the authority, so deletes and rollbacks need no maintenance: readers skip
keys the map no longer holds. Key ranges of any length, one-sided ones
included, read only their rows, for SELECT, UPDATE and DELETE (EXPLAIN:
`ADAPTIVE PRIMARY KEY RANGE`); ORDER BY the key with a row limit reads rows
in key order and stops when the limit is met (`TOP-N IN PRIMARY KEY
ORDER`), which makes keyset pagination cost the page, not the table. The
view counts toward the memory limit; when it cannot get memory it is
dropped and statements scan as before; there is nothing to declare.

Expressions over INTEGER and BOOLEAN values (arithmetic, comparisons,
AND/OR/NOT, IS tests, ABS, MOD, NULLIF, CASE and COALESCE) run on machine
integers instead of the general interpreter; any other value falls back to
it, and both raise the same errors. A join condition `right_column =
expression of earlier columns` (`g.weight = o.qty * 10`, `d.day = o.day +
1`) probes a hash join or the primary key with the expression's value,
computed once per row, instead of a nested loop; this covers EXISTS and
NOT EXISTS too. Sorts check first whether their input is already in order.

The Python module has `save(path)` (write a snapshot), `timeout`
(seconds per statement, as `connect(timeout=...)` or an attribute; a
statement over it fails with CANCELLED, SQLSTATE 57014) and
`integrity_check()`.

## Filtered scans, and subqueries in WHERE

```sql
SELECT COUNT(*) FROM orders WHERE day = ?;
SELECT id, total FROM orders WHERE day BETWEEN ? AND ? AND status <> 'void';
SELECT COUNT(*) FROM orders o WHERE o.day = ? AND EXISTS (SELECT 1 FROM item i WHERE i.id = o.item AND i.grp = o.qty);
```

When a row must pass a comparison of a column with an INTEGER parameter
or literal (`=`, `<>`, `<`, `<=`, `>`, `>=` or BETWEEN, alone or as a
conjunct of an AND) for WHERE to pass it, a scan of a table in memory
compares the cells itself and skips the rows it rejects without running
the rest of the predicate: in plain scans, COUNT(*), aggregates without
GROUP BY, GROUP BY input and the left input of joins. Over 20,000 rows
`COUNT(*) WHERE day = ?` went from 184 µs to 82 µs and `SELECT id ...
WHERE day = ?` from 214 µs to 73 µs. A WHERE with subqueries tests its
conjuncts without one first, and an AND or OR with a subquery operand
evaluates its other operand first and stops when that decides, so the
EXISTS above runs only for the rows of that day (3.7 ms to 0.04 ms).
tests/scans.py compares random predicates, joins, aggregates and
subqueries over tables with NULLs, deleted and updated rows and INTEGER
extremes with SQLite.

The comparisons WHERE decides itself, without the expression
interpreter, cover every kind of value that orders plainly: integers,
BIGINT, DECIMAL and DOUBLE PRECISION beside one another, DATE and
TIMESTAMP beside each other, TIMESTAMP WITH TIME ZONE beside its own
type, booleans and strings, against literals, parameters or other
columns, under AND, OR, NOT and BETWEEN [SYMMETRIC]. A date or a decimal
used to send the whole predicate to the interpreter for every row: Q6 of
`bench/decision.py` (a year of ship dates, a range of discounts and a
quantity over 60,000 order lines) read 3,770 instructions a row, and now
reads 440, 22 ms to 4 ms (PostgreSQL 6.5 ms). DECIMAL values of up to 18
digits compare as machine words, their scales aligned, rather than as
decimal digits; their sums, differences and products are computed in
words too while the result fits one, with the scale and digits the
decimal arithmetic gives, and AVG sums them in two words (128 bits)
while they keep one scale. Q1's eight aggregates of prices, discounts
and taxes over 60,000 lines read 39% fewer instructions: 55 ms to 26 ms
(PostgreSQL 41 ms).
`tests/exact_arithmetic.py` checks both against Python's decimal,
BIGINT's range and the 38 digits included. A datetime beside one WITH
TIME ZONE still goes to the interpreter, which reads it in the session's
time zone first. `tests/fast_comparisons.py` counts the rows random
predicates pass in WHERE and the rows a CASE of the select list (the
interpreter) finds true, and compares exact numbers of up to 30 digits
and mixed scales with Python's decimal.

## Period indexes: valid at a time, overlapping a range

```sql
CREATE TABLE price (item INTEGER, cents INTEGER, vf DATE, vt DATE,
                    PERIOD FOR valid (vf, vt), PRIMARY KEY (item, valid WITHOUT OVERLAPS));
CREATE INDEX price_valid ON price (vf, vt);
SELECT count(*) FROM price WHERE valid CONTAINS DATE '2021-01-01';
SELECT * FROM price WHERE valid OVERLAPS PERIOD (?, ?);
SELECT * FROM price WHERE vf <= ? AND ? < vt;
```

"Which rows are valid at t" cannot be answered well by ordinary indexes:
`vf <= t` and `t < vt` each hold for about half the rows. An index whose
first two columns are a period's start and end (or any two DATE,
TIMESTAMP, TIME, INTEGER or BIGINT columns) gets a second structure on
the first read that wants it: dsa's interval tree over each row's
[start, end], which finds the rows meeting a range in O(log n + matches).
`CONTAINS` a point or a period, `EQUALS`, `OVERLAPS` (either way round)
with literals or parameters, and `start < high AND end > low` with any of
`<`, `<=`, `>`, `>=` and `BETWEEN` use it; `EXPLAIN` shows `PERIOD SEARCH
USING INDEX name OR SCAN`. The tree holds closed intervals of each row's
two values, a superset of what half-open periods match, and every row it
offers is checked by the WHERE, so rows with NULLs or an end before the
start keep their SQL answers. Over half the rows, a value of another type
than the columns', or more than `candidate_budget` rows, and the table is
read instead.

Writes do not touch the tree: like the point R-tree they note the slots
they change, without allocating, and those slots are always offered. After
`period_delta_limit` distinct changed slots (default 256, compile-time
`DSADB_DEFAULT_PERIOD_DELTA_LIMIT`, zero for "rebuild after any change")
the tree is dropped and built again by the next read that wants it, as it
is when the changed slots alone would make up half of what it offers.
Snapshot switches go through the same notes, so each session sees the rows
of its snapshot. `search_stats` reports `period_candidates`,
`period_builds`, `period_delta` and `period_used`.

Over 100,000 prices (2,000 items with 50 periods each), "valid at a date"
went from 5 ms to 0.4–0.7 ms, a two-day overlap from 6 ms to 0.5 ms, and
the `vf <= ? AND ? < vt` form from 10 ms (it used an index on `vf`, which
held half the rows) to 0.4 ms. tests/period_index.py compares every form
with an unindexed copy of the table, with writes, `FOR PORTION OF` and
rolled-back transactions between reads, at delta limits 0, 3 and 256;
tests/snapshot_pushdown.py reads them under another session's writes.

## Keys pushed into views, subqueries and history

```sql
CREATE VIEW cheap AS SELECT id, code, price FROM item WHERE price < 50;
SELECT * FROM cheap WHERE id = ?;
SELECT * FROM (SELECT id, grp FROM item UNION ALL SELECT id, grp FROM note) d WHERE d.id IN (?, ?);
CREATE INDEX account_versions ON "account$history" (id);
SELECT balance FROM account FOR SYSTEM_TIME AS OF ? WHERE id = ?;
```

A view, a subquery in FROM and `FOR SYSTEM_TIME` are derived tables:
their rows are computed before the outer query reads them (a view or a
FROM subquery of plain columns of one table is not: the query reads its
table instead, see [views](sql.md#views)). When the
outer WHERE has a conjunct `col = value` or `col IN (values)` with
literals or parameters, the values go to each arm of the derived query
that reads `col` unchanged from its table under the table's primary key
or an ordered index on that column, and that arm reads only the rows
holding a value. The derived table may be the first FROM item or a joined one, and the
value may also come through an equality: in `FROM orders o JOIN listed l
ON l.id = o.pid WHERE o.pid = ?` the view's rows are read by `l.id = ?`.
Such equalities are taken from WHERE, from inner joins' ON and from the
derived table's own ON when it joins as the inner or optional side, where
they hold in every row kept; text columns are not linked this way, since a
collation can equate different strings. Over 100,000 products that join
went from 21 ms to a few microseconds.

When no value is fixed but an equality ties the joined derived table to
a column of an earlier input, and the rows before it are few (the first
input read by its key or a list of keys, and every join before it
probing a key), the derived table is filled once per value it meets with
that value pushed into its arms, as LATERAL would, instead of once whole;
a value repeated in a row is reused. This is the history join of an
order: `FROM orders o JOIN product FOR SYSTEM_TIME AS OF ? AS p ON p.id =
o.pid WHERE o.id = ?` reads one product's versions, a few microseconds
over 20,000 products and their history, where it read them all. `EXPLAIN`
shows `DERIVED ROWS BY JOIN KEY WHEN THE ROWS BEFORE ARE FEW`; with many
rows before, it reads the table whole once, as before. The rows before
also count as few when they are known once the first input is read (a
derived table or CTE, filled first, or a table read whole) and are at
most 1/64 of the joined table's rows per arm, every arm taking the key:
a probe per arm and row then costs less than one whole read (the ratio
is `cost_probe` to `cost_row`, see [engines and costs](engines.md)). That is the
history join of the [cross-model query](multimodel.md#one-query-over-every-model),
whose candidates come from a text index: 29 ms to 11 ms. Only RIGHT and FULL
joins are left out, and keys of a fixed width (integers, dates, times,
booleans).
Arms of a `UNION ALL` take the values one by one: an arm
without such a key or index reads all its rows, the others still narrow.
Grouping, DISTINCT, LIMIT, sampling, other set operations and computed
columns keep the derived query whole. Every arm keeps its own WHERE and
the outer query keeps the conjunct, so the answer is the one a full read
gives. `EXPLAIN` shows `WHERE KEY PUSHED INTO DERIVED ROWS`.

Bounds go the same way. With no `col = value` to push, the outer WHERE's
bounds on one column (`col > ?`, `col BETWEEN ? AND ?`, `? <= col`,
literals or parameters) go to the arms, which read the rows between them
from an ordered index on the column, or an INTEGER key's values one by
one when they are fewer than half the rows. Over 100,000 rows `SELECT b
FROM v WHERE k BETWEEN 1000 AND 1010` through a plain view went from
10 ms to about 5 µs.

An arm may have an access of its own: a view `WHERE status = 'active'`
over an index on `status`, a range on another index, or a key range. The
pushed values then come first while they hold fewer rows than the arm's
index range, when its ordered view is current, or else few rows (64 and
1/256 of the table, 4 beside a unique index); the arm's WHERE decides
every row they give. With more, the arm reads by its own index as before.
Over 100,000 users, `SELECT name FROM active WHERE id = ?` on that view
went from 16 ms to a few microseconds, near the query written on the
table, and a view `WHERE age >= 18` over an index on `age`, read by key,
from 8.6 ms to 3 µs.

Over 100,000 rows, `SELECT * FROM cheap WHERE id = ?` went from about 8 ms
to 0.02 ms and the `UNION ALL` above from 34 ms to 0.05 ms. An index made on a
system-versioned table is made on its history too (`"name$history"`,
never unique), so both arms take the key without a second CREATE INDEX.
A history
table takes ordinary (non-unique) indexes, which the engine keeps as it
adds versions; with one on the key, a point read `AS OF` a time over
200,000 versions went from 77 ms to 0.05 ms.

Every period but `ALL` keeps only versions whose row end is past its
first bound, so with an index on the history's row end column
(`CREATE INDEX account_ends ON "account$history" (row_end)`) the history
is read from that bound on, when that is at most half its rows; `EXPLAIN`
shows `HISTORY ROWS BY ROW END INDEX`. `AS OF` a recent time over 5,000
keys and 200,000 versions went from 65 ms to 6 ms, a day's `FROM ... TO`
from 71 ms to 7 ms; a time far back, where most versions qualify, is
read as before.

tests/pushdown.py compares
random views, subqueries, unions and histories with the same queries
written so that nothing is pushed, in and out of transactions, under a
row policy and with prepared statements, and tests/snapshot_pushdown.py
does the same across two sessions while one changes keys and indexed
values under the other's snapshot.

## Joins written in WHERE, and repeated correlated subqueries

```sql
SELECT c.name, SUM(o.total) FROM customer c, orders o WHERE o.customer_id = c.id GROUP BY c.name;
SELECT p.name FROM product p WHERE p.price = (SELECT MAX(price) FROM product q WHERE q.category = p.category);
```

An equality in WHERE between the columns of two FROM items joined by a
comma (or CROSS or INNER JOIN), or between a column and an expression of
another item's columns, is that join's key, as if written in ON: such a
join is a hash join or a primary-key probe instead of a nested loop
(a 10,000-row self-join in 0.8 ms instead of 1.3 s). It stays in WHERE
when a RIGHT or FULL join follows, which could bring back rows WHERE
rejects. A correlated scalar or EXISTS subquery in a query remembers its
result for each set of outer values within one execution, when it calls
nothing that could change from row to row (RANDOM, sequences, routines)
and its outer values repeat often enough: the query above over 10,000
products in 100 categories runs the subquery 100 times (67 ms to 1.6 ms).
A correlated subquery's equalities with the outer row (`b.y = a.x AND
b.z = a.z`) all narrow one automatic index, sorted by every key, so the
order they are written in does not matter (8 ms either way, where one
index per equality took 40 ms or 9 ms). EXPLAIN takes PostgreSQL's options in parentheses (`EXPLAIN
(ANALYZE, BUFFERS) SELECT ...`), and VACUUM its tables and options.

A disjunction of WHERE gives up what all its branches say. A conjunct
that every branch holds comes out of the OR, `(A AND B) OR (A AND C)`
being `A AND (B OR C)` in three-valued logic too, so `FROM line, part
WHERE (id = part AND brand = 'B12' ...) OR (id = part AND brand = 'B23'
...)` joins on `id = part` instead of pairing every line with every part.
And a table that every branch restricts (a comparison, list, range or
NULL test of its columns alone) gains the OR of those restrictions as a
condition of its own, read before the joins and weighed by the join
order, as PostgreSQL derives it: `(sn.name = 'FRANCE' AND cn.name =
'GERMANY') OR (sn.name = 'GERMANY' AND cn.name = 'FRANCE')` reads two
rows of each nation first. The OR itself stays and decides. Over 60,000
order lines the first query went from two minutes to 1 ms, the second
from 36 ms to 2 ms (`bench/decision.py`'s Q19 and Q7). Only comparisons
of columns, literals and parameters move: nothing that a row the OR
would not reach could make fail.

## JSON documents in, and json values read once

```sql
SELECT CAST($1 AS jsonb);                         -- 15 MB of objects
SELECT value FROM json_array_elements($1::json);  -- each read once
INSERT INTO items SELECT * FROM json_populate_recordset(NULL::items, $1);
```

Turning JSON text into a jsonb document parses it into a tree of 32-byte
nodes kept in chunks that are never copied as the tree grows, so a
document needs about a third of the memory it used to (a 1.8 MB array of
objects within the embedded default of 16 MB, where 0.45 MB was the
most), and parses in less than half the time: 15 MB of objects in 0.13 s
here, 0.39 s for PostgreSQL 17 on the same machine. The json spellings of
`json_each` and its kin, and the recordset functions, read a json value's
items once into such a document and then by position: 16,000 elements in
13 ms, where reading each from the start of the text took 26 s.

## Run the benchmarks on NixOS

```sh
nix run .#benchmark-quick
```

This runs seven verified SQL read workloads on dsadb, SQLite, PostgreSQL and
MariaDB. The flake starts private servers, supplies their connection settings
and prints the path to an HTML report with charts and CSV summaries. Run
`nix run .#bench` for the native and four-engine read suites, or
`nix run .#benchmark-durable` for committed write batches.

## The complete benchmark

```sh
nix run .#benchmark-complete                 # 10,000 and 100,000 rows, every engine
nix run .#benchmark-complete -- --quick      # 1,000 rows, a minute or two
nix run .#benchmark-complete -- --full       # 1,000 to 1,000,000 rows
make bench-complete BENCH_ARGS=--quick       # without Nix: the engines found here
```

One command runs every workload against every engine and writes one
report: `report.html` (tables and charts, self-contained), `summary.md`,
`summary.csv` and the raw `results.jsonl`, under `bench/results/`. The
Nix app starts private PostgreSQL and MariaDB servers (as an unprivileged
user; as root, or if they fail to start, it runs the embedded engines
alone) and includes the native C harness. The engines are dsadb in memory,
dsadb as a paged snapshot reader, SQLite in memory, SQLite on a read-only
file, PostgreSQL and MariaDB. Sections: bulk load; key access (point,
miss, IN list, ranges, keyset pages, key joins); scans and filters;
grouping; DISTINCT; sorting and top-N; joins (key, hash, outer, self,
three-way, cross); subqueries and CTEs, recursive included; window
functions; set operations; string functions; text search (each engine's
own index: GIN, FTS5, FULLTEXT); writes (autocommit inserts,
key and range updates, delete and reinsert, upserts, MERGE, 100-row
transactions); durable commits on each engine's durable storage;
concurrent reader processes; opening a stored database; the native C
harness. Every read result is checked against the reference engine and
every write workload's end state across engines; a mismatch, an error or
a statement over `--timeout` (20 s) is reported and the run continues.
The summary gives dsadb's speed relative to each engine as the geometric
mean of the median-latency ratios. Keys are drawn at random: every
read operation binds fresh parameters (a point lookup reads a different
row each time, ranges and pages start at random places), and the writes
insert and update random ids among the existing ones, so no engine is
measured on one cached row. See [bench/README.md](../bench/README.md).

## Benchmark indexed subqueries

```sh
nix run .#benchmark-subqueries
```

This creates a temporary snapshot with identical indexed and unindexed
data, checks the returned keys and prints the path to an HTML chart.
Raw profiles are saved alongside it. To change the workload, pass
`-- --rows 50000 --keys 25 --repeat 7`. Add `--baseline /path/to/old/dsadb`
to compare a previous binary that supports subqueries on the same snapshot.

Positive IN, equality ANY and scalar equality on the primary key or ROW_ID
can probe candidate slots directly. Paged databases can narrow the scan
to candidate ranges when the key is ordered. Duplicate probes share a
candidate. The engine can fall back to a scan when the result contains
more distinct keys than live rows or the candidate array exceeds the budget.

## Latency against SQLite, PostgreSQL and MariaDB

The figures are under [Benchmark results](#benchmark-results). Each engine
runs a case in three turns, the engines alternating (`--rounds`), so that
a server's background flushing or another process on the machine falls on
every engine alike rather than on one engine's window. A count of orders
on one day that have a matching item (`WHERE o.day = ? AND EXISTS (...)`),
a case that once took 3.7 ms against SQLite's 0.24 ms, takes 0.04 ms:
the subquery runs only for the rows of that day.

Counted in instructions (callgrind, 10,000 rows), dsadb does the same
work with 2 to 10 times fewer than SQLite: a CASE over every row takes
326 per row against 703, `COALESCE(NULLIF(...))` 278 against 676, a
GROUP BY of 100 groups 524 against 2,395. The paths behind this (fast
filters, register programs, branch-free CASE and COALESCE, inline
aggregates, EXISTS answered from automatic indexes, a log that reuses
its blocks, and the rest) are described in
[architecture.md](architecture.md); tests/fast_paths.py and
tests/expressions.py check them against SQLite or the general path.

## Latency: the Python module, fast filters and cached page blocks

```python
import dsadb                                   # make python, or nix build .#dsadb-python
db = dsadb.connect()                           # in memory
db = dsadb.connect(snapshot="data.snap")       # paged, read-only
db = dsadb.connect(load="data.snap")           # snapshot loaded into memory
db = dsadb.connect(live="dir")                 # live directory; reader=True for a paged view
db.execute("SELECT v FROM t WHERE id = ?", (7,))   # [(v,)]
db.executemany("INSERT INTO t VALUES (?, ?)", rows); db.changes
```

`dsadb` is a CPython extension: one C call binds, executes and collects a
statement, and prepared statements are cached by SQL text (256 of them).
Cached statements keep their result buffers; when a statement runs out of
the memory budget outside an explicit transaction, the module lets the
cache go and tries the statement once more.
Parameters map None, bool, int (BIGINT beyond 32 bits), float, str,
bytes, Decimal, date, time and datetime; results come back as int, bool,
str, Decimal (DECIMAL), int (BIGINT), float (DOUBLE PRECISION), text
for dates, times and intervals, a list for an array and a tuple for a
composite value. Errors raise `dsadb.Error` with `code`
and `status`. `memory_limit` and `sort_memory` set the budgets; a
connection is not thread-safe. The module is optional and follows
CPython's C dialect; the engine stays C89. Through ctypes each query paid
about 3 µs; through the module, a point read costs about 0.35 µs where
Python's sqlite3 takes about 1 µs.

The engine side:

- A WHERE, ON or HAVING condition that is a conjunction of up to four
  comparisons, BETWEEN [SYMMETRIC], IS [NOT] NULL of columns, parameters,
  outer references and literals runs without the expression interpreter
  while its operands are INTEGERs; anything else uses the interpreter as
  before, with the same results. An IN list of INTEGER literals, or of
  TEXT ones without padding or a collation, is one such term: its
  literals are sorted once and searched for each row's value (another
  type goes to the interpreter). On a million resident rows, `SUM(id)`
  where an INTEGER is in a list of thirty took 255.6 ms and now 32.3 (2.5
  where the [column mirror](#column-mirrors-aggregates-a-column-at-a-time)
  answers; SQLite 48.7), where a TEXT is in thirty strings 356.5 ms and
  now 33.3 (1.3; SQLite 81.8). `tests/in_lists.py` compares random lists
  of numbers, strings and NULLs, under AND, OR and NOT, with the
  interpreter, sqlite3 and the mirror.
- A single COUNT, SUM, MIN or MAX of an INTEGER column, or COUNT(*), over
  one resident table reads the candidate rows directly, also under a
  WHERE, key ranges, point lookups and index probes.
- Sorts, grouping and DISTINCT order rows by INTEGER keys (up to eight,
  DISTINCT's tie-breaking columns included) with stable radix passes, and
  by other keys with a merge sort of pointers; either way each row then
  moves once, instead of being heap-sorted byte by byte.
- The same single INTEGER aggregate over a paged table reads its rows
  straight from the page cursor.
- Paged readers keep decoded blocks of 256 rows. A key lookup or range
  that selects at most two blocks of a table with ordered keys keeps the
  blocks it decodes and binary-searches them on later reads; a forward
  scan of a whole table keeps a block from its second read when the
  table's estimated decoded size fits a quarter of the memory limit, so a
  one-off query still decodes only the rows it consumes. Unused blocks
  leave when the cache passes a quarter of the limit, or when a query
  needs the memory. `base_rows` counts the rows decoded into a block.

## Benchmark results

One run of the complete benchmark, at 10,000 and 100,000 rows. Every
engine ran from Python with keys drawn at random: SQLite in memory, on a
read-only file and in WAL mode with `synchronous=FULL`, PostgreSQL and
MariaDB over a local socket. Every answer was checked against the other
engines. Times are medians.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="images/speedup-dark.svg">
  <img src="images/speedup-light.svg" alt="How many times faster dsadb answers each kind of query than SQLite, PostgreSQL and MariaDB" width="820">
</picture>

How many times faster dsadb, in memory, answered: the geometric mean of the
median-latency ratios per workload, at 100,000 rows.

| workload | queries | SQLite (in memory) | PostgreSQL | MariaDB |
| --- | --- | --- | --- | --- |
| Key lookups | 8 | 3.1x | 46.4x | 92.3x |
| Scans and filters | 11 | 8.8x | 15.1x | 31.4x |
| Joins | 9 | 7.3x | 5.1x | 40.8x |
| Grouping | 8 | 24.8x | 8.7x | 21.8x |
| Sorting and top-N | 7 | 5.3x | 4.7x | 10.0x |
| DISTINCT | 4 | 2.4x | 1.9x | 4.1x |
| Set operations | 4 | 4.0x | 4.3x | 9.5x |
| Window functions | 5 | 4.7x | 2.2x | 3.6x |
| Subqueries and CTEs | 10 | 31.7x | 14.4x | 39.1x |
| String functions | 4 | 3.7x | 3.7x | 6.0x |
| Full-text search | 8 | 1.9x | 26.1x | 90.2x |
| Writes | 6 to 7 | 2.2x | 116x | 156x |
| **all** | | 6.3x (faster in 83 of 84) | 11.4x (faster in 85 of 85) | 27.8x (faster in 84 of 84) |

At 10,000 rows: SQLite 5.9x (faster in 84 of 84), PostgreSQL 12.4x
(faster in 85 of 85), MariaDB 29.2x (faster in 84 of 84). The one loss at
100,000 rows is deleting and reinserting a row: 26.4 µs against SQLite's
23.1.

### Durable commits

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="images/durable-dark.svg">
  <img src="images/durable-light.svg" alt="Median latency of a one-row commit and of a 100-row transaction for dsadb, SQLite, PostgreSQL and MariaDB" width="820">
</picture>

| engine, synced at every commit | one-row commit | 100-row transaction |
| --- | --- | --- |
| dsadb, a live directory | 2.08 ms | 2.91 ms |
| SQLite, WAL with `synchronous=FULL` | 4.38 ms | 5.84 ms |
| PostgreSQL, `synchronous_commit`, `fsync` and `full_page_writes` on | 2.40 ms | 7.72 ms |
| MariaDB, `innodb_flush_log_at_trx_commit=1`, `sync_binlog=1` | 1.93 ms | 11.25 ms |

### From C

The native harness calls each library directly, with no Python in
between (10,000 rows):

| query | dsadb | SQLite |
| --- | --- | --- |
| point lookup | 0.33 µs | 0.96 µs |
| lookup of a missing key | 0.22 µs | 0.69 µs |
| `COUNT(*)` | 0.76 µs | 1.67 µs |
| full scan | 14.2 µs | 1,037 µs |
| top-N | 55.4 µs | 2,118 µs |

### Loading

Rows per second, loading every table of the benchmark:

| rows | dsadb | SQLite | PostgreSQL | MariaDB |
| --- | --- | --- | --- | --- |
| 10,000 | 169,144 | 376,513 | 94,488 | 18,982 |
| 100,000 | 460,474 | 363,476 | 124,173 | 30,441 |

### Reading a snapshot in place

The paged snapshot reader queries a file without loading it. Against
SQLite on a read-only file it was faster in 65 of 78 queries at 100,000 rows
(1.4x on the geometric mean). It was slower at full-text search, at two
EXISTS subqueries, a keyset page, a recursive query and a DISTINCT of
concatenations, and at opening a file:
98.6 ms against 0.54 ms, as it checks every page while it opens.

### Several reader processes

Operations per second with 1, 2 and 4 worker processes, 100,000 rows:

| workload | dsadb (snapshot reader) | SQLite (file) | PostgreSQL | MariaDB |
| --- | --- | --- | --- | --- |
| point lookups | 41,419 / 81,143 / 79,421 | 49,119 / 73,874 / 83,095 | 4,779 / 10,302 / 13,234 | 2,846 / 5,792 / 5,581 |
| mixed queries | 706 / 1,037 / 1,172 | 339 / 573 / 551 | 286 / 469 / 485 | 112 / 216 / 196 |

### Scaling with workers

The four-engine scaling benchmark measures throughput and p95 latency by
worker count:

```sh
nix run .#benchmark-scaling -- --rows 1000 --operations 100 --workers 1 2 --repeat 2 --workloads point range hot_update rollback mixed
```

It starts private PostgreSQL and MariaDB servers and prints the path to
an HTML report. dsadb uses a live database for single-worker writes and a
shared snapshot for parallel reads. For remote hosts, see the [network
benchmark guide](../bench/network/README.md).
