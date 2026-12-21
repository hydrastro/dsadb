# Transactions and concurrency

Isolation levels, schedulers, deadlock policies and locks.

**On this page:** [Transactional schema changes and catalog queries](#transactional-schema-changes-and-catalog-queries) · [Transactions side by side: READ COMMITTED](#transactions-side-by-side-read-committed) · [Choose your scheduler: pessimistic, optimistic or adaptive](#choose-your-scheduler-pessimistic-optimistic-or-adaptive) · [REPEATABLE READ beside other sessions: snapshot isolation](#repeatable-read-beside-other-sessions-snapshot-isolation) · [SERIALIZABLE beside other sessions: serializable snapshot isolation](#serializable-beside-other-sessions-serializable-snapshot-isolation) · [Row locks and advisory locks](#row-locks-and-advisory-locks)

## Transactional schema changes and catalog queries

Run `nix run . < examples/catalog.sql` for a schema change, a rolled-back
truncate and a catalog query that joins column and primary-key metadata.

- `ALTER TABLE jobs RENAME TO tasks` and `ALTER TABLE tasks RENAME COLUMN label TO status`
  update the catalog. Stored rows, stable IDs and primary-key indexes survive.
- `DROP TABLE [IF EXISTS] name` releases the table at commit. A savepoint or
  transaction rollback can restore it, even if its name was reused.
- `TRUNCATE [TABLE] name [CONTINUE IDENTITY | RESTART IDENTITY]` swaps out the
  row slots and primary-key map. The default continues the current ID sequence.
  An explicit restart allows the next inserted row to receive ID 1. Undo
  restores the complete previous contents and sequence.
- Query `information_schema.tables`, `columns`, `table_constraints` and
  `key_column_usage` by their schema-qualified names. The views report user
  tables in the `public` schema. The two constraint views describe declared
  primary keys. Column metadata includes the declared type, size/precision,
  nullability and default as SQL text. The SQL catalog name is `dsadb`.
  Each execution sees the current transaction's schema. Filters, joins, grouping,
  ordering, TABLE queries and INSERT SELECT use the regular executor.

The three schema edits and both truncate modes participate in transactions,
savepoints, WAL replay, checkpoint and VACUUM. Prepared data statements bind
to the original table and column slots through a rename. Their output labels
remain those seen at prepare. Executing a plan for a dropped table returns
DB_STATE, including after a new table takes the same name. A rollback that
reattaches the original table makes that plan usable again.

## Transactions side by side: READ COMMITTED

Sessions (`db_session_new`, `db_session_use`, and every connection of
`dsadb --serve`) run their transactions side by side. While another
session runs, an open transaction is parked: its changes leave the tables
(its inserted rows' slots stay as holes, keeping their row ids) and wait
in its session, so the others read the committed rows, and its changes
come back, in order, when its session runs again. A statement therefore
sees what was committed when it began, and its own transaction's
changes: PostgreSQL's default, READ COMMITTED.

What a parked transaction wrote stays its own until it ends. A statement
that would update or delete a row it updated or deleted, or add a key
one of the rows it wrote holds (a primary key or UNIQUE key, any version
it wrote), is undone and fails with DB_BUSY, SQLSTATE 55P03, and
`db_lock_holder` names the session to wait for; the server waits and
runs the statement again after that transaction's COMMIT or ROLLBACK, as
PostgreSQL's row locks do. Two transactions waiting for each other: the
second to ask fails with 40P01 (deadlock detected) and the other goes on.
A statement outside a transaction that writes beside parked ones runs in
a transaction of its own, so it can be checked and undone.

Some transactions keep the database until they end, the other sessions
waiting (`db_session_use` fails with DB_BUSY): a SERIALIZABLE one under
`serializable_isolation = exclusive`; one that changed the schema, ran
`LOCK TABLE`, or wrote a table that WITHOUT OVERLAPS keys or temporal
foreign keys involve; one of more than 1,024 rows; one with an open
cursor; any in a database with assertions. Foreign keys do not keep it:
[they hold between transactions](#foreign-keys-between-transactions) as
PostgreSQL's row locks make them hold.
While transactions are parked, statements that change the schema wait
for them. A transaction whose changes could not come back (a key taken
meanwhile, which the holds prevent) is doomed: its statements fail with
40001 until ROLLBACK. REPEATABLE READ runs beside them too ([snapshot
isolation](#repeatable-read-beside-other-sessions-snapshot-isolation)),
and so does SERIALIZABLE ([serializable snapshot
isolation](#serializable-beside-other-sessions-serializable-snapshot-isolation)).
That is the default scheduler; `concurrency_control`
chooses an optimistic or adaptive one, and `deadlock_policy` what a
statement that meets a lock does ([schedulers](#choose-your-scheduler-pessimistic-optimistic-or-adaptive)).

The live store logs commits that overlapped: a transaction that commits
while another, begun earlier, still holds slots before its own logs them
as holes, which the other's commit fills; replay gives back the same rows
in the same slot order (`tests/concurrency.py` checks every statement
against a model of the committed rows and each session's changes, and
the slot order after reopening). pgbench's TPC-B with four clients went
from 2,658 to 4,338 transactions per second against PostgreSQL's 3,338
(see [the server](server.md#a-server-postgresqls-protocol-dsadb---serve)).

### Foreign keys between transactions

A transaction that writes tables foreign keys involve parks like any
other, and its keys hold the way PostgreSQL's locks make them hold:

| One transaction, still open | Another, meanwhile | |
|---|---|---|
| inserts or updates a child of parent 7 | deletes parent 7, or changes its key | waits |
| | updates parent 7 without changing a key | goes on |
| deletes parent 7, or changes its key | inserts a child of 7 | waits |
| updates parent 7 without changing a key | inserts a child of 7 | goes on |
| deletes the last child of 7 | deletes parent 7 (NO ACTION, RESTRICT) | waits, then goes on |
| updates a child of 7 (any column) | deletes parent 7 with ON DELETE CASCADE | waits |
| inserts a child of 7 (DEFERRABLE INITIALLY DEFERRED) | deletes parent 7 | goes on; the first one's COMMIT fails |

A row's check of its parent locks the parent FOR KEY SHARE. Under the
pessimistic scheduler the lock lasts until the transaction ends, so
deleting the parent or changing its key waits for it. A check that meets
a parent another open transaction deleted, or gave a new key, waits for
that transaction; one that only updated other columns holds the row FOR
NO KEY UPDATE, which a check does not wait for. A key is the primary key
or any UNIQUE key, compared row by row, so `UPDATE p SET id = id` keeps
it, as PostgreSQL's does. Removing a parent waits for a referencing row
another transaction is deleting before it reports a violation. The rows a
statement wrote are locked before its foreign keys are checked, so a
parent's deletion that meets a lock waits whatever its check would have
said. Deferred keys are checked at COMMIT, which waits the same way; a
COMMIT whose wait gives up (a deadlock or `lock_timeout`) rolls back.
`SET CONSTRAINTS` belongs to its transaction: another session keeps its
own modes, and `ROLLBACK TO SAVEPOINT` takes back what was set after the
savepoint.

Under the optimistic scheduler no lock is kept: whoever commits first
wins. A transaction that comes back after others committed checks its
immediate foreign keys again, and if one no longer holds it is doomed
(40001). A row it wrote is still held FOR UPDATE, so a check that meets
it waits, as under the other schedulers.

`tests/fk_concurrency.py` runs these cases, then random rounds under each
scheduler: sessions insert, update and delete parents and children of
every action in transactions with savepoints. Committed rows never orphan
a child, and the pessimistic scheduler never dooms a transaction. With
PostgreSQL at hand, random sessions run the same statements on both
servers under `lock_timeout`, and each statement's outcome (row count or
SQLSTATE) and the final rows must match. pgbench running a transaction
that inserts an order and three items and updates the customer (foreign
keys from items to orders to customers) here:

| Clients | Before (the writer kept the database) | Now | PostgreSQL |
|---|---|---|---|
| 1 | 3,863 tps | 3,835 tps | 2,856 tps |
| 4 | 4,499 tps | 6,727 tps | 7,710 tps |
| 8 | 4,531 tps (1.77 ms) | 7,978 tps (1.00 ms) | 7,523 tps (1.06 ms) |

## Choose your scheduler: pessimistic, optimistic or adaptive

Transactions side by side ([below](#transactions-side-by-side-read-committed))
keep the rows they wrote while other sessions run. How they keep them is
a choice, per session, with `concurrency_control`:

```sql
SET concurrency_control = pessimistic;                    -- the default
SET concurrency_control = optimistic;
SET concurrency_control = 'adaptive(hot=2, window=16)';
SET deadlock_policy = wound_wait;      -- detect (default), no_wait, wait_die, wound_wait
SELECT * FROM dsadb_structures WHERE family IN ('scheduler', 'deadlock');
```

- `pessimistic`: a parked transaction locks every row it updated or
  deleted and holds the keys of every row it wrote; another session's
  statement that writes one of them waits until it ends (strict
  two-phase locking of writes, PostgreSQL's READ COMMITTED behaviour, no
  serialization failures).
- `optimistic`: no locks and no key holds. Two transactions may write the
  same row; whoever commits first wins, and its commit dooms the parked
  transactions that wrote one of its rows: their next statement fails
  with 40001, as a SERIALIZABLE transaction's would (validation done
  forward at commit, after Kung and Robinson). A transaction coming back
  checks that each row it wrote is still the version it replaced and
  locked by no one, and that its keys are free.
- `adaptive`: locks only the rows that met `hot` conflicts (2) within the
  last `window` × 256 commits (16: 4,096), optimistic on the others: the
  rows' heat is a count-min sketch from DSA, halved every window, so a row
  turns pessimistic while it is contended and optimistic once it cools
  (Wang and Kimura's mostly optimistic concurrency control, VLDB 2016).

Locks are honoured whatever the scheduler: a statement never writes a row
another transaction locked, so sessions can mix schedulers, and a lock
holder is never doomed by an optimistic writer (the writer loses).

What a waiting statement does is `deadlock_policy`'s: `detect` waits and
fails the transaction whose wait closes a cycle (40P01); `no_wait` fails
at once (55P03, as `FOR UPDATE NOWAIT` for every row); `wait_die` and
`wound_wait` order transactions by age (Rosenkrantz, Stearns and Lewis),
so no cycle can form: under `wait_die` an older transaction waits for a
younger one and a younger one fails (40P01); under `wound_wait` an older
one dooms the younger holder (its next statement fails with 40001) and
goes on at once, while a younger one waits.

Which is best depends on the conflicts. Optimistic wins when they are
rare: no lock is taken, kept or checked. Four sessions inserting 50 rows a
statement into a table with a primary key and a UNIQUE key, each parking
200 rows: optimistic ran 13,491 statements a second, adaptive 11,327,
pessimistic 8,639 (its key holds are looked up by hash, not compared with
every written row). Pessimistic wins
on hot rows, where an optimistic transaction keeps losing: pgbench's TPC-B
updates its one branch row in every transaction, and with 4 / 16 clients
optimistic ran 3,006 / 1,418 transactions a second (with `--max-tries` to
retry) against pessimistic's 5,821 / 4,624; adaptive learns that row and
locks it, and ran 5,603 / 4,707, while on simple updates (`-N`, no hot
row) the three stayed within the runs' spread (7,677 to 8,352 with 4
clients). Pessimistic stays the default:
with it a READ COMMITTED transaction never fails for a concurrent update,
as PostgreSQL's does not, and applications that do not retry 40001 keep
working. Adaptive is the better choice for applications that retry.

A waiting statement waits until the holder ends, or for `lock_timeout`
milliseconds at most (PostgreSQL's setting): past it, the statement fails
with 55P03, and its transaction can roll back to a savepoint and go on.

`tests/schedulers.py` runs sessions with random schedulers (changing
between transactions) moving amounts between accounts and counting their
commits: the committed sum stays zero at every step, no counter loses an
increment, and a reopened live database gives back the same rows; the
server's tests run concurrent transfers under each scheduler and policy;
`test_db.c` fails every allocation of a park, a commit and a return under
each scheduler.

## REPEATABLE READ beside other sessions: snapshot isolation

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ;    -- or SET TRANSACTION ... before its first statement
SELECT sum(balance) FROM accounts;        -- the same answer until COMMIT, whatever others commit
UPDATE accounts SET balance = 0 WHERE id = 7;   -- 40001 if another committed row 7 since the snapshot
COMMIT;
```

A REPEATABLE READ transaction runs beside the other sessions under
snapshot isolation, PostgreSQL's REPEATABLE READ, so a long report or a
consistent copy holds no writer. Its snapshot is the number of commits
when its first query ran (a SELECT, INSERT, UPDATE, DELETE, MERGE, CALL
or cursor, not BEGIN, SET or SET CONSTRAINTS), as PostgreSQL's is: what
committed between BEGIN and that query is in it. While snapshots are
open, each commit's journal stays in a history with its undo, and when a
transaction with a snapshot runs, the commits after its snapshot leave
the tables (newest first, as a parked transaction's changes leave them)
before its own changes return: it reads the database as of its snapshot,
no row changed, none added or gone. When it yields they come back, in
commit order. Its writes follow
the first updater: updating or deleting a row a later commit wrote fails
with 40001 (after waiting for its lock, too, when the holder commits);
its COMMIT puts its changes onto the latest rows, each row still the
version it replaced and each key still free, or fails with 40001 and
rolls back. A statement's own writes meet later commits before its
foreign keys are checked, so a row a later commit changed fails with
40001 first, as PostgreSQL's row lock does. Foreign-key checks first find a parent in the transaction's
view. A parent first inserted after the snapshot remains invisible. If a
newer commit changed the visible parent, the check also compares its
latest committed key. A deletion, replacement in another slot or key
change fails with 40001, as PostgreSQL's lock on the row it sees does. A
payload-only edit can pass. On the parent side, removing a key checks the
latest child rows committed after the snapshot against the same key set
as the referential action: one that references a removed key is a
violation (23503) under NO ACTION and RESTRICT and a retry (40001) for an
action that would change it, as in PostgreSQL; a version a later commit
replaced does not count. A foreign-key writer parks like any other
([between transactions](#foreign-keys-between-transactions)). A prepared
writer holds the related tables. Deferred checks run at SET CONSTRAINTS
or commit, including before PREPARE. A commit history cannot take out (one on disk, unjournaled)
or history past a million rows ends the open snapshots (40001 at their
next statement); history no snapshot needs is released in commit order,
as the commits would have released it. VACUUM and CHECKPOINT refuse to
run inside a snapshot that hides commits.

A snapshot can be shared, as PostgreSQL exports one:
`db_snapshot_export` names a snapshot of now, and a REPEATABLE READ or
SERIALIZABLE transaction that has read nothing reads as of it after
`SET TRANSACTION SNAPSHOT 'name'`, until `db_snapshot_unexport` releases
it. The server exports a logical slot's moment at
`CREATE_REPLICATION_SLOT` and releases it at that connection's next
command, so a consumer's initial copy and its stream meet exactly. The
import fails outside a transaction (25P01), under READ COMMITTED
(0A000), after the transaction's first query (25001) and for a name no
held snapshot has (22023), as PostgreSQL's does.

`tests/snapshots.py` runs fixed cases (repeatable rows and sums, no
phantoms, the first updater, a key taken at COMMIT, ROLLBACK, snapshots
of different ages, a freed session, a schema change waiting, SERIALIZABLE
beside it or exclusive, foreign keys), then random rounds of sessions moving
amounts between accounts under both levels: each REPEATABLE READ read
gets the same rows summing to zero, no increment is lost, and a reopened
live database gives back the same rows; `test_db.c` fails every
allocation of a snapshot's reads, writes and commit, and checks nothing
leaks. Through the server, a REPEATABLE READ connection read the same
1,000 rows summing to zero while another committed 1,185 writes.

## SERIALIZABLE beside other sessions: serializable snapshot isolation

```sql
BEGIN ISOLATION LEVEL SERIALIZABLE;              -- or SET default_transaction_isolation = serializable
SELECT count(*) FROM doctors WHERE on_call;      -- 2: one of them may go off call
UPDATE doctors SET on_call = FALSE WHERE id = 1;
COMMIT;   -- another did the same for doctor 2 and committed first: 40001, and the retry sees 1
```

A SERIALIZABLE transaction runs beside the other sessions, as
PostgreSQL's does: on the snapshot REPEATABLE READ reads (the first updater
wins, COMMIT puts its changes onto the latest rows), with its reads and
writes watched for the dependencies snapshot isolation alone lets
through (Cahill, Röhm and Fekete's serializable snapshot isolation, with
Ports and Grittner's refinements; `src/ssi.c`).

- What a serializable transaction reads, it holds: the key a primary-key,
  unique-key or index lookup probed (a key it did not find, too), each
  key of an IN list over the primary key, each row a primary-key join
  probed; any other read holds the whole table. Past
  `max_pred_locks_per_relation` keys of one table it holds the table.
- What it writes, it holds too: each row's keys before and after, under
  the table's primary key, unique keys and indexes.
- Reading what a concurrent serializable transaction wrote, or writing
  what one read, is a read-write antidependency: an edge from the reader
  to the writer, which every equivalent serial order puts later.
- Every schedule snapshot isolation allows but no serial order explains
  has a pivot: a transaction with an edge in, and an edge out to one that
  committed first (Fekete et al.). COMMIT fails such a pivot with 40001;
  a read that would make a committed transaction one dooms the reader.
  Write skew fails one of its two transactions, the second to commit,
  not both; transactions over different keys never meet.
- A committed transaction's holds stay until every transaction that ran
  beside it has ended; a rolled back one's go at once. As in PostgreSQL,
  only serializable transactions take part, and an autocommit statement
  does when `default_transaction_isolation` is serializable.

Three settings tune it: `serializable_isolation = exclusive` keeps the
database for the transaction instead (others wait; none fails for a
dependency),
`max_pred_locks_per_relation` (256) trades kept keys for false
conflicts, and `predicate_lock_map` picks which of DSA's seven hash maps
keeps the holds. `default_transaction_isolation` is a setting too
(`SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL` sets it,
and so does libpq's `options=-c ...` at connection), and `SHOW
TRANSACTION ISOLATION LEVEL` reports the level in force: read committed
unless set.

Through the server, pgbench ran a transfer between two random accounts
of 100,000 (two reads, two updates) at SERIALIZABLE, retrying 40001
(`--max-tries`); median transactions per second by clients:

| SERIALIZABLE transfer | 1 | 4 | 16 |
| --- | --- | --- | --- |
| dsadb | 6,589 | 7,097 | 6,377 |
| PostgreSQL 16 | 4,990 | 3,880 | 3,735 |
| with 1 ms of client work between the reads and the writes: | | | |
| dsadb | 675 | 2,359 | 4,634 |
| dsadb, `serializable_isolation = exclusive` | 715 | 703 | 682 |
| PostgreSQL 16 | 627 | 1,882 | 3,520 |

The exclusive way cannot pass one transaction at a time, whatever the
clients; beside each other, 16 clients ran 6.8 times as many, with 11 to
17 retries in about 23,000 transactions. Watching costs a lone session
about 0.6 µs per transaction (a point read and update: 1.9 to 2.1 µs,
exclusive 1.3 to 1.5); a 50,000-row update holds its table after 256
rows and costs no more than the others.

`tests/serializable.py` runs the anomalies (write skew, which REPEATABLE
READ lets both commit; the read-only anomaly of a deposit, a withdrawal
and a report; a reader doomed by a committed pivot; phantoms; keys
inserted that another read as missing; a rolled back transaction's
edges), the precision cases (different primary, unique, index and IN
keys all commit), escalation, autocommit statements, the exclusive way
and the levels reported; then random rounds of sessions running
serializable transactions and autocommit statements of point, IN, index,
range and full reads and updates, each update writing a new version: the
committed transactions' dependency graph (write-write along each row's
versions, write-read, read-write to the next version) must have no
cycle. The same rounds under REPEATABLE READ made cycles in 10 of 20.
`test_db.c` fails every allocation of two crossing serializable
transactions and checks nothing leaks; through the server, write skew
fails one of two psycopg connections, and four threads that each take a
doctor off call while another is on, retrying on 40001, never leave
nobody on call.

## Row locks and advisory locks

```sql
BEGIN;
SELECT id, payload FROM jobs WHERE state = 'queued' ORDER BY id LIMIT 10
  FOR UPDATE SKIP LOCKED;                          -- each worker its own jobs
UPDATE accounts SET balance = balance - 10 WHERE id = 7;   -- after SELECT ... FOR UPDATE
COMMIT;
WITH next AS (SELECT id FROM jobs WHERE state = 'queued' ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED)
UPDATE jobs SET state = 'running' FROM next WHERE jobs.id = next.id RETURNING jobs.id;
SELECT pg_advisory_lock(hashtext('nightly-report'));      -- one runner at a time
SELECT pg_try_advisory_xact_lock(42);                    -- or false at once
SELECT locktype, objid, pid, mode, granted FROM pg_locks;
```

`SELECT ... FOR UPDATE`, `FOR NO KEY UPDATE`, `FOR SHARE` and `FOR KEY
SHARE` lock the rows they return, with PostgreSQL's conflict table: two
modes conflict when their strengths add up past four, and a row written
by an open transaction counts as `FOR UPDATE`. An `UPDATE` that keeps the
key counts as `NO KEY UPDATE`. Another transaction's conflicting lock or
write waits (deadlocks are detected as for writes). `NOWAIT` fails at once
with 55P03, and `SKIP LOCKED` passes such rows over, before `ORDER BY`
and `LIMIT`, so job-queue workers each take their own. `OF table, ...`
limits the locking to the tables it names. The rows' locks go at COMMIT
and ROLLBACK, and with ROLLBACK TO SAVEPOINT when taken after it. A
REPEATABLE READ or SERIALIZABLE transaction that locks a row a later
commit changed fails with 40001. The errors PostgreSQL gives for `GROUP
BY`, `DISTINCT`, window functions, set operations, outer joins' nullable
sides and names not in FROM are the same, under the same SQLSTATEs.
`WITH ... INSERT | UPDATE | DELETE | MERGE` runs a data change after
common table expressions, so the job-queue idioms above run their
subquery once.

Advisory locks are PostgreSQL's: `pg_advisory_lock`,
`pg_try_advisory_lock`, `pg_advisory_unlock`, their `_shared` forms,
`pg_advisory_unlock_all`, and the transaction-level `pg_advisory_xact_lock`
and `pg_try_advisory_xact_lock`. Each takes one bigint or two integers
(two separate key spaces). A session's locks stack and never conflict with
its own; another's waits (a cycle of waits is a deadlock, 40P01), and a
`try` answers false. Session-level locks outlive ROLLBACK, as PostgreSQL's
do. Transaction-level ones go at the end of the transaction, or with
ROLLBACK TO SAVEPOINT when taken after it; outside a block they last one
statement. A statement that waits takes back what it locked or unlocked
before the wait, since the server runs it again from the start:
`SELECT pg_advisory_lock(id) FROM jobs` locks each id once.
`pg_locks` lists them with PostgreSQL's columns.
