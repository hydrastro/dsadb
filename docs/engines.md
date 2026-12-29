# Engines and costs

dsadb answers every model through engines that share one kernel: the
same transactions, snapshots, log and catalog. `dsadb_engines` lists
them, with the model each serves, the operators it answers, its cost in
the shared units, and whether this build has it (see
[build profiles](build-profiles.md)):

```sql
SELECT engine, model, answers, cost, in_build FROM dsadb_engines;
```

| engine | model |
| --- | --- |
| row scan, primary key, btree index, hash index | relational |
| column copy | analytics ([column mirrors](performance.md#column-mirrors-aggregates-a-column-at-a-time)) |
| keyed join | joins into derived tables, views and histories |
| text index | full text |
| r-tree | spatial |
| hybrid search | range, text and point candidates before vector ranking |
| interval tree | application-time periods |
| exact vector scan, hnsw graph | vectors in SQL ([HNSW indexes](sql.md#hnsw-indexes); `USING ivfflat` gets the same graph) |
| vector signatures | the C library's [native cosine candidates](vector-ann.md) |
| graph csr, recursive query | graphs ([GQL](gql.md), GRAPH_TABLE) |
| documents | the [Document API](documents.md), compiled into SQL |
| wide column | [CQL](cql.md), compiled into SQL over tables with a key layout |
| key-value | the C library's `db_kv_*` calls |

## Cost units

Costs are in one currency, set per session or per build:

| setting | default | meaning |
| --- | --- | --- |
| `cost_row` | 100 | reading one row in a scan |
| `cost_probe` | 6400 | one index probe (here, as 64 rows read) |
| `cost_index_row` | 360 | one row an index read hands over (measured: 3.6 rows a scan reads) |
| `cost_distance` | 500 | one vector distance, fixed part |
| `cost_distance_value` | 10 | one vector distance, each of its values (768 values: about 82 rows) |
| `cost_column_row` | 10 | one row read from a column copy's arrays |
| `cost_column_build` | 120 | building one row into a column copy |

```sql
SET cost_probe = 3200;          -- probes are cheaper on this machine
RESET cost_probe;
```

Builds take `-DDSADB_DEFAULT_COST_ROW=`, `-DDSADB_DEFAULT_COST_PROBE=` and
the like for each. `bench/cost_calibration.py MODULE` measures them on
the machine at hand: an index read against a scan of the same equality
at shares of 50% to 0.1% (a row through an index costs 2.5 to 5 rows a
scan reads over runs here, so an index pays below some 20% to 40% of
the rows), and exact vector top-10s of 8 to 768 values against a scan
(a distance: 3 to 6 rows and 0.07 to 0.11 of a row a value), printing
each beside its setting.

The planner's cost-based choices read these. A column copy is built
when the queries a build is expected to answer (a halving average of
what past builds answered) save more than the build costs: `reuse *
(cost_row - cost_column_row) >= cost_column_build`; `SET
cost_column_build = 0` builds after every write, a large value only when
two queries meet with no write between them. And a join into a
derived table, view or history is filled by key, per row before it, when
`rows before * arms * cost_probe <= rows of the arms * cost_row`, and
read whole once otherwise. On the
[cross-model query](multimodel.md#one-query-over-every-model) that is
10.5 ms against 32.3 ms with keyed joins priced out (`SET cost_probe =
1073741824`). The join order (`ANALYZE`, [statistics](performance.md#statistics-and-the-cost-based-join-order))
keeps its own estimates of rows.

## EXPLAIN (COSTS)

`EXPLAIN (COSTS)` adds to the plan, for each table it reads, the engine
that reads it, its rows, the rows its own conditions keep, and the cost
in these units:

```sql
EXPLAIN (COSTS) SELECT * FROM orders JOIN customers ON customers.id = orders.customer
  WHERE orders.status = 'open' AND customers.region < 10;
```

```
SCAN TABLE | FILTER LEFT INPUT | INNER JOIN USING INTEGER PRIMARY KEY | FILTER JOIN OUTPUT
  | COSTS orders: row scan, 30000 rows, keeps 4286, cost 3000000;
    customers: primary key, 10000 rows, keeps 2000, cost 6500 a row before
```

(one line in the output). A table read first costs its scan (`rows *
cost_row`) or its probe (`cost_probe + kept * cost_row`); a joined table
costs that much per row before it, or, for a hash join, its build once
and a lookup per row before it. Rows kept come from the statistics
(`ANALYZE`, see [statistics](performance.md#statistics-and-the-cost-based-join-order)),
and from the defaults the join order uses without them. The estimate is
made when the statement runs, so a prepared `EXPLAIN (COSTS)` follows
`SET cost_row` and a later `ANALYZE`. `EXPLAIN (COSTS OFF)` and plain
`EXPLAIN` print the plan alone, as before; `EXPLAIN (ANALYZE, COSTS)`
puts the estimates beside the counts of the run.

Each entry then lists the paths the plan did not take, priced the same
way, and why each lost:

```
SEARCH USING INTEGER PRIMARY KEY | COSTS t: primary key, 10000 rows, keeps 1, cost 6402
  [rejected: row scan cost 1000000 (costs more), btree index tg cost 26400 (costs more),
   hash index th (no condition on its first column)]
```

A table read first weighs a scan against its integer primary key, its
single-column unique keys and its btree and hash indexes, each driven by
one of the table's own conditions on its first column (an equality, an
`IN` list, a range, a `LIKE` prefix), costing its probes and the rows
that condition keeps. A joined table weighs a scan for each row before
it, a probe of each key or index on a join key, and a hash table built
once; these compare by their totals over the rows the tables before it
are estimated to give. With the table's statistics (ANALYZE, or the
planner's own), the prices decide between a scan and an index for an
equality on the index's columns: past `cost_probe + kept * cost_row` over
`rows * cost_row`, the table is scanned. The reasons are `costs more`;
`cheaper by this estimate, not chosen by the planner's rules` (the other
access paths are still chosen by rules, so this names where the two
disagree); `a hash index
answers only equality` or `a unique key answers only equality` for a
range; and `no condition on its first column` (or `no join key`) for an
index beside other conditions.

## Index advice

`dsadb_index_advice` lists the indexes the scans it has seen would have
used, and never makes one:

```sql
SELECT column_name, condition, scans, rows_read, rows_kept, saving, suggestion
FROM dsadb_index_advice ORDER BY saving DESC;
```

```
 column_name | condition | scans | rows_read | rows_kept | saving | suggestion
 g           | equality  |    40 |    160000 |      4000 |  15344000 | CREATE INDEX ON public.big (g)
 h           | range     |    12 |     48000 |      2400 |   4483200 | CREATE INDEX ON public.big (h)
```

Each time a statement (`SELECT`, `UPDATE` or `DELETE`) scans its table,
each of the table's own conditions on one column that an index leading
with the column would have driven (an equality, an `IN` list, a range or
`BETWEEN`, a `LIKE` prefix) is noted with the rows the scan read and the
rows the condition keeps, estimated as `EXPLAIN (COSTS)` estimates them.
The saving is the scans' cost less what the index would have cost: its
probes (one per `IN` value) and the rows kept, in the engines' units. A
column a key or an index leads with is left out, so creating the index
takes its advice out of the view; tables below 1,000 rows, a joined
table's conditions and conditions no index could drive (`g + h = 3`,
`LIKE '%x'`, an `OR`) are not noted. The rows kept come from the table's
statistics, made again when they are stale only for a scan with a
condition to note: a scan of other conditions alone (Redis's DBSIZE
counts `WHERE until IS NULL OR until > now`) makes none. The notes are
in memory, kept by table and column name; `pg_stat_reset()` clears them
and `SET index_advice = off` (or `-DDSADB_DEFAULT_INDEX_ADVICE=0`) stops
them. `tests/index_advice.py` checks the advice against a model of
random statements.

## Where this goes

This registry is the first layer of an operator IR: plans as trees of
operators, each answered by an engine that reports its cost in these
units, so one planner weighs a column copy against an index, an R-tree
against a text index, a graph search against a join. These costs now
choose column copies and keyed joins, an index probe or range against a
scan (from the statistics' distinct counts and NULL shares, each row the
index hands over at `cost_index_row`), a hybrid
search's candidate list (range, text postings, their intersection and
the point step, cold trees included), and a filtered vector top-k among
the HNSW graph, a scan and the filter's own index (a distance priced by
the vector's values); `EXPLAIN (COSTS)`
shows each table's engine and estimate. Still on fixed rules: when the
native graph search replaces the recursive query, and the vector
decision for a filter whose share the statistics cannot give, such as
a function's. A range bound by a parameter is not such a filter: its
share is weighed again for the values bound when the statement runs
(`CHEAPER FOR THE BOUND VALUES` in EXPLAIN). For literal
comparisons, IN lists and BETWEEN, vector planning uses the same
frequencies and histogram bounds as `EXPLAIN (COSTS)`. A single indexed
INTEGER list proven to cover one interval of 2 to 4,096 values uses
the same exact vector ranking as the equivalent range. On a wide
interval this can trade latency for recall.
