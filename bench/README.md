# Benchmarking dsadb

## Decision-support queries against PostgreSQL

```sh
python3 bench/decision.py build/python/dsadb*.so --scale 0.02 \
    --postgres "host=/tmp/pg port=5432 dbname=bench"
```

`decision.py` fills an eight-table sales schema (regions, nations,
suppliers, customers, parts, supplies, orders and their items) with its
own seeded data, `--scale 1` being 1,500,000 orders, loads it into dsadb
and, given a DSN, into PostgreSQL, and runs 22 analytic queries on each:
joins of up to eight tables, grouping, correlated and uncorrelated
subqueries, EXISTS and NOT EXISTS, IN lists, CASE inside aggregates,
LIKE, WITH and outer joins. It prints each query's best time of `--runs`
on both engines and their ratio, and marks a query whose rows differ
(numbers compared to a relative 1e-6); `--only Q5,Q21` runs some of them.

## The complete benchmark: everything in one run

```sh
nix run .#benchmark-complete                       # 10,000 and 100,000 rows
nix run .#benchmark-complete -- --quick            # 1,000 rows, short budgets
nix run .#benchmark-complete -- --full             # 1,000 to 1,000,000 rows
nix run .#benchmark-complete -- --embedded         # no servers
nix run .#benchmark-complete -- --help             # every option
make bench-complete BENCH_ARGS="--rows 10000"      # without Nix
```

`complete.py` loads the same seeded data set into every engine it finds
and measures each workload on each, in one process, then writes under
`bench/results/<UTC time>-complete-*/`:

| File | Contents |
| --- | --- |
| `report.html` | Self-contained report: summary ratios, a table and a log-scale chart per section and scale, durable commits, concurrency, load, open and native results, problems, settings and every query's SQL |
| `summary.md`, `summary.csv` | The same numbers as text |
| `results.jsonl` | One record per case and engine: status, ops, p50/p95/p99, mean, rate, and the SQL |
| `meta.json` | Host, CPU, versions and arguments |

Engines: `dsadb` (in memory, Python module), `dsadb-paged` (an indexed
snapshot written by `Connection.save_indexed` and opened as a paged
reader; the `open` section also times a plain one, `dsadb-paged-plain`,
whose reader reads every row as it opens), `sqlite` (in
memory), `sqlite-file` (the same data in a read-only file), `postgres` and
`mariadb` (when `PG_DSN` and `MARIADB_DEFAULTS` name servers; the Nix app
starts private ones with durable settings). Choose with `--engines`.

Sections (`--sections`): `load`, `key`, `scan`, `group`, `distinct`,
`sort`, `join`, `subquery`, `window`, `set`, `string`, `text`, `write`,
`durable`, `concurrency`, `open`, `native`. Reads run 78 cases at each
`--rows` scale; each case warms up, then runs until `--min-ops` and the
`--seconds` budget are met (slow statements run fewer times). Access is
random: every operation draws fresh parameters (keys, ranges, filter
values) uniformly over the whole data set from a seeded sequence that
every engine shares, so no small set of keys is repeated and caches do
not flatter anyone. The warm-up's and the first runs' results are
compared with the first engine that answered; values are compared after
canonicalization (integral decimals and floats as integers, booleans as
0 and 1). Writes are random too: the write table holds even ids, updates
pick existing rows at random, and inserts, upserts, MERGE, deletes and
reinserts, and the 100-row transactions take odd ids at random places
between them, each once; the engines then compare `COUNT(*)`, `SUM(a)`
and `SUM(id % 1000)` between engines that ran the same statements
(MERGE is skipped where the engine has none). Durable commits insert
rows at random ids. The native C harness draws a random key for every
point query. Durable commits
use a dsadb live directory, SQLite in WAL mode with `synchronous=FULL`,
PostgreSQL defaults and MariaDB with `innodb_flush_log_at_trx_commit=1`
and `sync_binlog=1`. Concurrency spawns 1, 2, 4 (and 8 on larger hosts)
reader processes that share a dsadb snapshot, a SQLite file or a server,
and reports total operations per second from a common start barrier.
Text search runs over 10,000 documents (at most) of pseudo-words that no
engine stems or stops, each engine with its own index: a GIN index on
`to_tsvector('simple', body)` for dsadb and PostgreSQL, an FTS5 table
with the unicode61 tokenizer for SQLite and a FULLTEXT index for
MariaDB, queried in each one's syntax (tsquery, FTS5 MATCH, boolean
MATCH ... AGAINST), so that every engine returns the same rows.

Every statement has a `--timeout` (20 s): dsadb uses the module's
`timeout`, SQLite a progress handler, PostgreSQL `statement_timeout` and
MariaDB `max_statement_time`; a case over it is reported as `timeout`. A
mismatch or an error is reported in the summary and does not stop the run.

