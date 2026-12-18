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
| exact vector scan, approximate vectors | vectors |
| graph csr, recursive query | graphs ([GQL](gql.md), GRAPH_TABLE) |
| documents | the [Document API](documents.md), compiled into SQL |
| key-value | the C library's `db_kv_*` calls |

## Cost units

Costs are in one currency, set per session or per build:

| setting | default | meaning |
| --- | --- | --- |
| `cost_row` | 100 | reading one row in a scan |
| `cost_probe` | 6400 | one index probe (here, as 64 rows read) |

```sql
SET cost_probe = 3200;          -- probes are cheaper on this machine
RESET cost_probe;
```

Builds take `-DDSADB_DEFAULT_COST_ROW=` and `-DDSADB_DEFAULT_COST_PROBE=`.

The planner's cost-based choices read these. So far: a join into a
derived table, view or history is filled by key, per row before it, when
`rows before * arms * cost_probe <= rows of the arms * cost_row`, and
read whole once otherwise. On the
[cross-model query](multimodel.md#one-query-over-every-model) that is
10.5 ms against 32.3 ms with keyed joins priced out (`SET cost_probe =
1073741824`). The join order (`ANALYZE`, [statistics](performance.md#statistics-and-the-cost-based-join-order))
keeps its own estimates of rows.

## Where this goes

This registry is the first layer of an operator IR: plans as trees of
operators, each answered by an engine that reports its cost in these
units, so one planner weighs a column copy against an index, an R-tree
against a text index, a graph search against a join. The next layers
move the remaining fixed rules (when a column copy is worth building,
which hybrid candidate list to read first, when the native graph search
replaces the recursive query) onto these costs, then let EXPLAIN show
each operator's engine and estimate.
