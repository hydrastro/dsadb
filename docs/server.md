# The server

`dsadb --serve`: PostgreSQL's protocol, passwords, TLS, replication, backups and monitoring.

**On this page:** [A server: PostgreSQL's protocol (dsadb --serve)](#a-server-postgresqls-protocol-dsadb---serve) · [Passwords (SCRAM-SHA-256), psql's \d, and pg_stat_statements](#passwords-scram-sha-256-psqls-d-and-pg_stat_statements) · [TLS, and each connection's temporary tables](#tls-and-each-connections-temporary-tables) · [Operations: pg_stat_activity, cancelling, terminating, statement logs](#operations-pg_stat_activity-cancelling-terminating-statement-logs) · [Replication, hot standbys and point-in-time recovery](#replication-hot-standbys-and-point-in-time-recovery) · [Automatic failover](#automatic-failover) · [Monitoring, rewinding an old primary, and incremental base backups](#monitoring-rewinding-an-old-primary-and-incremental-base-backups) · [Two-phase commit, parallel scans and logical replication](#two-phase-commit-parallel-scans-and-logical-replication)

## A server: PostgreSQL's protocol (`dsadb --serve`)

The `dsadb` program serves a database over PostgreSQL's
frontend/backend protocol, so psql, libpq, psycopg, pgbench, JDBC and
the other PostgreSQL clients and drivers connect to it:

```sh
./build/dsadb --database shopdb --serve --port 5433            # TCP on 127.0.0.1 and /tmp/.s.PGSQL.5433
psql -h 127.0.0.1 -p 5433 -c "SELECT count(*) FROM orders"
./build/dsadb -h 127.0.0.1 -p 5433 -c "SELECT count(*) FROM orders"  # dsadb's own shell (docs/shell.md)
pgbench -h 127.0.0.1 -p 5433 -i -s 10 && pgbench -h 127.0.0.1 -p 5433 -c 16 -T 30
```

Simple and extended queries (Parse, Bind, Describe, Execute, Sync, Close,
Flush, pipelines), `$n` parameters in text or binary (a parameter with no
declared type is read as the type its use asks for, as a quoted string in
its place would be: a column it is compared with or assigned to, a
LIMIT), results in text or binary for every type (numeric, dates and
timestamps, intervals, bytea, arrays in text), command tags with their
row counts, PostgreSQL's errors with their SQLSTATE, and its transaction
rules: an error in a transaction block fails the block until ROLLBACK
(COMMIT of a failed block rolls it back), and several statements in one
simple query run as one transaction, as do the statements of a
[pipeline](#pipelines) before its Sync. `COPY ... FROM STDIN` and `TO
STDOUT` (psql's `\copy`, pgbench's loading, psycopg's `copy()`) work,
with values as PostgreSQL writes them (intervals, arrays, bytea). A
statement prepared on the server is prepared again at its next Bind when
DDL in any session changed what it reads, as PostgreSQL plans a cached
statement again. Drivers that prepare (psycopg after five runs, JDBC,
asyncpg) see no error. Only a statement whose result columns changed
fails, each time, with PostgreSQL's 0A000 "cached plan must not change
result type".

By default one thread serves every connection; [I/O
threads](#io-threads) can take the sockets' reads and writes, and
[engine threads](#engine-threads) the statements, each on a copy of the
database: reads, and [writes](#writes-on-the-engine-threads), whose
changed rows the server's engine checks and applies. Each connection has a session of its
own (`db_session_new`/`db_session_use`): its SETs, time zone, schema,
user and role, PREPAREd statements, cursors and open transaction.
Transaction blocks run side by side, READ COMMITTED as PostgreSQL's
default (see [Transactions side by
side](transactions.md#transactions-side-by-side-read-committed)): a statement that needs
a row another open block wrote waits for that block's end, a deadlock
fails one of the two (40P01), and a simple query whose second statement
waits resumes there. REPEATABLE READ and SERIALIZABLE blocks run beside
the others on snapshots ([serializable](transactions.md#serializable-beside-other-sessions-serializable-snapshot-isolation)).
A block that changed the schema, a SERIALIZABLE one under
`serializable_isolation = exclusive`, and a connection reading a result
it suspended hold the database until they end; settings a connection
names at startup (libpq's `options=-c name=value`, or a setting's name,
as asyncpg's `server_settings` send them) are SET in its session; `--idle-transaction-timeout MS` rolls back
and closes a connection that idles in a block. Commits run with their sync
owed (`db_set_group_commit`) and one sync pays for all the commits of a
round, whose replies wait for it: group commit. The sync runs on [a
thread of its own](#the-logs-sync-on-its-own-thread) while the server
goes on. `--auth
scram-sha-256` (or `password`) asks for passwords and logs each
connection in as its role (see
[Passwords](#passwords-scram-sha-256-psqls-d-and-pg_stat_statements)).
`--host`, `--port`,
`--socket-dir`, `--no-tcp`, `--no-socket` and `--max-connections` place
it, and `--no-shapes` turns off the [shape
cache](performance.md#simple-queries-at-the-speed-of-prepared-ones-and-stores-that-compact-themselves); a server's database may use half the machine's memory unless
`--memory-limit` says otherwise. `--tls-cert` and `--tls-key` turn on TLS
([TLS](#tls-and-each-connections-temporary-tables)); without them an
SSLRequest is answered N.

pgbench against PostgreSQL 16 (dsadb's default scheduler; pg_stat_statements
on in both; pgbench on the same machine with a thread per client; scale 1,
freshly initialized, durable; the median of three 5-second runs;
transactions per second):

| workload | clients | dsadb | PostgreSQL 16 |
| --- | --- | --- | --- |
| TPC-B (`BEGIN`, five statements, `END`) | 1 / 4 / 16 | 2,772 / 5,585 / 4,089 | 1,952 / 3,512 / 2,398 |
| TPC-B, prepared (`-M prepared`) | 1 / 4 / 16 | 3,056 / 5,234 / 4,005 | 2,661 / 4,369 / 3,044 |
| simple update (`-N`: no hot rows) | 1 / 4 / 16 | 4,093 / 7,578 / 10,948 | 3,370 / 7,945 / 7,847 |
| select-only (`-S`) | 1 / 4 / 16 | 27,290 / 92,123 / 139,401 | 17,941 / 97,146 / 79,311 |

Under the other schedulers, with `--max-tries=1000`, TPC-B ran at 3,238 /
5,603 / 4,707 adaptive and 3,158 / 3,006 / 1,418 optimistic: every
transaction updates the one branch row, the case where optimistic
concurrency loses ([schedulers](transactions.md#choose-your-scheduler-pessimistic-optimistic-or-adaptive)).

PostgreSQL wins two cells, both with four clients and by about 5%: there
pgbench's four threads and PostgreSQL's four processes share the machine,
while one thread serves every dsadb connection (most of its time goes to
the kernel's reads and writes, one of each a transaction). With pgbench on
two threads, select-only ran at 92,013 / 167,689 with 4 / 16 clients
against PostgreSQL's 53,723 / 77,180, and simple update at 7,719 / 11,156
against 9,694 / 8,628. pg_stat_statements costs nothing measurable.
The sockets' reads and writes can go to [I/O threads](#io-threads), and
reads to [engine threads](#engine-threads), each with a copy of the
database.

Idle connections cost nothing per query. On Linux the server waits on one
epoll set, and a round visits only the connections with something to do:
input, a reply another connection's statement gave them (`NOTIFY`, a
termination), a lock wait, a replication stream, a login, a close. Every
connection is visited every 100 ms besides, for the timeouts. With 300
idle connections open, a prepared point query costs the server about
11,800 instructions, against 11,400 with none (43,700 before). Elsewhere,
or built with `CPPFLAGS=-DDSADB_NO_EPOLL`, `poll()` watches every
connection each round.

A prepared statement keeps what every run of it would work out again:
its first words (for the command tag and the transaction checks) and its
RowDescription, sent again while the engine's statement, the result
formats and the columns' types are those it was made for. A Bind with
16 parameters or fewer allocates nothing for them, nor for the unnamed
portal's name. Together these bring a prepared point query's server cost
from 11,400 instructions to about 7,700.

### Pipelines

A client in pipeline mode (libpq's `PQenterPipelineMode`, psycopg's
`conn.pipeline()`, pgbench's `\startpipeline`, JDBC's batches) sends
many statements and one Sync, and reads the answers after. They run as
PostgreSQL runs them:

- The statements before a Sync are one implicit transaction, committed
  at the Sync: a pipeline of writes costs one commit. An error rolls
  back the statements before it in the pipeline too, and the server
  skips the rest until the Sync.
- `BEGIN` in a pipeline makes its transaction a block that goes on after
  the Sync; `COMMIT` and `ROLLBACK` end it, and the statements after them
  start another. `SAVEPOINT`, `RELEASE` and `ROLLBACK TO` fail there
  (25P01), as in PostgreSQL. `CHECKPOINT` commits what came before it.
- A statement whose Sync follows it at once runs alone, as before.
- The answers wait for the Sync, or a Flush, and then go out together;
  an error goes out at once, with the answers before it.

`make bench-pipeline` runs pgbench at several pipeline depths on random
keys of a 100,000-row table: a point read, an upsert, and a mix (a read
four times in five, else an upsert), against dsadb and, given its
connection, a PostgreSQL server:

    make bench-pipeline BENCH_ARGS='--pg "host=/tmp port=5432 user=postgres dbname=postgres" --depths 1,4,16,64'

Statements a second here, on two cores with PostgreSQL 16 (durable
commits on both, five seconds a run):

| Workload | Clients | Depth 1: dsadb | PostgreSQL | Depth 16: dsadb | PostgreSQL | Depth 64: dsadb | PostgreSQL |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| read | 1 | 22,341 | 20,704 | 170,697 | 95,045 | 290,154 | 118,779 |
| read | 8 | 91,786 | 100,550 | 341,639 | 359,125 | 412,441 | 340,506 |
| upsert | 1 | 8,616 | 9,412 | 75,272 | 44,229 | 126,455 | 54,604 |
| upsert | 8 | 19,756 | 19,040 | 110,508 | 84,355 | 210,485 | 62,878 |
| mix | 1 | 16,700 | 16,634 | 91,510 | 66,835 | 148,366 | 101,359 |
| mix | 8 | 47,503 | 51,827 | 156,503 | 119,806 | 227,526 | 169,881 |

At depth 64 one client runs 13 times as many reads and 15 times as many
upserts as at one statement a round trip; PostgreSQL runs about 6 times
as many. With eight clients on two cores, reads at depths 1 to 16 are
where PostgreSQL's processes still lead (0.8 to 0.95 times its rate):
one engine thread runs the statements.

### I/O threads

`--io-threads N` (or `auto`: one per core but one) starts N threads that
share a round's socket reads and writes with the engine's thread. Once
epoll names the ready connections, their reads are cut into slices, one
for each thread and one for the engine's, and the engine waits for every
slice before it runs the messages; after the round, the connections with
replies are written the same way. Statements still run on the engine's
thread alone, so transactions, locks and their order are as without I/O
threads, and a connection is in one thread's hands at a time. A round
shares its work only when `--io-min-ready` connections or more are ready
(two per thread by default), so a lone client's latency stays as it was.
A thread done with its slice looks for the next batch `--io-spin` times
(10,000) before it sleeps, and the engine's thread looks as long for the
slices' end; `--io-spin 0` puts them to sleep at once. A connection in a
TLS handshake, or not yet recognized as CQL, is read by the engine's
thread. `SHOW io_threads`, `SHOW io_min_ready` and `SHOW io_spin` give
the values in use, and `DSADB_DEFAULT_IO_THREADS`,
`DSADB_DEFAULT_IO_MIN_READY` and `DSADB_DEFAULT_IO_SPIN` set the defaults
at build time.

The threads pay where the kernel's socket work is what holds the
engine's thread back and cores are free beside it: many connections
active at once on a machine with cores to spare. Here, on two cores of
which pgbench needs one, they cost throughput (select-only with 32
clients ran at about 0.65 times the rate without them), so the default
is none. `make bench-io-threads` runs pgbench against each setting and
prints each one's rate beside the rate without I/O threads:

    make bench-io-threads BENCH_ARGS="--threads 0,1,3,auto --clients 1,16,64,256 --seconds 20"

When I/O or engine workers are requested the server installs its
queue locks around fork before listening. If pthread_atfork fails,
startup reports the error and stops. A server with both worker counts
zero does not need these hooks. This protects the server queues only.
Disable background compaction on a platform where the child cannot
use the allocator after a threaded fork.

`tests/io_threads.py` runs many connections at once, large results,
NOTIFY and connections that leave mid-result with two I/O threads that
take every round's work, and checks that the answers are those of a
server without them.

### Engine threads

`--engine-threads N` (or `auto`: one per core but the server's own and
its I/O threads') starts N engine threads, each with its own copy of the
database, that answer reads beside the server's engine, and run
[writes](#writes-on-the-engine-threads) for it to apply. The server must
be a primary with a live database (`--database`). When it starts it
saves a snapshot that each thread opens as an in-memory database (a
VACUUM first when its tables keep slots for deleted rows: the copies
number rows as the store does); from then on every change record the
primary syncs (the same records a hot standby receives) goes to the
copies, which apply them in order, a background compaction's
renumbering too (below). No engine state is shared between threads:
records, statements and reply bytes are what move between them.

A statement goes to an engine thread when that thread can answer it as
the server's engine would:

- a single `SELECT`, `WITH`, `VALUES` or `TABLE` statement, from a
  simple query or from an extended-protocol Bind of the unnamed portal
  followed by its Describe and Execute (all rows) and a Sync, with the
  Parse of the unnamed statement before them when it came with them;
- outside a transaction block, from a session that has made no temporary
  objects and whose transactions are not SERIALIZABLE;
- when the copies have every commit acknowledged before the statement
  came. A commit under `synchronous_commit = off` is acknowledged before
  its sync and reaches the copies only with it, so reads stay on the
  server's engine until then; so do a connection's statements while its
  own replies wait for a sync.

The job carries the session's state: its settings, time zone, read-only
default, user, role, schema and pid. It also carries the serial the copy
must have applied first, so the statement sees every commit acknowledged
before it arrived, from any connection, including its own. Until the job
is done the connection reads no further messages, so replies go out in
order. A copy refuses what only the primary can answer: statements other
than plain `SELECT`s (a `SELECT` of a data change delta table, `FINAL
TABLE (UPDATE ...)`, changes data), locking reads, sequence functions, `set_config`,
advisory locks, `txid_current`, the server's own views (activity, locks,
statistics, replication, prepared statements and transactions, settings)
and functions about the server's own state (sizes, log positions,
recovery, cancelling backends). It also refuses any statement that fails
there. The server's engine then runs the statement as if it had never
left, so errors and their positions are always its own. A cancel (a
CancelRequest, or `pg_cancel_backend`) stops a statement running on an
engine thread.

A Parse of the unnamed statement that arrives with its Bind, Describe,
Execute and Sync goes to the engine thread with them. That is what
libpq's `PQexecParams`, psycopg (before a statement is prepared) and
JDBC (below its prepare threshold) send for each query with parameters.
The engine thread prepares the statement on its copy, or takes it from
the statements it keeps when the same text came before, so the server's
engine does not prepare it at all. Parameter types that Parse leaves out
are those the engine thread's statement infers, as on the server. The
server keeps the statement as Parse gave it, and prepares it only when
the connection binds or describes it again in another round. If the
engine thread refuses the job, the server's engine runs the Parse and
the rest as if they had never left, so a Parse error is reported as
usual and leaves no statement behind.

Handing a read over costs more than a quick read itself. The server
therefore times each statement (each shape, for simple queries) on the
engine threads. One that took less than `--engine-min-us` microseconds
(50 by default) runs on the server's own engine from then on, and is
measured again one run in 64. So does one under 2 ms from a connection
that is alone: no other connection ran a statement in the last 2 ms,
none has input waiting, and no engine thread runs a job. A lone client
gains nothing from the hand-off, which only adds to each statement, and
nothing waits behind such a statement long; a longer one still goes, so
that one arriving meanwhile need not wait for it. `--engine-min-us 0`
sends every read that can go, alone or not, which pays when the
server's thread is the bottleneck and cores are free.

The costs:

- Each copy holds the data the database holds in memory, with the
  database's memory limit.
- Every write is applied once more on each copy.
- A copy that cannot apply a record stops, and the others go on; with
  none left, reads stay with the server's engine.
- Statements an engine thread runs are not counted in the primary's
  `pg_stat_statements`.

`SHOW engine_threads` gives the threads that answer, and `SHOW
engine_statements` and `SHOW engine_fallbacks` count the statements
they answered and those they sent back. `SHOW engine_parses` counts the
Parses they took with their statements. `SHOW engine_min_us` gives the
threshold in use. `DSADB_DEFAULT_ENGINE_THREADS` and
`DSADB_DEFAULT_ENGINE_MIN_US` set the defaults at build time.

On two cores, with pgbench beside the server, two engine threads ran a
prepared aggregate over 10,000 rows at 2.4 times the rate of the server
alone, with half its latency. Point reads stayed with the server's
engine, at the same rate as without engine threads (with every read
sent, they ran at about half that rate here). `make bench-engine-threads`
compares settings on point reads, range reads and a mix of reads and
updates:

    make bench-engine-threads BENCH_ARGS="--threads 0,1,2,4,8 --clients 1,8,32 --seconds 20"

Run so here (10 s each, the range and mixed workloads, two cores shared
with pgbench), two engine threads ran the range reads at 1.8 to 1.9
times the server alone with 8 and 32 clients and halved their p99
latency (176 to 89 ms, 606 to 337 ms); the mix ran at 1.7 to 1.8 times,
its p99 from 176 to 118 ms and from 1,011 to 596 ms. Four and eight
threads, more than the cores, ran them at 1.7 to 2.0 times with about
the same p99s. One client gained nothing: its reads run one at a time.
The p99 comes from pgbench's per-transaction log (`-l`).
`DSADB_TEST_ENGINE_THREADS=N` runs `tests/engine_threads.py` with N engine
threads; its checks pass with 1, 2, 4 and 8.
The `heavy` and `update` workloads measure [writes](#writes-on-the-engine-threads),
and a setting ending in `:reads` keeps them on the server's engine
(`--threads 0,2:reads,2`).

`--protocol extended` sends a Parse before each Bind, as `PQexecParams`
does. With every read sent to the engine threads (`--min-us 0`) and 16
clients, two engine threads ran those point reads at about 58,000 to
67,000 per second here, where they ran at 30,000 when the server's
engine prepared each statement first; the server's CPU per read went
from 39 to 17-20 microseconds. With quick reads kept on the server's
engine (the default threshold) nothing changes: the server's engine
spends the same instructions on each read as before.

`tests/engine_threads.py` checks that a corpus of queries gives the same
answers on the engine threads as on the server's engine, over both
protocols and both formats, under changed time zones, search paths,
users with row security, and date and interval styles. It also checks
that every write is seen by the next read from any connection, with
writers and readers running at once. Temporary tables, sequences,
`set_config`, advisory locks, the server's views and errors must stay
with the server's engine. Schema changes, `VACUUM` and a restart must
reach the copies, and a long read must be cancellable. Finally, quick
reads must stay and slow ones go, and pgbench's read-only run must
succeed in each protocol mode.

### Writes on the engine threads

With engine threads, writes go to them too (`--engine-writes on`, the
default; `off` keeps them on the server's engine). An `INSERT`,
`UPDATE`, `DELETE` or `MERGE` outside a transaction block runs on a copy,
in a transaction the copy never commits. With its reply the copy hands
back what the statement changed: each row it inserted, and for each row
it updated or deleted the slot, the version it replaced and the new one.
At the end of the round, before the round's sync, the server's engine
applies those changes in the client's session, as the statement's own
transaction, when all of this still holds:

- each updated or deleted row is in its slot as the version the copy
  replaced, and the keys of each new row are free;
- no other session's open transaction holds one of those rows or keys
  (a row it changed, a key it inserted, a locking read), and no prepared
  transaction holds the table;
- the schema, and the store's numbering of the rows, are as they were
  when the statement went.

The changes are then made as the statement made them on the copy, and
committed: the log, the replicas, `pgoutput` and the copies see an
ordinary commit, and the reply goes out after the round's sync, as any
commit's does. When something moved on, nothing is applied. The
statement's messages, which the connection left unread while the copy
ran them, are read again and run on the server's engine as if they had
never left: its waits for other transactions, its errors and its answer
are the server engine's own. A statement whose changes miss twice in a
row stays on the server's engine from then on, measured again one run in
64, as a quick statement does.

So a write answers as the server's engine would. The rows it changed are
the ones it would have changed, changed the same way. Its other reads (a
subquery, a join, a unique check) saw every commit acknowledged before
the statement came, as the snapshot a READ COMMITTED statement takes at
its start does.

A READ COMMITTED transaction block's reads and writes go too, while its
transaction stays the server engine's. Each of its statements carries
what the block changed so far, which the copy replays first, so the
statement reads the block's own writes; the copy then hands back
everything the block changed, and the server's engine applies the
statement's part in the client's open transaction. Between statements
that transaction parks as any does: under the pessimistic scheduler its
rows are locked, and others' writes of them wait for its end; under the
optimistic one, whoever commits first wins, and the block that loses
fails with 40001. `BEGIN`, `COMMIT`, `ROLLBACK` and savepoints run on the
server's engine.

These stay on the server's engine:

- statements of blocks at REPEATABLE READ or SERIALIZABLE, or with
  savepoints or open cursors, and the rest of a block once one of its
  statements changed rows on the server's engine; and statements of a
  session that made temporary objects or whose transactions are
  SERIALIZABLE;
- statements that take a generated key other than a sequence's value, or
  name `ROW_ID()`;
- writes to a table that a foreign key, an incremental view, a ledger,
  system versioning or a `WITHOUT OVERLAPS` key involves, or to a
  temporary, paged or system table, and every write of a database with
  triggers or assertions;
- writes whose changes take more than 256 MiB, or a quarter of the
  memory limit;
- quick writes, under `--engine-min-us` (50 by default), since handing a
  write over costs more than running it, and those under 2 ms from a
  connection that is alone (as reads);
- writes that fail on the copy: the server's engine runs them again, so
  the error is its own.

Sequences go too: a SERIAL or IDENTITY column's values and `nextval`'s.
The server's engine and the copies draw a sequence's next values from
one range they share, each in turn under one lock, so the values rise in
the order they are drawn, from every connection, as one sequence's do. A
connection's ids always rise, and one client's come out 1, 2, 3, as
without engine threads. The server's engine fills the range ahead, when
a copy finds a quarter of it or less left: 64 values first, then twice
the last part, up to 4,096. Each part advances the sequence and is
logged as its reservation, so after a crash the sequence skips values
rather than give any twice; a part never wraps, and a cycling sequence
starts over once its last part is spent. A statement that the copy
cannot finish (it ran out of values, or failed there) gives its values
back when no one drew after them, so running it again on the server's
engine leaves no gap; when its changes miss at the server's engine, its
values are lost, as a rolled-back transaction's are. `setval`, `ALTER
SEQUENCE` (by the sequence's name, or a serial column's
`table_column_seq`), `ALTER TABLE ... ALTER COLUMN ... RESTART`,
`TRUNCATE ... RESTART IDENTITY` and the rollback of any of them end the
range, and the next values follow the sequence's new state. `pg_sequences`,
and a sequence read as a table, give the last value handed out, as
without engine threads; at a clean stop the values a range did not hand
out go back, so the sequence goes on from the last one handed out.
`CURRVAL` after a write that a copy ran gives the value the copy drew.

`SHOW engine_writes` says whether writes go. `SHOW engine_writes_applied`
counts the writes whose changes the server's engine applied, and `SHOW
engine_writes_rerun` those it ran itself after their changes missed.
`SHOW engine_sequence_ranges` counts the times the server's engine filled
a sequence's range or handed one to a copy. Writes an engine thread ran
are not counted in `pg_stat_statements`, as its reads are not.

What this buys: a long write no longer holds up the others, and slow
writes from several clients run on several cores. Here, while one client
ran a 0.2-second `UPDATE` of 1,500 rows, each setting a correlated count
over 6,000 rows, another inserted rows one at a time. Without engine
threads its slowest insert waited 165 ms, for the whole `UPDATE`. With
two engine threads the slowest took 2.6 ms. pgbench on two cores (8 s a
run, scale 2), transactions per second:

| Workload | Clients | No engine threads | 2, reads only | 2, reads and writes |
| --- | ---: | ---: | ---: | ---: |
| `heavy`: an account set from an aggregate over 2,000 accounts | 1 | 3,602 | 3,681 | 3,274 |
| | 4 | 4,039 | 4,538 | 6,307 |
| | 16 | 5,769 | 4,945 | 7,652 |
| `update`: an account's balance by its key | 4 | 18,853 | 18,229 | 17,483 |
| | 16 | 28,274 | 26,160 | 25,603 |

Four clients' slow writes ran 1.56 times as fast as without engine
threads, and 16 clients' 1.33 times, with lower p99 latencies (1.38
against 1.78 ms, 3.84 against 4.06 ms). One client gains nothing: its
writes run one at a time, each handed over and back. Quick writes stay
on the server's engine under the default threshold. Each copy still
applies every commit, which costs a little: 0.93 to 0.97 times the rate
without engine threads. Sent to the copies anyway (`--engine-min-us
0`), they ran at 0.72 to 0.74 times, which is why they stay.

With sequences on the copies and a lone connection's statements kept
on the server's engine, a later run here (same machine and settings;
the rates vary by about a tenth from run to run):

| Workload | Clients | No engine threads | 2 engine threads |
| --- | ---: | ---: | ---: |
| `serial`: an aggregate over 2,000 accounts inserted into a table keyed by a bigserial column | 1 | 4,234 | 4,269 |
| | 4 | 5,293 | 7,322 |
| | 16 | 6,818 | 9,737 |
| `block`: the `heavy` write, a read of 5,000 accounts, `COMMIT` | 1 | 1,705 | 1,606 |
| | 4 | 1,890 | 2,201 |
| | 16 | 2,070 | 2,385 |
| `heavy` | 1 | 3,204 | 3,709 |
| | 4 | 3,548 | 6,041 |
| | 16 | 4,933 | 7,759 |

The inserts ran 1.38 and 1.43 times as fast with 4 and 16 clients, with
lower p99s (1.07 against 1.35 ms, 2.91 against 3.54 ms); one client's
ran as without engine threads. Blocks ran 1.16 and 1.15 times as fast;
one client's at 0.94 times, where they ran at 0.78 times before a lone
connection's statements stayed.

`tests/engine_writes.py` runs a corpus of writes, transaction blocks and
random workloads on a server with two engine threads and on one without,
over both protocols: every reply (rows, command tags, errors, the
transaction's state) and every table afterwards must be the same. The
corpus covers every column type, keys, unique and check constraints,
generated columns, upserts, `MERGE`, `UPDATE ... FROM`, partitions,
schemas and long strings; the blocks read their own writes, roll back,
fail, use savepoints, sequences and locking reads, and run read-only or
at REPEATABLE READ. A second corpus draws from serial, bigserial,
smallserial and identity columns and from rising, falling, cycling and
bounded sequences through `setval`, `ALTER SEQUENCE`, `TRUNCATE ...
RESTART IDENTITY` and their rollback: every id, `CURRVAL` and
`pg_sequences` must be the same too. It then checks that clients writing
the same rows at once keep every invariant (counters, transfers, keys
from several clients, and transfers in blocks under both schedulers, run
again after a deadlock or a lost validation) with the copies answering
as the primary, and that a write of a row another session's open
transaction holds waits for it. A cancelled write must change nothing,
short writes must not wait for a long one, a pipeline must read its own
writes, and writes must go on across schema changes. Clients drawing
from the same sequences at once must get every value once, each
client's rising; a statement of 5,000 values, more than a range holds,
must get consecutive ones. After a restart (and with `--engine-writes
off`) each sequence must go on from the last value handed out.

### The log's sync on its own thread

A round's commits share one sync of the log, and their replies wait for
it. That sync runs on a thread of its own (`--sync-thread on`, the
default; `off` syncs on the server's thread, which waits for the disk
meanwhile). While the disk syncs, the server goes on: it reads and runs
the next statements, collects the engine threads' answers, applies their
writes and sends the replies that need no sync. One sync is under way at
a time; the commits made meanwhile owe the next, which begins as soon as
the first ends.

What a reply waits for keeps the guarantee of a server without the
thread: no reply goes out before every commit it could have shown is on
disk. A statement that ran on the server's engine while a commit was not
yet synced, its own or another connection's, may have read it, so the
connection's replies wait for the sync that covers that commit. A read
that an engine thread's copy answered waits for no sync: the copies
receive only what a sync made durable. Replies still go out in order on
each connection. A sync that fails ends the server as before: every
reply waiting for a sync becomes a PANIC (58030), since those commits'
outcome is uncertain. `SHOW sync_thread` says whether the thread runs.

With each sync of the log made 2 ms slower (pgbench, 8 s a run, scale 2,
two cores), 16 clients of the `mixed` workload, 9 range reads to 1
update of a random account, ran 1.32 times as fast without engine
threads (2,234 against 1,693 transactions per second), and 1.12 times
with 4 clients. With two engine threads they ran at about the same rate
with the thread or without, both near twice the rate without engine
threads: the copies already answer the reads, and the two cores are
busy. pgbench's TPC-B-like transactions ran at the same rate either way
(370 to 400 per second): each of their statements runs on the server's
engine right after other connections' commits, which it may read, so it
waits for their sync. PostgreSQL hides a commit from other transactions
until it is on disk, so those need not wait; that is left to do.
`make bench-engine-threads BENCH_ARGS="--threads 0:nosync,0,2:nosync,2
--workloads mixed,tpcb --slow-sync-us 2000"` runs these.

`tests/sync_thread.py` runs the server under `tests/power_loss.c`, a
library that keeps what the server writes to its log in memory until a
sync of the log covers it, and makes each sync slow, so a `kill -9` loses
what no sync covered, as a power loss loses what a disk had not made
durable. Writers insert keys, alone and in transaction blocks, noting
each commit acknowledged; readers note every key a reply showed them;
the server is killed at a random moment and started again. Every
acknowledged key, and every key shown, must be there, with the thread
and without, with engine threads and without; a server that sent replies
before their sync loses some in every run. With slow syncs, the copies'
reads must not wait for them with the thread, and must without it. A sync
made to fail must answer the waiting commit with a PANIC and stop the
server, which then opens again.

### Commits that share a write of the log (write-behind)

The commits of a round's messages share one write of the log's last
page, as they share one sync (`--write-behind on`, the default; `off`
writes each commit's page as it commits). A commit adds its bytes to
the page in memory and goes on; once every connection's messages of the
round ran, the server writes the page and commits the log once for them
all, and only then do the round's replies go out. Anything else that
uses the store meanwhile (a checkpoint, a compaction, a base backup, a
replica's or a prepared transaction's segment, a sync) writes the page
first. So no reply ever tells of a commit before its write: a crash of
the process keeps every acknowledged commit, and under
`synchronous_commit` on the sync that follows the write keeps them through
a power loss, as without write-behind. A write that fails ends the
server as a failed sync does: every reply of the round becomes a PANIC
(58030), and the database opens again. `SHOW write_behind` says whether
it is on.

With 10 `redis-benchmark` clients here (`-n 40000`), SETs ran 1.89
times as fast with it under `appendfsync everysec` (68,729 against 36,265
a second, the medians of three runs) and 1.33 times under `always`
(33,168 against 24,906). `tests/write_behind.py` kills the server
(SIGKILL) while writers set Redis keys, push to lists and insert SQL
rows, noting each one acknowledged, under `always` and `everysec`, with
write-behind on and off; started again, the server must have every
acknowledged write. Ten writers' keys must all be there after a clean
restart too.

### Waits and lags

The server measures where its statements' time goes, and how far the
engine threads' copies run behind. Each of these SHOW names answers
`count=N mean_us=... p50_us=... p99_us=... max_us=...`, in microseconds
since the server started or since the last `pg_stat_reset()`; the
quantiles come from a histogram of four buckets to each power of two, so
they are within a quarter:

| SHOW | What it counts |
|---|---|
| `server_read_queue`, `server_write_queue` | A statement's queue: from its bytes' arrival until it ran, less its waits for other transactions. For TCP the arrival is the kernel's time, so the time its bytes spent in the socket while a round ran counts too. Reads begin with SELECT, WITH, VALUES, TABLE, SHOW, EXPLAIN or FETCH and commit nothing; the rest (writes, transaction control, DDL) count as writes |
| `server_read_run`, `server_write_run` | Its run on the server's engine |
| `server_lock_wait` | A statement's waits for another transaction: a row lock, or the database a transaction holds |
| `server_sync` | Each round's sync of the log |
| `server_sync_wait` | A commit, from its end until the round's sync: its reply waits that long |
| `engine_wait` | A read handed to the engine threads, until one ran it |
| `engine_catch_up` | The part of that wait until a copy had applied every commit the read must see |
| `engine_run` | Its run there, its reply written |
| `engine_reply` | Its reply, from done until the server's thread took it |
| `engine_copy_lag` | Each change record, from its sync until each copy applied it |
| `engine_apply` | The apply itself |

`SHOW engine_unsynced` counts the statements that would have gone to an
engine thread but stayed because a commit was waiting for its sync (the
copies did not have it yet). CQL's statements are not counted.

`make bench-server-profile` (`bench/server_profile.py`) runs pgbench's
TPC-B-like writes, range reads over 10,000 accounts, and both at once
(half the clients each), resets the counts before each run, and prints
each path with the share each part takes. Here (two cores shared with
pgbench, scale 2, 10 s a run):

| Run | Engine threads | tps | Where the time went |
|---|---:|---|---|
| Writes, 8 clients | 0 | 6,792 | A write statement: waits for others 55%, queue 34%, sync wait 7%, run 3% |
| Writes, 32 clients | 0 | 5,512 | Waits for others 91% |
| Reads, 8 clients | 0 | 1,701 | Queue 3.1 ms, run 0.57 ms |
| Reads, 8 clients | 2 | 2,165 | A read on an engine: wait for an engine 72%, run 25% |
| Reads, 32 clients | 2 | 1,836 | Wait for an engine 93% |
| Both, 8 clients | 0 | 1,432 reads, 181 writes | A write: queue 82%, behind the reads on the one thread |
| Both, 8 clients | 2 | 1,385 reads, 1,668 writes | A read: run 45% (1.2 ms), wait 25%; a copy's lag 1.2 ms, its apply 17 µs |

What dominates:

- Writes wait for each other. TPC-B updates one of `scale` branch rows
  in each transaction, so a write statement's time goes to row locks
  (55% of its mean at 8 clients, 91% at 32), then to its queue; the
  sync (60 to 80 µs here) and the run (5 µs) are small.
- Reads on the engine threads wait for a free one once the readers
  outnumber the threads (72% of their time at 8 clients, 93% at 32).
  More threads on more cores shorten that wait; the hand-over itself
  (the queue here and the reply) costs 0.1 to 0.3 ms.
- Under writes, a range read took 44 ms where it took 0.77 ms alone, and
  the mix read 50 times a second: each write ends the column mirror the
  read was answered from, and pgbench adds its primary keys with `ALTER
  TABLE` after loading, which then left the key a UNIQUE map without the
  key's range path. Such a key is now the table's own
  ([primary keys](sql.md#primary-keys-of-any-type-and-upserts-on-any-key)):
  under writes the range reads the 10,001 keys it names (1.2 ms), and
  alone the current mirror answers it (0.6 ms). The copies' records wait
  for the reads that run: a lag of 1.2 ms (25 ms before), of which the
  apply is 17 µs.
- Without engine threads, the reads run on the server's one thread, and
  the writes queue behind them (181 tps, 22 before).

`tests/server_profile.py` checks the counts over the protocol: one queue,
run and sync wait for each write, a row lock's wait, the engine reads'
waits and runs and each copy's applies, a read kept back by its commit's
sync, and `pg_stat_reset()`.

## Passwords (SCRAM-SHA-256), psql's `\d`, and pg_stat_statements

`dsadb --serve --auth scram-sha-256` asks every connection for its
password the way PostgreSQL 14 and later do by default, with SCRAM-SHA-256
(RFC 5802 and 7677): psql, libpq, psycopg, JDBC and the other drivers log
in unchanged, and the password never crosses the wire. `--auth password`
takes it in the clear (over a Unix socket or a trusted network), `md5`
asks for SCRAM as PostgreSQL's does, and `--auth-local METHOD` sets the
Unix socket apart (say `trust` there, passwords over TCP). Without
`--auth` the server trusts every connection, and says so when
it listens on an address other than the loopback.

Passwords belong to roles: `CREATE USER alice PASSWORD 'x'`, `CREATE ROLE
bob LOGIN PASSWORD 'y' VALID UNTIL '2027-01-01'`, `ALTER ROLE ... [NO]LOGIN`,
`ALTER USER CURRENT_USER PASSWORD 'z'`, MySQL's `IDENTIFIED BY 'x'`, and
`ALTER ROLE dsadb PASSWORD 'w'` for the database owner, the superuser.
What is kept is PostgreSQL's verifier (`SCRAM-SHA-256$4096:salt$key:key`),
never the password: a dump writes it as `ALTER ROLE ... PASSWORD
'SCRAM-SHA-256$...'`, and a verifier taken from PostgreSQL's pg_authid
logs in here with the same password (non-ASCII passwords are normalized
with SASLprep, as libpq does). A connection that logs in becomes its role:
its privileges apply (GRANT, REVOKE, row-level security), `SET SESSION
AUTHORIZATION` to another user needs the owner's login (42501), `RESET
SESSION AUTHORIZATION` comes back to the login, and a NOLOGIN role cannot
connect (28000). A wrong password, a role without one, a VALID UNTIL in
the past and a name that is no role all fail alike (28P01, `password
authentication failed`), and a connection that has not authenticated
within a minute is closed. With trust, a name that is a role runs as that
role and any other name as the owner. For encryption on the wire, see
[TLS](#tls-and-each-connections-temporary-tables).

psql's `\d` family works against the server: `\d`, `\dt[+]`, `\d table`
(columns, types, defaults, indexes, check and foreign-key constraints,
"Referenced by"), `\d+` with comments, `\di`, `\dv`, `\ds`, `\d sequence`,
`\dn[+]`, `\du`, `\l`, `\df`, `\dp`. Behind them is a `pg_catalog`
made from the database's own catalog when a query reads it: `pg_class`,
`pg_attribute`, `pg_type`, `pg_index`, `pg_constraint`, `pg_attrdef`,
`pg_proc`, `pg_roles` (`pg_authid` and `pg_shadow` for the owner only),
`pg_user`, `pg_auth_members`, `pg_description`, `pg_am`, `pg_collation`,
`pg_sequence`, `pg_enum`, `pg_indexes`, `pg_matviews`, `pg_sequences`
and the rest psql names, with stable oids; the functions over them
(`format_type`, `pg_get_indexdef`, `pg_get_constraintdef`,
`pg_get_expr`, `pg_get_viewdef`, `pg_get_function_arguments`,
`obj_description`, `col_description`, `pg_get_serial_sequence`,
`pg_size_pretty`, `pg_table_size`, `quote_ident`, ...); `'orders'::regclass`
and `oid::regclass`, `regtype`, `regnamespace`, `OPERATOR(pg_catalog.~)`,
`COLLATE pg_catalog.default`, a bare `pg_class` for `pg_catalog.pg_class`,
an array column compared with `'{...}'`, and functions in FROM (`FROM
generate_series(1, n) s` names its value `s` too).

`pg_relation_size(relation [, fork])`, `pg_table_size`, `pg_indexes_size`
and `pg_total_relation_size` take a relation's name or oid (42P01 for no
such relation) and answer the bytes PostgreSQL's pages would take: a
table's heap (tuple headers, NULL bitmaps, aligned cells, line pointers,
values over 2,000 bytes in its TOAST relation), its free space map once
it passes 4 pages, a B-tree for each index and key (90% full leaves,
INCLUDE columns in them, a metapage), 8 kB for a sequence and nothing
for a view. They are estimated from the rows, from an even sample of
10,000 of a larger table, and match PostgreSQL's for uncompressed rows;
PostgreSQL compresses long values and dedups an index's repeated keys,
which these sizes leave out, and its visibility map (made by VACUUM) is
0 here.

`pg_stat_statements` counts each statement an application prepares (the
server's simple queries by shape, so `WHERE id = 1` and `WHERE id = 2`
are one): `calls`, `rows`, `total_exec_time`, `min_exec_time`,
`max_exec_time`, `mean_exec_time`, `stddev_exec_time` (milliseconds),
`queryid`, `userid`; `pg_stat_statements_reset()` empties it. The
setting `track_statements` turns it on, as `dsadb --serve` does (an
embedded database keeps its memory to itself unless asked). A statement that fails is
not counted, nor are the engine's own.

## TLS, and each connection's temporary tables

```sh
dsadb --database ./data --serve --tls-cert server.crt --tls-key server.key [--require-tls]
psql "host=localhost sslmode=require"
```

The server answers an SSLRequest with S when it has a certificate and key
(PEM; a build with OpenSSL, `make TLS=1`, which it is wherever pkg-config
finds OpenSSL, and in the Nix flake) and goes on in TLS 1.2 or later;
`--require-tls` refuses TCP connections in the clear (28000), not the Unix
socket's. Writes and reads go through OpenSSL without blocking, in the
same loop as the rest; a connection that does not ask stays in the clear.

Each connection's temporary tables are its own, as PostgreSQL's: in
the namespace `pg_temp_<n>`, which unqualified names search first and
`pg_temp.name` names; two connections each have their own `t`, beside a
permanent `t` they hide, and the tables (with their sequences) go when
their connection does. Before, the server's connections shared one
namespace and kept them. A function made as `pg_temp.f` is the
connection's too, called as `pg_temp.f(...)`, as PostgreSQL calls its
temporary functions.

## Cassandra's drivers (`--cql-port`)

```sh
dsadb --database ./data --serve --cql-port 9042
```

`--cql-port` adds a listener for Cassandra's native protocol (v4) on the
same address. Cassandra's drivers connect there, and their statements
run as [CQL](cql.md) against the same tables, transactions, row locks and
synchronous standbys as the PostgreSQL connections. `--auth`, `--tls-cert`
and `--require-tls` apply to it too. See
[Cassandra's native protocol](cql.md#cassandras-native-protocol).

## MongoDB's drivers (`--mongo-port`)

```sh
dsadb --database ./data --serve --mongo-port 27017
```

`--mongo-port` adds a listener for MongoDB's wire protocol (OP_MSG, and
OP_QUERY for the first handshake) on the same address, where MongoDB's
drivers connect (`pymongo.MongoClient("localhost", 27017)`). A database
is a schema and a collection a [Document API](documents.md) table, so
documents share the tables, transactions, row locks and standbys of the
PostgreSQL connections. Logins are trust only (no SCRAM): with `--auth`
other than trust the listener refuses MongoDB's connections. See
[MongoDB's drivers](documents.md#mongodbs-drivers).

## Redis's clients (`--redis-port`)

```sh
dsadb --database ./data --serve --redis-port 6379 [--redis-appendfsync always|everysec|no]
```

`--redis-port` adds a listener for Redis's protocol (RESP2, and RESP3
after `HELLO 3`) on the same address, where redis-cli and Redis's clients
connect. Keys are rows of the schema `redis`'s tables, so they share the
transactions, row locks, log and standbys of the PostgreSQL connections;
`PUBLISH` and `NOTIFY` reach each other's subscribers. Logins are trust
only. `--redis-appendfsync everysec` (or `no`) answers a write before its
sync. See [Redis's protocol](redis.md).

## MDX over PostgreSQL's protocol

[MDX](mdx.md) queries of cubes are sent like SQL, in simple or extended
queries. An MDX result's columns are its axes' tuples, known once it
runs: a Describe of a portal runs the query then (its Execute sends the
rows already read), and a Describe of a prepared statement runs it once
to answer with its columns.

## Operations: pg_stat_activity, cancelling, terminating, statement logs

```sql
SELECT pid, usename, application_name, client_addr, state, wait_event_type, wait_event,
       now() - query_start AS running, query
FROM pg_stat_activity WHERE state <> 'idle';
SELECT pg_cancel_backend(42);        -- its waiting statement fails with 57014
SELECT pg_terminate_backend(42);     -- the connection ends, its transaction rolls back
SET log_min_duration_statement = 250;  -- log statements that take 250 ms or more
SET log_statement = 'ddl';             -- or mod, all, none
```

`pg_stat_activity` lists the server's connections with PostgreSQL's 22
columns. Each row has the connection's pid (`pg_backend_pid()`), the role it
runs as, `application_name`, the client's address and port (NULL and -1
over the Unix socket), and when it connected, began its transaction and
began its last query. Its state is `active`, `idle`, `idle in transaction`
or `idle in transaction (aborted)`. A statement that waits for a row or
advisory lock is `active` with wait event `Lock` / `tuple`,
`transactionid` or `advisory`; idle connections wait on `Client` /
`ClientRead`. Queries are cut to 1 KB at a character boundary. Embedded,
the view has the running session's row.

A cancel works as PostgreSQL's does. psql's Ctrl-C and drivers' `cancel()`
send a CancelRequest on a connection of their own, matched by pid and
secret key (read from `/dev/urandom`). The running statement stops
with 57014 `canceling statement due to user request`: every 16384 steps it
checks for a cancel and for new connections, which costs nothing
measurable. A statement waiting for a lock fails the same way, and inside
a block that block fails. A cancel that finds nothing running does
nothing. `pg_cancel_backend(pid)` cancels the same way from SQL;
`pg_terminate_backend(pid)` ends the connection with 57P01 and rolls back
its transaction, releasing its locks. Both answer false for a pid that
is no connection. As in PostgreSQL, the database owner may signal anyone.
Other roles may signal connections of roles they hold (or with
`pg_signal_backend`), never the owner's; otherwise the call fails with
42501.

`log_min_duration_statement` (milliseconds, -1 off, 0 everything) and
`log_statement` (`none`, `ddl`, `mod`, `all`, classed as PostgreSQL
classes them) are session settings. They can be set per connection,
in libpq's `options` (`-c log_statement=mod`) or for the server
(`--set`). Lines go to the server's standard error in PostgreSQL's
default format, so log analyzers read them:
`2025-06-01 10:41:55.253 UTC [7] LOG:  duration: 312.044 ms  statement: SELECT ...`.

## Building an index while others write (`CREATE INDEX CONCURRENTLY`)

```sql
CREATE INDEX CONCURRENTLY orders_customer ON orders (customer);
```

In the server, `CREATE INDEX CONCURRENTLY` builds the index between the
server's rounds, about a millisecond of it at a time, while the other
connections go on reading and writing; the connection that asked waits
(`pg_stat_activity` shows it `active`) and gets `CREATE INDEX` once the
index is published. The build links the table's rows in order, each as
it then is. Writes keep what the build has passed, as they keep any
index, and leave alone the rows it has yet to reach, so once it has
passed them all the index is the one a build would make then; publishing
it is one catalog change, which waits for open transactions as any
`CREATE INDEX` does. Until then no plan uses the index.

A plain `CREATE INDEX` builds at once and holds every other statement
back until it ends. Over a million rows here, the build of an index on
a TEXT column took about 250 ms; a writer meanwhile ran 43 rounds of an
insert, an update and a delete, about 1.7 ms a statement.

As in PostgreSQL, a transaction block refuses it (25001), and one table
builds one index at a time (55006 for another). A `TRUNCATE` or `VACUUM`
of the table starts the build over; an `ALTER TABLE` that changes its
columns fails it (55000). A cancel fails it with 57014 and a closed
connection drops it, leaving no index behind; so does a crash, after
which the index is there exactly when `CREATE INDEX` returned (never an
invalid index, as PostgreSQL leaves one). `UNIQUE`, expression and
vector indexes build at once, as does the statement embedded, where no
other connection writes. tests/online_index.py runs random writes and
transactions during builds and compares every key's rows through the
index with a scan's; and the refusals, cancels and `kill -9` at random
moments.

## VACUUM while others write

```sql
VACUUM;        -- the store compacts while the other connections commit
VACUUM FULL;   -- the ordinary compaction: they wait
```

In the server, `VACUUM` compacts the store
[in the background](live-storage.md#compact-in-the-background), as
`VACUUM (BACKGROUND)` does: a forked child writes the store's image while
the other connections go on committing, the server copies their commits
over to the new generation between its rounds and switches to it once
caught up, and the connection that asked waits (`pg_stat_activity` shows
it `active`) and gets `VACUUM` once the new generation is published. It
counts as a manual VACUUM in `pg_stat_user_tables`. A `VACUUM` that finds
a compaction running waits for that one, and two at once wait for one.
`VACUUM FULL` (or `VACUUM (FULL)`) compacts the ordinary way, holding every
other statement back until it ends, and packs the slots of deleted rows,
which the background compaction keeps in memory (up to as many as the
live rows; past that a `VACUUM` is the ordinary one too).

As any `VACUUM`, it waits for open transactions to end before it starts.
A schema change while it waits gives its compaction up, and the `VACUUM`
then compacts the ordinary way; a cancel fails it with 57014, the
compaction going on by itself. Where the store cannot compact in the
background (rows evicted to their file, a base backup being taken, a
change stream whose consumer does not follow), `VACUUM` is the ordinary
one. A crash at any step leaves the store as committed, in the old
generation or the new one.

Over a million rows here, half of them updated since the last compaction,
a `VACUUM` took 0.15 to 0.25 s while another connection committed 850 to
1,000 single-row updates, the slowest in 18 ms; `VACUUM FULL` took 0.25 s
and held the updates back for all of it. tests/vacuum_server.py runs
connections committing their own keys through VACUUMs, two VACUUMs at
once, one during a running compaction, a schema change and a cancel while
one waits, engine threads reading through the switch, and the server
stopped at each step of the compaction, every acknowledged commit there
when it starts again.

## Replication, hot standbys and point-in-time recovery

```sh
# A primary that archives every change and asks for passwords.
dsadb --database /srv/main --serve --archive /srv/archive --auth scram-sha-256 \
      --synchronous-standby-names 'FIRST 1 (east, west)'
# A replica: made from a base backup when its directory is missing, then streaming.
dsadb --database /srv/east --serve --port 5433 \
      --replica-of "host=main.lan user=dsadb password=secret application_name=east"
# A base backup, and a copy brought to a moment from the archive.
dsadb --base-backup /backups/monday --replica-of "host=main.lan user=dsadb password=secret"
cp -r /backups/monday /srv/restored
dsadb --database /srv/restored --recover-from /srv/archive --recovery-target-time '2025-06-01 10:41:55+00'
```

```sql
SELECT application_name, state, sync_state, replay_lag FROM pg_stat_replication;   -- on the primary
SELECT status, sender_host, latest_end_lsn FROM pg_stat_wal_receiver;              -- on a replica
SELECT pg_is_in_recovery(), pg_last_wal_replay_lsn(), pg_last_xact_replay_timestamp();
SELECT pg_wal_replay_pause(); SELECT pg_wal_replay_resume();                      -- on a replica
SELECT pg_promote();                                                               -- the replica becomes a primary
ALTER SYSTEM SET synchronous_standby_names = 'ANY 2 (east, west, south)';          -- at once, and kept
SET synchronous_commit = remote_write;      -- this session waits for the standbys' receipt only
```

A live store numbers its commits (the change stream: one record per
commit, sequence state or compaction, synced before it goes out), and
everything here is built on those records:

- **Archiving.** `--archive DIR` appends every record to files of 16 MiB
  in `DIR/<identity>/`, a directory per history, synced at most a second
  after a record, when full, and at `pg_switch_wal()`. A torn record at
  the end after a crash is cut off when archiving resumes. One server
  writes a history at a time (its directory's `.lock`). `pg_stat_archiver`
  shows the counts, the last file and any failure. An encrypted store's
  files are sealed under its key (see
  [encrypted stores](storage.md#encrypted-stores)); in Python,
  `db.archive(DIR)` archives and `db.recover(ARCHIVE, time=..., serial=...)`
  brings a backup forward (`key=` the archiving store's passphrase, for
  an archive it sealed; `--archive-key-file` on the command line).
- **Base backups.** `--base-backup DIR` copies a store's pages: over the
  network from a server (`--replica-of`, the `BASE_BACKUP` replication
  command) or from a local directory (`--database`). It also copies the
  store's identity and writes `backup_label`. A server answers queries
  while a backup runs; the copy is written through its own log in runs of
  1024 pages, and a half-restored directory refuses to open.
  `--incremental` refreshes an earlier backup in place with the pages
  written since (see above).
- **Point-in-time recovery.** `--recover-from ARCHIVE` applies the archive
  to a backup up to `--recovery-target-time`, up to
  `--recovery-target-serial`, or to the archive's end, with
  `--recovery-target-exclusive` to stop just before the target. With
  `--serve` it then serves; without, it exits. A recovery that stops
  short of the archive's end begins a new history: the database takes a
  new identity and archives beside the old one. It does the same as
  PostgreSQL's new timeline, without timeline following.
- **Replicas (hot standbys).** `--replica-of CONNINFO` (libpq's key=value
  form: host, port, user, password, dbname, application_name,
  connect_timeout) follows a primary over the PostgreSQL protocol: a
  `replication=dsadb` connection with trust, password or SCRAM
  authentication, and only the owner role `dsadb` may start one. A
  replica answers queries; writes, DDL, `nextval`, `FOR UPDATE`,
  `LISTEN` and `NOTIFY` fail with 25006, and temporary tables work.
  Changes are applied between its clients' transactions. A transaction
  that holds them back longer than `--max-standby-streaming-delay` (30 s;
  -1 waits forever) ends with 40001. A replica that falls behind catches
  up from the primary's memory (`--wal-keep-size`, 64 MiB) or from its
  archive; past both it must be made again. VACUUM on the primary
  compacts the replica at the same point. The primary's own compactions
  run [in the background](live-storage.md#compact-in-the-background),
  except while a base backup is taken: its connections go on committing
  while a forked child writes the image, and the change stream then
  carries the compaction's renumbering of the slots (a record `R`).
  Replicas apply it, keeping it in their own stores; `--archive` and the
  replication slots keep it with the other records; the engine threads'
  copies renumber their rows. A base backup that begins gives one that
  runs up. `pg_stat_replication` and
  `pg_stat_wal_receiver` have PostgreSQL's columns; a position is the end
  of the last serial it covers, as an LSN ((serial + 1) × 65536: serial 42
  shows as `0/2B0000`, see [logical replication](#two-phase-commit-parallel-scans-and-logical-replication)).
- **Synchronous replication.** `--synchronous-standby-names` (or
  `ALTER SYSTEM SET synchronous_standby_names`) takes PostgreSQL's forms:
  `FIRST n (a, b, ...)`, `ANY n (a, b, ...)`, `a, b` (FIRST 1), and `*`
  for any standby, matched against `application_name`. A commit's reply
  then waits for the standbys at the session's `synchronous_commit` level:
  - `remote_write`: they received it.
  - `on`: they hold it in their own log, synced, as PostgreSQL's
    walreceiver writes WAL before its replay. A transaction open on a
    standby holds back the applying, but not the commit.
  - `remote_apply`: they applied it, so a read on a synchronous standby
    right after the commit returns sees it.
  - `local` and `off`: no wait.
- **A standby's own log.** A replica keeps what it receives in
  `dsadb.received/`, beside its pages, as an archive's files. It writes
  them as they arrive and syncs them once per round, before it confirms
  them as flushed: `flush_lsn` in the primary's `pg_stat_replication`
  runs ahead of `replay_lsn` while the applying waits.
  - A replica that stops with records received and not applied applies
    them from its log when it starts again. A promotion applies them
    all, as does a replica's store started as a primary, which says so in
    its log.
  - The primary sends again from what was applied. What the replica holds
    already is passed over, and a record that differs (another history)
    replaces what was received from it on.
  - Applied files go, 16 MiB at a time, and the log goes with the
    promotion.
  Other sessions see a commit before the standbys confirm it, as in
  PostgreSQL. A cancel ends the wait with PostgreSQL's warning (the
  commit stands). Changing the list releases the waits that no longer
  apply. `sync_state` (`sync`, `potential`, `quorum`) and `sync_priority`
  show the choice. Over a local socket a synchronous commit took 0.44 ms.
- **Failover.** `pg_promote()` (the owner's) applies what the replica
  received, ignoring any delay or pause, then makes it a primary with a
  history of its own. It gets a new identity, and `dsadb.history` records
  the identity it left and at which serial; its timeline, as
  `IDENTIFY_SYSTEM` and `pg_stat_wal_receiver` report it, is one more
  per ancestor. The other replicas follow it:
  - Its cascaded replicas are disconnected at the promotion and take the
    new history when they reconnect.
  - A peer follows once pointed at it, by restart or by
    `ALTER SYSTEM SET primary_conninfo = 'host=... application_name=...'`,
    which reconnects at once. It catches up through the promoted
    server's memory or archive, reading the old history's directory up to
    the fork, then the new one's.
  - A replica that already has changes past the fork (from the old
    primary) is refused. `dsadb --rewind-from` cuts it back to the fork
    (see above), or it is made again.
  With `--archive`, the new history goes into its own directory. Replicas
  report `in_hot_standby` and `transaction_read_only`, at login and when
  promoted. So libpq's `host=a,b target_session_attrs=read-write` (or
  `standby`, `prefer-standby`) finds the primary by itself.
- **Cascading, delayed and paused replicas.** A replica serves base
  backups and streams to its own replicas, and `--archive` on a replica
  archives what it applies. `--recovery-min-apply-delay MS` keeps a replica
  behind by that much: a standby to recover from an accident. It holds up
  to 64 MiB of records in memory, and past that the primary holds the rest.
  `pg_wal_replay_pause()` stops applying until `pg_wal_replay_resume()`;
  `pg_get_wal_replay_pause_state()` and `pg_is_wal_replay_paused()` report
  it.
- **Timeouts.** A walsender whose replica has not answered for
  `--wal-sender-timeout` (60 s) ends, after asking for a reply halfway. A
  replica that hears nothing for `--wal-receiver-timeout` (60 s) connects
  again; connecting may take `connect_timeout` (10 s).
- **ALTER SYSTEM.** `ALTER SYSTEM SET name { TO | = } value | DEFAULT` and
  `ALTER SYSTEM RESET name | ALL` change the server's own settings at
  once: `synchronous_standby_names`, `wal_sender_timeout`,
  `wal_receiver_timeout`, `max_standby_streaming_delay`,
  `recovery_min_apply_delay`, `wal_keep_size`, and on a replica
  `primary_conninfo` (shown without its password; the file is the
  owner's alone). Times take `ms`, `s`,
  `min`, `h`, `d`; sizes take `kB`, `MB`, `GB` (bare: MB). Values are kept in
  `DIR/dsadb.auto.conf` for the next start, where the command line's own
  settings win. `SHOW` and `current_setting` read them, and `pg_reload_conf()`
  answers true. It is the owner's, outside transaction blocks (25001).

`pg_stat_activity` lists walsenders with `backend_type = 'walsender'`.
Capturing the stream costs nothing measurable: pgbench TPC-B and
select-only (one client, six interleaved rounds, alternating which goes
first) ran within noise of a build without it, at ratios 0.99 and 1.01. The protocol is
PostgreSQL's (`IDENTIFY_SYSTEM`, `BASE_BACKUP`, `START_REPLICATION SERIAL
n` or `X/Y`, CopyBoth, standby status updates), but the records are this
engine's. So `pg_basebackup` and PostgreSQL standbys cannot follow a dsadb
primary, and the replicas must be dsadb servers.

## Automatic failover

```sh
# Three members; each lists the others as it reaches them, and its own name.
M="--member east=host=east.lan --member west=host=west.lan --member south=host=south.lan"
dsadb --database /srv/db --serve --name east  $M                                   # leads first
dsadb --database /srv/db --serve --name west  $M --replica-of "host=east.lan user=dsadb"
dsadb --database /srv/db --serve --name south $M --replica-of "host=east.lan user=dsadb"
```

Members elect their primary themselves, as Raft does, over the
replication connections they already have: no outside tool such as
Patroni or etcd. `--member NAME=CONNINFO` lists each member of the
cluster (three or more), `--name` says which one this server is, and
`--failover-timeout MS` (3,000 by default) how long a replica waits
without hearing from its primary.

- **Terms.** Each primary leads a term, numbered; every member keeps the
  latest term it knows of, its vote in it and the leader it follows in
  `DIR/dsadb.term`, synced before it answers anyone.
- **The lease.** The primary asks every member for a reply eight times a
  timeout. While a majority (itself among them) has answered within half
  the timeout it takes writes. Without that it is fenced: statements that
  would write fail with 25006, and `transaction_read_only` is on, so
  libpq's `target_session_attrs=read-write` passes it over. A primary cut
  off from the others therefore takes no writes. A new primary is fenced
  until its majority answers. Its commits wait for a quorum of the other
  members (`synchronous_standby_names` is set to `ANY n` of them, n
  being a majority less one), so every commit it reports is held by a
  majority.
- **Elections.** A replica that has heard nothing from its primary for the
  timeout, plus up to half again at random, first asks the members
  whether one of them leads; if one does, it follows it. Otherwise it
  asks whether a majority would vote for it (a pre-vote that changes
  nothing, so that a member cut off from the others does not raise its
  term again and again). Then it stands for the next term. A member
  votes once per term, only for a history at least as recent as its own
  (the term that made it, then its serial). It does not vote while it
  still hears from its primary, and a primary never votes. With a
  majority the candidate applies what it received, is promoted, and
  tells the others, who follow it. Any majority holds every reported
  commit and votes only for a history that holds them, so no reported
  commit is lost.
- **A superseded primary.** A fenced primary asks the members once a
  timeout who leads. When another member leads a later term, it stops
  with exit status 3 (`DB_SERVE_SUPERSEDED`). Started again with the same
  command line (systemd's `Restart=always`, for one), it asks the members
  which one leads, cuts its store back to where that history left its
  own (as `--rewind-from` does), and follows it. A replica that learns it
  holds changes the leader's history does not stops the same way.
- **Starting.** A member started with no leader to follow and no
  `dsadb.term` leads term 1 (a new store is written once, so the others
  can copy it). A member that has been in the cluster before waits for an
  election instead.

Commits under `synchronous_commit = off` or `local` do not wait for the
quorum, and a failover can lose them, as in PostgreSQL. A leader keeps
writing until its lease lapses, half a timeout after it last heard from
a majority. A new leader can only be elected after a full timeout of
silence, so the two never take writes at once as long as the members'
clocks run at about the same rate.

`tests/failover.py` runs three members, each reaching the others through
links the test can cut. A writer inserts through whichever member leads
while seeded rounds of failures kill the leader or a replica (SIGKILL),
or cut one off for a while. A supervisor starts again any member that
stopped. Afterwards every member holds the same rows and no commit the
writer was told of is lost. No two members ever led the same term. A
cut-off leader refused writes once its lease had lapsed, and every store
passes its integrity check.

## Monitoring, rewinding an old primary, and incremental base backups

```sh
# After a failover: the old primary, with commits its replica never got, cut back to the fork.
dsadb --database /srv/main --rewind-from "host=east.lan user=dsadb password=secret"
dsadb --database /srv/main --serve --replica-of "host=east.lan user=dsadb application_name=main"
# A base backup brought up to date in place: only the pages written since travel.
dsadb --base-backup /backups/nightly --replica-of "host=main.lan user=dsadb" --incremental
```

```sql
GRANT pg_monitor TO exporter;           -- what postgres_exporter and pgwatch log in as
SELECT xact_commit, xact_rollback, deadlocks, temp_bytes, sessions_killed FROM pg_stat_database;
SELECT relname, seq_scan, idx_scan, n_live_tup, last_autovacuum, autovacuum_count FROM pg_stat_user_tables;
SELECT indexrelname, idx_scan, last_idx_scan FROM pg_stat_user_indexes;
SELECT wal_records, wal_bytes, wal_sync, wal_sync_time FROM pg_stat_wal;
SELECT pg_database_size(current_database()), pg_postmaster_start_time(), txid_current();
SELECT name, size FROM pg_ls_waldir();
SELECT pg_stat_reset(); SELECT pg_stat_reset_shared('wal');
```

**Monitoring.** The statistics views that monitoring tools read have
PostgreSQL 16's columns, and the engine keeps the counters behind them:

- `pg_stat_database`: commits and rollbacks (statements outside a
  transaction block count as one each), rows returned, fetched,
  inserted, updated and deleted, deadlocks, replica conflicts, temporary
  files and bytes (sorts and hashes that spill), and sessions with how
  they ended (killed, fatal, abandoned in a transaction). The session,
  active and idle-in-transaction times read 0 for now.
  `pg_stat_database_conflicts` counts a replica's cancelled queries as
  snapshot conflicts.
- `pg_stat_user_tables` (and `_all_`, `_sys_`): sequential and index
  scans, with the time of the last one, rows read, live and dead rows,
  changes since the last ANALYZE and inserts since the last VACUUM,
  manual and automatic VACUUM and ANALYZE with counts and times. A
  store's own compaction counts as autovacuum, a replica's too.
- `pg_stat_user_indexes` (and `_all_`): scans per index, the primary key's
  included, and rows fetched through it. `pg_statio_*` answer with the
  same counts, as hits (there is no buffer cache yet: every block read is
  a hit).
- `pg_stat_wal` (records, bytes, writes, syncs and their time) and
  `pg_stat_bgwriter` (checkpoints, their time and pages).
- `pg_replication_slots` and `pg_stat_user_functions` exist and are empty;
  `pg_prepared_xacts` lists two-phase commit's prepared transactions.
- Functions: `pg_database_size`, `pg_postmaster_start_time`,
  `pg_conf_load_time`, `txid_current`/`pg_current_xact_id` and their
  `_if_assigned` forms, `pg_stat_reset`, `pg_stat_reset_shared` (`bgwriter`,
  `checkpointer`, `wal`, `archiver`), `pg_stat_reset_single_table_counters`,
  and `pg_ls_waldir()` (the log files, for the owner and `pg_monitor`).

**Predefined roles.** PostgreSQL's fourteen: `pg_monitor` (holding
`pg_read_all_settings`, `pg_read_all_stats` and `pg_stat_scan_tables`),
`pg_read_all_data` and `pg_write_all_data` (SELECT, or INSERT, UPDATE
and DELETE, on every table, and USAGE on every schema),
`pg_signal_backend`, `pg_checkpoint`, `pg_database_owner` and the rest.
`pg_stat_activity` shows another role's query as `<insufficient
privilege>` unless the viewer is the owner, a member of that role or
holds `pg_read_all_stats`. Names beginning `pg_` are reserved, and the
predefined roles cannot be dropped (42939). The queries postgres_exporter
runs by default all answer; the server tests run them as a `pg_monitor`
member. The counters cost little: pgbench and the embedded benchmark ran
within their rounds' spread with them.

**Rewinding an old primary** (`pg_rewind`'s job). After a replica is
promoted, the old primary usually holds commits the replica never
received, so it cannot follow it. `dsadb --database DIR --rewind-from
CONNINFO`, with the old primary stopped, asks the new primary for its
identity and history (`IDENTIFY_SYSTEM`) and finds where that history
left this store's (`dsadb.history`). It replays the store up to that
serial, cuts the log at the end of that commit (the page holding it
rewritten shorter, the pages after it dropped, one sync), and takes the
new primary's identity and history. Started with `--replica-of`, it then
streams. The commits past the fork are gone from the store; they remain
in the old history's archive, if it had one. A store already on that
history, or behind the fork, only takes the history; a second run finds
nothing to do. Unlike `pg_rewind`, it needs no `wal_log_hints` and copies
nothing, because the store is itself the log. But a store compacted
after the fork (VACUUM, or its own compaction) no longer holds the
commits before it separately. It is refused with that reason, as is a
store of an unrelated history, and must be made again from a base
backup. A replica turned away for having changes past the fork says
so and names `--rewind-from`.

**Incremental base backups.** A live store only grows at its end between
compactions. A store that a base backup is taken from or written into
gets an instance name (`dsadb.instance`), renewed whenever its pages are
rewritten in any other way: a compaction, a rewind, a base backup copied
or refreshed into it. `backup_label` records
the source's instance and the backup's own (`source`, `store`), and the
first page the last refresh copied (`first`). With `--incremental`,
`--base-backup` refreshes a directory that holds a base backup. When
neither instance has changed, and page 0 and the last page kept are
alike on both, only the pages from the label's last page on are copied;
then the copy is cut to the source's length and synced. Over the
network the client sends `BASE_BACKUP INCREMENTAL instance page check
kept` (the two pages' checksums) and the server, which compares, answers
with the first page it sends. Otherwise every page is
copied, as is a directory with no backup yet. In the tests, a 155-page
backup was refreshed by copying 1 page. A backup that was started and
changed on its own is brought back to its source. An interrupted refresh
leaves the directory marked (`dsadb.restoring`) under a new instance,
so the next run copies everything. PostgreSQL 17 instead writes each
incremental backup to a new directory, to be combined with
`pg_combinebackup`. Here the backup is updated in place, so keep a copy
(`cp -r`) to hold an older one for point-in-time recovery.

**Smaller things.**
- In the server's sessions, `LIKE` and `ILIKE` without `ESCAPE` take a
  backslash as their escape, as PostgreSQL's do, so `'a\_%'` matches a
  literal underscore. `ESCAPE ''` turns escaping off, and a pattern that
  ends in the escape fails with 22025. Django's and Rails' escaped
  `contains` and `startswith` patterns rely on this. Embedded use keeps
  the standard's rule, with no default escape (`db_session_set_like_backslash`
  chooses per session). Index ranges, the fast filters and parameters
  all follow the session's rule.
- A `TIMESTAMP WITH TIME ZONE` compared with, or subtracted from, a
  `TIMESTAMP` or `DATE` reads the zoneless value in the session's time
  zone, as PostgreSQL does (`now() - pg_postmaster_start_time()`). Date-only
  literals take a zone: `'1970-01-01Z'`, `'1970-01-01+02'`,
  `'1970-01-01 Europe/Rome'`.
- Two-phase commit with `max_prepared_transactions` 0, the default,
  answers as PostgreSQL's does: `PREPARE TRANSACTION` fails with 55000,
  and `COMMIT PREPARED` and `ROLLBACK PREPARED` find no such transaction
  (42704). See [below](#two-phase-commit-parallel-scans-and-logical-replication).

## Two-phase commit, parallel scans and logical replication

```sh
dsadb --database /srv/main --serve --max-prepared-transactions 64     # two-phase commit on
```

```sql
BEGIN; UPDATE accounts SET balance = balance - 30 WHERE id = 1;
PREPARE TRANSACTION 'transfer-42';            -- durable now; the session is free
COMMIT PREPARED 'transfer-42';                -- from any session of its owner, after a restart too
SELECT gid, prepared, owner FROM pg_prepared_xacts;

SET max_parallel_workers_per_gather = 4;      -- worker threads decide a large table's WHERE
SELECT count(*) FROM events WHERE payload LIKE '%timeout%';

CREATE PUBLICATION shop FOR TABLE orders, items;                     -- on one server
CREATE SUBSCRIPTION shop_copy CONNECTION 'host=main.lan user=dsadb' PUBLICATION shop;   -- on another
SELECT pubname, tablename FROM pg_publication_tables;
```

**Two-phase commit.** `PREPARE TRANSACTION 'gid'` first checks the
transaction as `COMMIT` would: deferred constraints, assertions,
serializable validation, and a REPEATABLE READ snapshot's rebase. Other
transactions that wrote its rows lose, as at a commit. It then keeps the
commit's segment in `dsadb.prepared/`, synced before the statement
returns. The transaction leaves the session, which is free for the next
one. Only the file keeps the segment: memory holds a prepared
transaction's name, owner and held tables, so prepared transactions
larger together than the memory budget wait on disk. `COMMIT PREPARED`
reads the segment back and checks its CRC; a restart reads the files'
headers and checks their CRCs without holding the segments.
- Until it ends, the tables it wrote and their foreign-key neighbours
  take no other change: a write fails at once with 55P03, and VACUUM and
  compaction wait. PostgreSQL holds row locks and makes writers wait, so
  a client here retries instead.
- `COMMIT PREPARED 'gid'` applies the segment as a replica applies one.
  It appends the segment with a marker record naming the prepared file,
  syncs, and only then removes the file. A store opened after a crash in
  between finds the marker and drops the file.
- `ROLLBACK PREPARED` removes the file first.
- Prepared transactions survive restarts and are listed in
  `pg_prepared_xacts`. Only their owner or the superuser may end them
  (42501).
- It is off by default, as in PostgreSQL. `--max-prepared-transactions N`
  turns it on (`db_set_max_prepared_transactions` embedded), and SHOW
  reports the limit; SET refuses it (55P02).
- PostgreSQL's errors: a gid in use (42710), an unknown one (42704),
  inside a transaction block (25001), the limit reached (53400). A
  transaction that changed the schema, roles or privileges, used
  temporary tables, or sent NOTIFY cannot be prepared (0A000).
- psycopg's two-phase API (`tpc_begin`, `tpc_prepare`, `tpc_recover`,
  `tpc_commit`, `tpc_rollback`) works, recovery after a restart included.
- Unlike PostgreSQL, a prepared transaction reaches replicas only once
  committed, and row locks it took with FOR UPDATE end at PREPARE.

**Parallel scans.** Before a scan of a large resident table reads its
rows, worker threads decide its WHERE for every row. Each thread takes a
share of the slots, and the statement's own thread works too. The scan
then reads the marks in slot order, so rows come out, and aggregates add
up, exactly as with one thread.
- Workers run only the fast filters' pure part: comparisons, ranges, NULL
  tests, LIKE shapes, IN lists and INTEGER arithmetic over the row,
  literals and parameters. A row they cannot decide is left to the
  statement's thread. Predicates with subqueries, outer references or
  variables stay serial.
- A leading INTEGER comparison that decides the whole WHERE keeps its
  single-thread skip, which is faster.
- It covers SELECT scans, COUNT(*), the INTEGER aggregates and grouped
  aggregates; joins, UPDATE, DELETE and EXPLAIN ANALYZE scan as before.
- Settings: `max_parallel_workers_per_gather` (2, as PostgreSQL; 0 turns
  it off; never more than the processors less one) and
  `min_parallel_rows` (100,000).
- On this two-core machine, over two million rows: a `LIKE '%99%'` count
  went from 66 to 25 ms, `v + g > 99000` from 71 to 33 ms, and a filtered
  COUNT/MIN/MAX from 23 to 14 ms.

**Logical replication** between dsadb servers, both writable.
- `CREATE PUBLICATION name [FOR TABLE a, b | FOR ALL TABLES]`, `ALTER
  PUBLICATION name ADD | DROP | SET TABLE ...` and `DROP PUBLICATION [IF
  EXISTS]`.
- `CREATE SUBSCRIPTION name CONNECTION 'conninfo' PUBLICATION pub [WITH
  (copy_data = false, enabled = false)]`, `ALTER SUBSCRIPTION name ENABLE
  | DISABLE | CONNECTION '...'` and `DROP SUBSCRIPTION [IF EXISTS]`.
- They are the owner's. Views: `pg_publication`,
  `pg_publication_tables`, `pg_subscription`.

How it works:
- While a publication exists, each commit's segment starts with its row
  changes in logical form: table, column names, and values as text, with
  UPDATE's and DELETE's rows before the change. Opening a store passes
  over that record.
- A walsender asked for `START_REPLICATION LOGICAL pub SERIAL n` sends
  each streamed or archived commit's changes to the publication's
  tables. Serial 0 starts with a copy of those tables.
- The server follows each enabled subscription over a connection and
  session of its own. It applies each record in one transaction together
  with the serial reached, so a restart resumes without applying
  anything twice.
- Rows are matched by the subscriber's primary key, when the publisher
  sends that column, else by all columns. Columns are matched by name, so
  the subscriber may order them differently or add its own, which take
  their defaults. Values are read as the subscriber's columns' types.
- An error, such as a missing table, stops the stream; it is logged and
  retried every five seconds. The subscriber stays writable throughout.

As in PostgreSQL, DDL is not replicated. Unlike it, between dsadb
servers the protocol is this engine's own, triggers fire on applied
changes, and the first copy goes as one record (at most 64 MiB). A dsadb
subscriber that falls behind across a publisher's restart needs the
publisher's `--archive`. PostgreSQL's subscribers use `pgoutput` and a
replication slot (below).

**PostgreSQL's subscribers: replication slots and pgoutput.** A
PostgreSQL server (14 or later) subscribes to a dsadb publication with
its own `CREATE SUBSCRIPTION`. So do the tools that read `pgoutput`, such
as Debezium and `pg_recvlogical`.

```sql
-- On PostgreSQL, its tables made first (DDL is not replicated):
CREATE SUBSCRIPTION from_dsadb CONNECTION 'host=dsadb.lan port=5433 user=dsadb dbname=dsadb' PUBLICATION shop;
-- On dsadb:
SELECT slot_name, active, confirmed_flush_lsn, wal_status FROM pg_replication_slots;
```

Debezium's PostgreSQL connector (3.7, `plugin.name=pgoutput`) follows a
dsadb publication: its initial snapshot, the inserts, updates and
deletes as they stream (with a delete's key, or the whole old rows under
`REPLICA IDENTITY FULL`), and a restart that resumes from its stored
offset with what was written meanwhile. Give it the server's
database name, `database.dbname=dsadb`, and a publication of its own
(`publication.autocreate.mode=disabled`). Its snapshot reads the tables
as of the slot's creation (the slot exports that moment and `SET
TRANSACTION SNAPSHOT` imports it). This separates the initial rows
from later changes. A restart can redeliver a batch whose sink writes
preceded the offset flush. `tests/debezium.py` runs it through its embedded
engine (`pip install pydbzengine`, which bundles its jars, and Java).

`make test-debezium-resume` interrupts the connector on each side of a
sink write, resumes from its actual offset file and checks the full
mutation history, unpublished table, and final rows against the server.
It needs Java, JPype, pydbzengine and psycopg. The test numbers each
revision of the same key. Consumers need an idempotent sink or their
own durable event identity. The key alone cannot distinguish revisions;
a change's position can, as every change has one of its own.

- Its replication commands: `CREATE_REPLICATION_SLOT name [TEMPORARY]
  LOGICAL pgoutput [EXPORT_SNAPSHOT | NOEXPORT_SNAPSHOT | USE_SNAPSHOT]`
  (or PostgreSQL 15's option list; the export, the default, is held
  until the connection's next command),
  `DROP_REPLICATION_SLOT name` and `START_REPLICATION SLOT name LOGICAL
  X/Y (proto_version '1'..'4', publication_names '...')`.
- A slot keeps the serial its consumer has confirmed, which is the flush
  position of its status updates. It is written at most every ten
  seconds and when the stream ends. A consumer resumes after the
  confirmed commit. An interior position can replay that commit. A temporary slot lasts as long as its
  connection.
- `pg_replication_slots` lists the slots. A slot being streamed shows as
  active, with its walsender's pid.
- The messages are pgoutput's, in text: Begin, a Relation for each table
  a commit changes, Insert, Update, Delete, Truncate and Commit. Commits
  that change none of the publication's tables are not sent.
- Positions are LSNs as PostgreSQL's are: each message has its own. The
  commit of serial S spans the LSNs past S × 65536 up to (S + 1) × 65536:
  its messages take S × 65536 + 1, + 2 and so on in order, its Commit
  message carries the place after them as the commit's LSN and (S + 1) ×
  65536 as its end, and is sent at that end, as PostgreSQL sends it. A
  commit of more messages than one span's 65,535 places takes as many
  spans as it needs: the serials before its own are empty segments
  written with it, and its messages count on from the first of their
  spans, so each still has a place of its own and they keep their order
  (`tests/pgoutput.py` streams a commit and a prepared transaction of
  70,000 changes each, which take two spans, and of 140,000, which take
  three, confirms inside the spans and at the end, and restarts). A
  commit written by an earlier build keeps the positions it
  had, its changes past place 65,535 sharing that last one; a store with
  a commit of more spans than one needs this build or a later one to
  open. Begin carries the commit's LSN. `pg_current_wal_lsn()`, a slot's `confirmed_flush_lsn`
  and `restart_lsn`, `IDENTIFY_SYSTEM`'s position and
  `pg_stat_replication`'s show the end of the last commit they cover.
- A consumer confirms a commit with its end (as PostgreSQL's subscriber
  does); a flush position inside a commit's span confirms the commits
  before it, and `START_REPLICATION` from inside one sends that commit
  again. A tool that stops at an LSN, such as `pg_recvlogical --endpos`
  with what `pg_current_wal_lsn()` gave after a commit, stops after that
  commit.
- `ALTER TABLE t REPLICA IDENTITY {DEFAULT | FULL | NOTHING | USING INDEX
  name}` decides what an update or delete sends of the old row, as in
  PostgreSQL:
  - DEFAULT sends the primary key ('K'), on a delete, and on an update
    only when the update changes the key.
  - FULL sends the whole old row ('O').
  - USING INDEX sends the columns of a unique index whose columns are NOT
    NULL. The index is checked with PostgreSQL's errors: unknown,
    nullable, not unique, partial or on an expression.
  - NOTHING sends none, and a published table refuses updates and
    deletes (55000), as PostgreSQL does.
  - A table without a primary key under DEFAULT sends its whole old row,
    where PostgreSQL would refuse to publish the change.
- The setting shows in `pg_class.relreplident`,
  `pg_index.indisreplident` and `pg_get_replica_identity_index`. It
  follows a table's RENAME, and an index that is dropped leaves NOTHING.
  Dumps write it back, and PostgreSQL's `pg_dump` reads it as its own.
- A change is decoded when it is sent, normally right after its commit:
  its table's columns and replica identity are read as they are then.
- Values are in PostgreSQL's text: booleans as t and f, bytea as `\x` hex,
  arrays, its interval style, and zones as +HH.
- A replication connection reports server_version 14. PostgreSQL 15 and
  16 subscribers then ask for no column lists and no row filters, and
  none are sent.
- `USE_SNAPSHOT` in a `BEGIN READ ONLY ISOLATION LEVEL REPEATABLE READ`
  block makes the block's snapshot the slot's point. `COPY ... TO STDOUT`
  then reads each table as of the slot, and the stream carries every
  commit after it. PostgreSQL's table synchronization works this way.
- Not sent: the binary format (refused with 0A000), large transactions
  streamed while in progress, two-phase decoding, origins and logical
  decoding messages. Exported snapshot names are not kept.

**The history kept for slots.** While a slot exists, the store keeps the
records its slots have not confirmed in `dsadb.slots/`, beside its
pages. They are files as an archive's, appended as the log is synced. A
consumer that is behind the server's memory reads them: after a restart,
after writes made while the server was down, or after a compaction. Each
commit costs a write to them, not a sync.
- The store itself holds every segment since its last compaction.
  Opening it writes again whatever a crash (kill -9, power loss) took
  from the end of the files.
- A compaction syncs the files before it rewrites the segments.
- Files whose records every slot has confirmed are removed, 16 MiB at a
  time. The last slot's drop removes the directory.
- As in PostgreSQL, a slot that never comes back keeps its history
  growing until it is dropped. `wal_status` says `lost` when the history
  it needs is gone.
- Only a store that one process holds keeps this history: the server's,
  or an embedded resident open. A paged writer's commits are written to
  it at the next resident open.
- Embedded, the calls are `db_slot_create`, `db_slot_drop`,
  `db_slot_confirm`, `db_slots`, `db_slot_history_read` and
  `db_logical_pgoutput`.

Where they are not used, these paths cost nothing measurable.