The summary's ratio for each engine is the geometric mean, over the
cases both ran, of that engine's median latency divided by dsadb's: above
1 dsadb is faster. Latency includes each engine's Python interface:
binding, execution, fetching every row and, for servers, the socket round
trip. The native section runs `bench/embedded.c` (`dsadb-bench`,
`sqlite-bench`) for engine-only latencies.

Older single-purpose runners follow.

## Indexed subqueries

Run `nix run .#benchmark-subqueries` from the repository root. The command
builds a temporary snapshot, checks results and writes a new
directory under `bench/results` containing an HTML chart and JSONL
profiles. Use `-- --help` for the row count, key count, repeats, memory budget,
output directory and optional previous dsadb binary. Each case warms up once.
The runner rotates case order and measures engine fetch time in fresh CLI
processes. The operating system page cache can remain warm across runs.


For process scaling, TCP contention, and Docker/Podman or two-host runs, see [parallel benchmarks](network/README.md).

`make bench` measures CPU time for a prepared primary-key lookup versus a
forced full scan inside dsadb. Run it when changing the planner or lookup path.

The Python workloads reach dsadb through the compiled `dsadb` module
(`packages.dsadb-python`, `make python`), which binds, executes and collects
each statement in one C call, as Python's sqlite3 module does. Set
`DSADB_ADAPTER=ctypes` to measure the older ctypes adapter instead; each
query then pays roughly 3 µs of ctypes calls. Rows record the adapter.

`compare.py` measures a warm single-client read workload through each engine's
normal interface. It checks every result and emits one JSON line per workload
and repeat. It times each query through fetching its last row, including binds,
adapter overhead and any transport. Setup, warmup, result verification and
reporting are outside the measured query time. An incorrect result or database
error aborts the run. The reported rate divides successful operations by the
sum of measured query latencies.

| Workload | Operation |
| --- | --- |
| `point` | Select one value by uniformly sampled primary key |
| `point_miss` | Look up a primary key outside the stored range |
| `pk_join` | Look up one item and join its payload to a small keyed table |
| `filtered_join` | Select up to four items by payload, join to qualifying groups, and verify the resulting count |
| `range_count` | Count up to 64 consecutive primary keys |
| `scan` | Sum one column across every row |
| `topn` | Sort by an unindexed value and return a small parameterized page |

The integer payload is a seeded permutation. Primary keys are inserted in
ascending order. All adapters use the same schema, rows, query parameters and
expected results for a given seed. dsadb and SQLite use in-memory connections.
PostgreSQL and MariaDB use session-local temporary tables on running servers.
The PostgreSQL adapter prepares parameterized queries. The MariaDB adapter uses
PyMySQL's text protocol. The output records these differences.

## Run from the repository root on NixOS

| Command | Workload |
| --- | --- |
| `nix run .#benchmark-scaling` | Fixed-work process scaling across four local engines, with managed servers and an offline report |
| `nix run .#benchmark-quick` | Four-engine smoke run, 1,000 rows and 30 measured queries per workload |
| `nix run .#bench` | Full native and four-engine read suites |
| `nix run .#benchmark-embedded` | Python adapters for dsadb and SQLite |
| `nix run .#benchmark` | Native C, embedded dsadb and SQLite |
| `nix run .#benchmark-servers` | Four-engine Python adapter comparison |
| `nix run .#benchmark-postgres` | PostgreSQL only |
| `nix run .#benchmark-mariadb` | MariaDB only |
| `nix run .#benchmark-all -- --rows 10000 --queries 200 --repeat 3` | Native suite followed by adapter suite |

Every command creates a fresh timestamped run beneath `bench/results/`
in the current directory and prints its path. Override the parent directory
with `DSADB_BENCH_RESULTS`. Open the printed `index.html` for plots, CSV
summaries and links to the raw data. Each adapter has a driver log and a row
in `adapters/status.tsv`. An adapter failure lets the other adapters finish.
The runner exits nonzero, records FAILED and excludes partial files from the
plots. A successful run gets a COMPLETE marker.
Native JSONL, percentile plots and CSV summaries go in `native/`.
Adapter results and server logs go in `adapters/`. The root records
arguments, host and the dsadb store path. CSV percentiles summarize the
individual repeat percentiles using the median.

The flake supplies the selected engines and Python drivers. Server runs
start temporary Unix-socket instances as the current unprivileged user.
Server state lives in a short private temporary path and is removed on exit.
CLI options apply to the Python workloads. The native workload uses 10,000
rows, three repeats, and fixed query counts. Run the native and adapter
measurements separately when interpreting interface overhead.

Use identical `--rows`, `--queries`, `--warmup`, `--repeat`, and `--seed`
settings. Start with the defaults and inspect the per-run median, p95 and p99.
Rotate engine order across independent runs and keep the raw JSON. Record CPU,
RAM, storage, server settings and socket or TCP transport alongside it. Collect
RSS and CPU separately for the driver and each server when comparing resource
costs. Verify execution plans on the actual test schema when explaining a gap.

