# Parallel and network benchmarks

Run from the repo root. Begin with a short verified run:

```sh
nix run .#benchmark-parallel -- --rows 1000 --operations 24 --workers 1 2 --repeat 1
```

For a local comparison across DSADB, SQLite, PostgreSQL and MariaDB:

```sh
nix run .#benchmark-scaling -- --rows 1000 --operations 100 --workers 1 2 --repeat 2 --workloads point range hot_update rollback mixed
```

The flake supplies the Python drivers and database tools. This command starts
the requested server engines on private Unix sockets and stops them at exit.
It supplies the connection settings, writes server logs to the run directory
and prints the offline HTML report path. Use `--data-dir` to choose the
filesystem for the embedded files and local server storage.

For embedded reads, start each engine on the same local filesystem. Each DSADB
process opens the same snapshot with db_open_snapshot_reader. Each SQLite
process opens the same SQLite database read-only. Files contain the same rows.

```sh
for rows in 1000 10000 100000; do
  nix run .#benchmark-parallel -- --rows "$rows" --operations 1000 --workers 1 2 4 8 --repeat 3 --data-dir "$PWD/bench-data"
done
```

Read workloads cover uniform primary-key hits, misses, a hot 16-key set,
64-key range sums, full sums, grouped counts, DISTINCT and ordered top-10.
The optional hot_update, rollback and mixed workloads use persistent writable
tables. DSADB opens its live database for single-worker writes and its shared
snapshot for parallel reads. SQLite, PostgreSQL and MariaDB can also run the
write workloads at larger worker counts. Hot updates target the same counter;
mixed runs one committed increment for every four primary-key reads. Rollback
measures BEGIN, UPDATE and ROLLBACK together.
Every read checks the expected rows and ordering. The controller checks the
final committed counter after each write run.

## DSADB over TCP

For a fixed-work comparison of multiple DSADB client processes, start
a **dedicated disposable** store on the server. For a same-host run:

```sh
dsadb --database "$(mktemp -d)" --serve --host 127.0.0.1 --port 15432 --no-socket
```

From another terminal (or the benchmark client machine), set the
connection string. This example uses local loopback without TLS; for
cross-host tests use your deployment's normal authentication and TLS.
The runner bounds connection setup, not an already-connected server's
response time. Use an outer job deadline for unreliable remote hosts and
a disposable benchmark database for cleanup if that deadline is hit.

```sh
export DSADB_TCP_DSN='host=127.0.0.1 port=15432 user=dsadb dbname=db sslmode=disable'
nix run .#benchmark-tcp -- --engines dsadb-tcp --rows 1000 \
  --operations 200 --workers 1 2 4 --repeat 2 \
  --workloads point range hot_update rollback mixed
```

Each worker process keeps a psycopg connection open; the controller
creates and drops one uniquely named table, validates fetched rows, and
checks the final counter for every write run. The report distinguishes
`dsadb-tcp` from embedded `dsadb`, uses unnamed parameterized TCP
requests, and records the statement mode without the connection string
or client hostname. A local result
measures separate OS processes over loopback, not separate computers.
With psycopg installed, run `make test-bench-dsadb-tcp` for the local
correctness and report smoke without a pre-existing server.


## Two database servers and a separate client container

Docker Compose starts three containers on a private bridge. No host database
ports are published. Use a Compose-capable Podman installation by substituting
`podman compose`. Run from the repository root:

```sh
mkdir -p bench/results
docker compose -f bench/network/compose.yaml run --build --rm client \
  --rows 10000 --operations 1000 --workers 1 2 4 8 --repeat 3 \
  --workloads point miss hot range scan groups distinct topn hot_update rollback mixed
docker compose -f bench/network/compose.yaml down
```

Each worker opens one TCP connection. The generated benchmark tables have
unique names and are dropped on normal exit. Results remain in bench/results.
All three containers share host CPU, memory, kernel and disk. Image tags select
major releases; record image digests when publishing results.

## Real client and server machines

Run the client on machine A; provision a dedicated benchmark database and
user on machine B with permission to create, insert, select, update and drop
benchmark tables. Set PG_DSN for psycopg and/or MARIADB_DEFAULTS to a private
PyMySQL client config with host, port, user, password and database. Select the
engines actually configured. Use your deployment's normal TLS settings.

```sh
nix run .#benchmark-tcp -- --engines postgres mariadb --workers 1 4 8 \
  --rows 10000 --operations 1000 --repeat 3 --workloads point range hot_update rollback mixed
```

## Interpretation

Each worker opens a connection and does one warmup, then waits at a start
barrier. A repeat partitions the same seeded trace across workers. Increasing
workers keeps the total work constant. Query latency covers execution and fetch;
throughput uses elapsed wall time across all workers, including correctness
checks. For mixed traffic the reported percentiles combine reads and writes.
Max open time includes client initialization. Client CPU is summed across
workers; RSS is the largest individual client high-water mark on Linux. It
includes Python and the trace. Server CPU/RSS and network RTT require separate
measurement. OS caches are unmanaged. Use at least 1000 measured operations
when interpreting p99. Keep input size, machine, storage, versions, cache
conditions, server durability settings and transport in your comparison.

Each invocation prints a unique results directory. runs.jsonl retains completed
cases on failure. summary.csv contains one row per repeat and COMPLETE marks
success. Open index.html for throughput and p95 plots against worker count.
scaling.csv contains medians across repeats. Each speedup uses the same
engine and workload at one worker as its baseline. If that baseline is
missing, the report leaves speedup blank. A failed measurement produces a
partial report from completed samples. To regenerate a report from an
earlier run, use `python3 bench/parallel_report.py PATH_TO_RUN`. Existing local server runners
accept DSADB_BENCH_STARTUP_SECONDS (default 90); driver and startup logs stay
in the run directory.