For parallel write measurements, use persistent tables on the
same storage, equivalent isolation and durability settings, the same commit
batch size and the same initial data for each run. Report commits per second
and commit latency separately for one client and increasing concurrency.
Confirm committed data survives recovery before publishing throughput. Add
working sets larger than the configured buffer budget once dsadb supports
live page-backed scans. Keep these results separate from the warm read suite.

## Durable single-client writes

```sh
DSADB_BENCH_DATA="$PWD/bench-data" nix run .#benchmark-durable -- \
  --rows 2000 --warmup-rows 100 --batch-sizes 1 10 100 --repeat 3
```

Choose a data path on the filesystem you want to measure. The runner creates
private server data directories there and uses short local Unix socket paths.
The default data path is inside the run directory. The CSV and JSONL outputs
are under `adapters/`. The runner records the data filesystem in `storage.txt`.
For a tail-latency study, choose enough rows to obtain thousands of commits at
each batch size. With 2,000 rows and groups of 100, a repeat has only 20 samples.

The HTML report charts rows per second and p95 COMMIT latency by batch size.

Each engine inserts the same seeded permutation into a regular primary-key
table. Each batch size must divide both the warmup and measured row counts.
A fresh table per repeat/batch starts with the same warmup row count.
dsadb uses a live directory. SQLite uses WAL and FULL synchronization.
The PostgreSQL run checks local synchronous commits, fsync and full-page
writes. The MariaDB run uses InnoDB, checks commit flushing and records binary
logging and its sync setting. These settings are stored alongside each result.

`transaction` latency spans BEGIN through acknowledged COMMIT. `commit_ack`
times the COMMIT call alone. Throughput divides measured rows or transactions
by the full measured loop time. After closing the connection, a fresh one
checks both columns of every row in key order. This exercises ordinary reopen.
Power-loss and torn-write coverage belongs to the storage fault suite.
The benchmark includes adapter and local transport cost. Scripts with remote
connection settings should target a dedicated benchmark database.

The native embedded read harness checks result cardinality, exact integers
and top-N row order. It reports nearest-rank p50, p95 and p99 and the rate
derived from summed query time. Each repeat measures 2,000 point reads or
counts and 1,000 scans or top-N queries. Use the same harness revision and
build flags when comparing commits. The historical reference files retain
the older sampling scheme.


## Measuring indexed hits and misses

The native and adapter workloads report successful lookups as `point` and
absent keys as `point_miss`. The native runner also writes separate files in
`native/blocks/`. For each distribution it measures 100 blocks of 512
prepared lookups after one warm-up block. Each block uses one pair of clock
reads. Correctness verification runs after timing. The median block average
and overall throughput are distinct from the per-query latency percentiles.

```sh
DSADB_POINT_ROWS=100000 nix run .#benchmark
```

The block dataset defaults to 10,000 rows and accepts 1 through 1,000,000.
The cursor series uses each engine's ordinary bind/execute/fetch interface.
The dsadb scalar series makes one lookup call per key. The bulk series passes
all 512 keys in one call. Each interface receives the same deterministic keys.
The native runner writes an interface field in the block JSONL records and
plots their hit and miss rates in `native/blocks/throughput.svg`. Compare
the two cursor series for the ordinary prepared-SQL comparison. Use the other
dsadb series to measure the effect of switching the application's API.
The Python dsadb point adapter calls the scalar interface.

### Exact vector metrics

Run `make python`, then compare scalar vector distance metrics with a
brute-force Python oracle. No external service or package is needed.

```sh
python3 bench/vector_metrics.py --rows 4000 --dimensions 32 --queries 12 --repeat 3
```

The seeded clustered workload includes zero and NULL vectors; use
`--distribution uniform` for uniform data or `--metrics l2 cosine` for a
smaller run. Each JSON row reports p50/p95/p99 latency, checked ranks, ID
overlap and, when available, distance calls. `--samples` keeps the
individual timings. Load and index declaration time are separate. The
timed interval includes Python binding and result conversion, but not
the oracle. ID overlap may differ from one for nearly tied scores; the
run fails if the returned distance or distance ranking disagrees with
the oracle beyond tolerance.

The HNSW and IVFFlat profiles create declarations over the same vectors.
They do not traverse an approximate index, so these numbers establish an
**exact-search baseline**, not an ANN quality or performance claim. The
L1 query uses an L2 declaration as a control, not an L1 opclass.

### Opt-in native cosine candidate index

See [Native cosine nearest neighbors](../docs/vector-ann.md) for the API,
visibility rules, and a separate recall/latency benchmark. This is native
SimHash candidate search, not SQL HNSW or IVFFlat. Run `make`, then
`python3 bench/vector_ann.py` to compare with exhaustive cosine ranking.
