# Embedding

dsadb is a library first: the command line, the server and the Python module are built on the C API in [include/db.h](../include/db.h).

**On this page:** [The C API](#the-c-api) · [Python](#python) · [SQL/CLI](#sqlcli) · [DSA integration](#dsa-integration)

## The C API

The complete example is [examples/embedded.c](../examples/embedded.c).
The API is in [include/db.h](../include/db.h). The basic lifecycle is:

1. `db_config_init()`, then `db_open()` for an in-memory database or `db_open_live()` for a live directory.
2. `db_prepare()` once; bind parameters by one-based position. A
   statement may name them, `$name`: a name used again in one query is
   one parameter, and `db_parameter_name()` gives each position's name
   (NULL for a `?`), so a caller binds every position of a name.
3. `db_execute()` to run a write or open a read cursor.
4. `db_next()` until `DB_DONE`; each `DB_ROW` contains a bounded column batch.
5. Rebind and execute again, or `db_finalize()`; finally `db_close()`.

`db_set_clock()` fixes the UTC clock that CURRENT_TIMESTAMP and system
versioning read, or with NULL returns to the system's.
`db_set_setting()`/`db_get_setting()` change and read the engine's
settings (`synchronous_commit`, ...); `db_sync()` makes every commit
durable and `db_set_group_commit()` leaves the syncs owed to it. One
handle serves several connections in turn with `db_session_new()`,
`db_session_use()` and `db_session_free()`; `db_snapshot_export()` names
a snapshot of now that their transactions import with `SET TRANSACTION
SNAPSHOT 'name'` until `db_snapshot_unexport()`. A program that receives text
with no type of its own binds it with `db_bind_untyped()`, read as the
type `db_parameter_type()` reports for the parameter's use;
`db_describe()` types the results under the values bound.

```c
db_stmt_t *stmt;
const db_batch_t *batch;
db_status_t status;

status = db_prepare(db, "SELECT balance FROM accounts WHERE id = ?", &stmt);
/* Check each status; the complete example demonstrates error cleanup. */
if (status == DB_OK) {
    status = db_bind_integer(stmt, 1, 7);
    if (status == DB_OK) status = db_execute(stmt);
    while (status == DB_OK || status == DB_ROW) {
        status = db_next(stmt, &batch);
        if (status == DB_ROW) {
            /* Consume batch->columns[c], checking valid[r] before the value. */
        }
    }
    db_finalize(stmt);
}
```

The static archive contains the engine objects; consumers must also link DSA:

```sh
cc -std=c89 -pedantic-errors -Iinclude examples/embedded.c \
  build/libdsadb.a deps/dsa/build/libdsa.a -lm -o embedded
```

The shared library incorporates its required DSA objects. The API does not
expose DSA types. Text bindings are copied, and prepared statements retain
their own SQL data. Result batches and their text views are borrowed until
the next fetch, execute, reset, or finalize on that statement. Check validity
before reading a vector element; the unused data pointer can be NULL.
DOUBLE columns come as shortest round-trip text unless the statement is set
with `db_raw_doubles(stmt, 1)`: then `reals` holds the binary64 values and
nothing is formatted (the Python module reads them that way).
[include/db_arrow.h](../include/db_arrow.h) gives the same rows as Arrow:
`db_arrow_stream(stmt, chunk_rows, &stream)` after `db_execute` fills an
`ArrowArrayStream` (Arrow's C stream interface; the structs are Arrow's
own, unless its `abi.h` came first) whose struct arrays hold at most
`chunk_rows` rows each (65,536 by default). This limit also applies to
the first array when schema discovery reads ahead. A larger SQL batch
can supply several arrays. The arrays outlive the statement,
which must stay open until the stream is released (see [Arrow](#arrow)
for the types). Numbers, datetimes and intervals go into the arrays as
the engine holds them, without text between.
`db_arrow_import(db, table, &stream, flags, &rows)` goes the other way:
the stream's rows go into `table` (an SQL name) as one INSERT whose
source declares the fields' own types, so the table's checks, defaults,
triggers and keys apply, and it inserts every row or none (a transaction
of its own, or a savepoint inside the caller's). The fields name the
columns they fill; `DB_ARROW_CREATE` makes the table of the fields first.
It reads the stream to its end and releases it, whatever the outcome.
`db_version()` returns the commit the library was built from (git's
short hash, `-dirty` with uncommitted changes, `unknown` outside a
checkout unless `make DSADB_COMMIT=...` names it): the project has no
version numbers. Build a program against the header of that same commit,
since a structure such as `db_vector_t` can change between commits.

Calls on one database require external serialization, unless they go
through a pool (below). Multiple read cursors
may coexist. An active cursor blocks all writes with `DB_BUSY` until consumed
to `DB_DONE`, reset, cancelled and fetched, or finalized. Cancellation is a
same-thread cooperative operation between fetches, not a cross-thread flag.
It does not interrupt an individual long scan. Closing with unfinalized
statements returns `DB_BUSY` and keeps the database alive.

Every engine/DSA allocation is charged to a per-database budget, including
allocation headers, statement scratch space, retained data, and result
buffers. The default is 16 MiB, configurable without recompilation.
Allocator-internal overhead, C stack, and CLI input/output buffers are outside
that budget. Reallocation charges the temporary overlap of old and new
blocks. SQL size, AST nodes, nesting, output columns, and batch size are also
bounded. `DB_LIMIT` and `DB_NOMEM` are distinct.

Names in an INSERT target list determine the assignment order. Omitted columns use their declared default or NULL. Omitting a required column without a default, naming a column twice, or
supplying the wrong number of values raises an error. Without an explicit
target list, each row must supply a value for every column in schema order.

UPDATE assignments evaluate against the original row. Mutations validate the
whole statement, including uniqueness of the final keys. A statement error
preserves earlier successful statements in the active transaction. Commit and
rollback apply to DDL and data. A prepared plan bound to a table whose CREATE
was rolled back returns `DB_STATE` when executed again.

### Many threads, one database

A program whose threads all read and write one live database opens a
pool on it: copies of the database (1 to 64) that follow its commits,
as the server's [engine threads](server.md#engine-threads) do. Each
thread runs its statements in a pool session of its own:

```c
db_pool_t *pool;
db_pool_session_t *session;
db_error_t error;
db_pool_open(db, 3, &pool);                     /* three copies */
db_pool_session_open(pool, &session);           /* one per thread */
db_pool_run(session, "INSERT INTO log (who) VALUES (?) RETURNING id", bind, rows, &state, &error);
db_pool_session_close(session);
db_pool_close(pool);
```

A read, and an `INSERT`, `UPDATE`, `DELETE` or `MERGE` outside a
transaction block, runs on a copy that the thread takes for it, beside
the other threads' statements: the read sees every commit made before
it began, and the write's changed rows are then applied to the
database, as its commit, unless they moved on meanwhile; the database
then runs the statement itself, so its answer and its errors are always
the database's own. A serial or identity column draws its values from
a range the database shares with the copies, in one order, so each
session's ids rise. Every other statement (schema changes, `SET`,
transaction control), and every statement of a session inside a
transaction block, runs on the database, one at a time, in the session's
own: blocks park between statements, as the server's do, and a statement
that needs a row another block holds waits for that block's end (under
the pessimistic scheduler); a cycle of such waits fails the statement
that closes it with 40P01, after which the session rolls back.

`bind` binds a statement's parameters (`?` or `$name`) and `rows`
receives its result's batches; either may be called twice for one
statement, on a copy and then on the database, but `rows` only when no
batch came from the copy. Neither may run another statement of the pool.
While the pool is open, the program reaches the database through it
alone; `db_pool_close` ends the sessions (rolling back their open
blocks) and gives the sequences back the values their ranges did not
hand out. `db_pool_stats` counts the reads and writes the copies
answered, the writes run again and the statements of the database.

`tests/pool.c` runs four threads that insert rows keyed by a serial
column, bump shared counters, move money in blocks and read the total,
then the same transfers under the pessimistic scheduler: every id once,
each thread's rising, the counters and the total whole, and the same
after the database opens again.

## Python

`make python` builds the module into `build/python` (with Nix:
`nix build .#dsadb-python`). It calls the C library directly; statements
take `?` parameters (a sequence of values) or `$name` ones (a dict), and
return lists of tuples.

```python
import dsadb

db = dsadb.connect()                                    # in memory
db = dsadb.connect(live="shopdb")                       # a live directory: durable commits
db = dsadb.connect(live="big", memory_limit=8 << 30, buffer_pool=2 << 30)
db = dsadb.connect(load="accounts.snap")                # a snapshot, loaded into memory
db = dsadb.connect(snapshot="accounts.snap")            # a snapshot, read in place (read-only)

db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT)")
db.executemany("INSERT INTO t VALUES (?, ?)", [(1, "ann"), (2, "bo")])
db.execute("SELECT * FROM t WHERE id >= ?", (2,))       # [(2, 'bo')]
db.execute("SELECT name FROM t WHERE id IN ($a, $a + 1)", {"a": 1})   # [('ann',), ('bo',)]
db.executemany("INSERT INTO t VALUES ($id, $name)", [{"id": 3, "name": "cy"}])
try:
    db.execute("INSERT INTO t VALUES (1, 'x')")
except dsadb.Error as error:
    print(error.sqlstate, error.constraint)             # 23505 t_pkey
    print(error.detail)                    # Key (id)=(1) already exists.
db.save("copy.snap")                                    # a snapshot file
print(db.dump())                                        # SQL that makes the database again
db.close()
```

`connect` also takes `reader=True` (a live directory, read-only),
`sort_memory` (bytes), `timeout` (seconds a statement may run) and
`max_prepared_transactions` (how many prepared transactions two-phase
commit keeps; 0, the default, turns `PREPARE TRANSACTION` off).
`results()` returns every result of a statement, as a `CALL` of a
procedure with result sets has; `integrity_check()` and `set_clock()`
mirror their C counterparts, and a connection is a context manager.

A live connection's `pool(copies=2)` gives many threads one database
([a pool](#many-threads-one-database)): each thread takes a session of
its own, whose `execute` runs one statement with the GIL let go, so the
copies answer several threads' statements at once.

```python
pool = db.pool(copies=2)
def work(k):
    session = pool.session()
    session.execute("INSERT INTO log (who) VALUES (?) RETURNING id", (k,))
    session.execute("SELECT count(*) FROM log WHERE who = ?", (k,))
    session.close()
...
print(pool.stats())     # {'copies': 2, 'reads': ..., 'applied': ..., 'rerun': ..., 'database': ..., 'waits': ...}
pool.close()            # the connection runs statements again
```

While the pool is open the connection itself refuses statements
(55000). Here, two threads ran 40 scans of 50,000 rows in the time one
thread ran 20.

### Arrow

```python
import pyarrow, polars

table = pyarrow.table(db.arrow("SELECT * FROM orders WHERE day >= ?", ("2026-01-01",)))
frame = polars.DataFrame(db.arrow("SELECT * FROM orders", chunk_rows=100_000))
frame = table.to_pandas()

db.import_arrow("orders", table, create=True)    # a new table of the fields' types
db.import_arrow("orders", frame_from_polars)     # appended, by the columns' names
```

`arrow(sql, params=(), chunk_rows=0)` runs a statement of its own and
returns an object with `__arrow_c_stream__`, Arrow's PyCapsule
interface, which pyarrow, polars, pandas (through pyarrow) and DuckDB
read without a Python object per value. Columns come in Arrow's own
types: INTEGER int32, BIGINT int64, DOUBLE float64, DECIMAL(p, s)
decimal128(p, s), TEXT string, BINARY binary, BOOLEAN bool, DATE
date32, TIME time64[us], TIMESTAMP timestamp[us], WITH TIME ZONE
timestamp[us, UTC], INTERVAL DAY TO SECOND duration[us], YEAR TO MONTH
and PostgreSQL's INTERVAL month_day_nano, arrays and multisets lists,
TIME WITH TIME ZONE string, a column of no type null. A decimal whose
scale depends on its rows (a VALUES list, a CASE, an array constructor's
elements) takes the largest scale of the first chunk; a later value
needing more fails the stream, so CAST such a column to read past it. The stream is read once; it
keeps its statement and the connection until it is released (closing
the connection meanwhile fails with DB_BUSY), and it reads under the GIL,
whatever thread the reader uses. A million rows of BIGINT, DECIMAL,
TIMESTAMP, TEXT and DOUBLE PRECISION columns arrive in pyarrow in 183 ms
here, 3.8 times as fast as tuples (691 ms), and 1.5 times as fast as
when the values passed through text (273 ms); a timestamp or decimal
column alone, twice as fast.

`import_arrow(table, data, create=False)` reads anything with
`__arrow_c_stream__` (pyarrow's tables and readers, polars' frames, and
`arrow()` of another connection) and returns the rows it inserted.
Arrow's types become SQL's: bool BOOLEAN; int8, uint8 and int16
SMALLINT; uint16 and int32 INTEGER; uint32 and int64 BIGINT; uint64
DECIMAL(20, 0); floats DOUBLE PRECISION; strings, large strings and
string views TEXT; the binaries BLOB; decimal32 to decimal256 DECIMAL
(38 digits at most, a negative scale's places as zeros); date32 and
date64 DATE; time32 and time64 TIME; timestamp TIMESTAMP, or WITH TIME
ZONE when it names a zone (the zone's offset when it is one, UTC
otherwise); duration INTERVAL DAY TO SECOND; interval_months INTERVAL
YEAR TO MONTH; interval_day_time and month_day_nano PostgreSQL's
INTERVAL; lists of any of these arrays; null TEXT; a dictionary its
values. Nanoseconds are cut to microseconds. NaN and the infinities of
floats are refused, as structs, maps, unions and lists of lists are
(0A000); infinite dates and timestamps come and go as DuckDB keeps
them, the greatest int32 or int64 and its negation. A
million rows of the five columns above import in 0.55 s here, against
0.36 s for `INSERT ... SELECT` inside the database and 0.89 s for `COPY`
of the same rows as CSV. The same connection's own
`arrow()` stream cannot be imported while its cursor still reads
(55006); `CREATE TABLE ... AS SELECT` copies inside one database.
`tests/arrow.py` compares every type, NULLs included, with the tuples,
through pyarrow, polars and pandas, takes each random table into
another connection and back, and imports every Arrow type above;
`tests/arrow_stream.c` imports arrays made by hand, so builds without
pyarrow check them too.

## SQL/CLI

```c
#include <sqlcli.h>                  /* cc app.c -ldsadb-cli -ldsadb -ldsa -lm */
SQLHENV env; SQLHDBC dbc; SQLHSTMT stmt; SQLINTEGER id, n; SQLCHAR name[32];
SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc);
SQLConnect(dbc, (SQLCHAR *)"live:/var/lib/app", SQL_NTS, NULL, 0, NULL, 0);
SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt);
SQLPrepare(stmt, (SQLCHAR *)"SELECT name FROM t WHERE id = ?", SQL_NTS);
SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_INTEGER, SQL_INTEGER, 0, 0, &id, 0, NULL);
SQLBindCol(stmt, 1, SQL_C_CHAR, name, sizeof(name), &n);
id = 7; SQLExecute(stmt);
while (SQLFetch(stmt) != SQL_NO_DATA) puts((char *)name);
```

The Call-Level Interface of ISO/IEC 9075-3 over the C API, in its own
library (`libdsadb-cli.a`, `include/sqlcli.h`), as its routine names are
the standard's: environment, connection and statement handles;
SQLConnect (a server name of `:memory:`, `live:DIR`, `reader:DIR`,
`snapshot:FILE`, `paged:FILE`, or a live directory); SQLPrepare,
SQLExecute and SQLExecDirect; input parameters bound to C buffers read at
each execution (CHAR, INTEGER, SMALLINT, DOUBLE, REAL, BIT and BINARY
buffers to any SQL type, with SQL_NTS and SQL_NULL_DATA indicators);
SQLNumResultCols, SQLDescribeCol and SQLColAttribute; SQLBindCol,
SQLFetch and forward-only SQLFetchScroll; SQLGetData in pieces;
conversions with the standard's SQLSTATEs (01004 truncation, 01S07
fractional truncation, 22002, 22003, 22018); SQLRowCount; SQLGetDiagRec,
SQLGetDiagField and SQLError with the engine's SQLSTATEs; autocommit off
(statements then run in a transaction SQLEndTran ends; disconnecting with
it open is 25000); SQLGetInfo and SQLGetFunctions; and the catalog
functions SQLTables, SQLColumns and SQLPrimaryKeys over information_schema.
Not provided: descriptor handles, data at execution (SQLPutData),
scrollable cursors, output parameters. `db_column_type` gives a prepared
result column's type for SQLDescribeCol. tests/sqlcli.c checks it.


## DSA integration

| DSA component | Engine use |
| --- | --- |
| `ds_context_t` | Custom allocation, memory accounting, hard budget |
| `ds_arena_t` | Statement SQL data, syntax tree, compilation objects |
| `ds_vec_t` | Schema, row directory, instructions, parameters, projections, staged rows |
| `ds_swiss_map_t` | Catalog, temporary equality join indexes, grouped aggregate states and DISTINCT keys |
| `ds_min_max_heap_t`, `ds_vec_sort` | Bounded top-N selection and sorted runs for ORDER BY |
| `ds_pager_t`, POSIX page store, `ds_crc32` | Stream snapshot pages through two frames, sync the file and verify page checksums |
| DSA WAL and fault store | Durable commit, automatic and manual checkpoints, replay, and simulated storage crashes |
| `ds_rh_map_t` | Integer primary-key index and pending INSERT duplicate detection |

Expressions compile to bytecode at prepare. Scans and joins evaluate the
bytecode per row and return column batches. Simple primary-key equality in
WHERE can select a point lookup. A join equality between an earlier input
column and the next table's primary key can select an indexed nested loop.
For a direct equality with an unindexed right column, the join builds
a temporary DSA Swiss map from each key to its matching row slots. If the
build exceeds the memory budget, the executor releases the partial index
and scans that input. Other join predicates use a nested loop. Ordinary prepared scans and point reads
reuse compatible result buffers across executions.

Full ORDER BY and SELECT DISTINCT can write sorted runs and merge them with
up to four anonymous temporary files per sorter. With DISTINCT, the sort
compares the explicit ordering keys first and then the whole projected tuple.
Equal tuples collapse within runs and during merges. An unordered DISTINCT
with a small finite window can stream through a bounded hash set. An ordinary
small ordered limit uses the DSA min-max heap when its window fits.

The default run target is one eighth of the configured database memory limit,
capped at 64 MiB (2 MiB for the default 16 MiB limit). It counts packed cells, including hidden order keys, and owned TEXT bytes. A single record can exceed the run target. With a
positive target, GROUP BY hashes groups while they fit the target (`HYBRID
HASH GROUP`) and sorts the input rows of the groups that do not; queries
with ordered or DISTINCT aggregates sort evaluated input keys and aggregate
arguments. Unordered GROUP BY without SELECT DISTINCT returns each
completed group directly to the caller. HAVING filters the groups before
OFFSET and LIMIT. The first fetch still scans the input. A sorted DISTINCT
first drops repeats found in a set kept within half the target, and skips
its sort when that set held every row and no ORDER BY applies.

COUNT(DISTINCT) removes duplicates within and across sorted runs.
SUM(DISTINCT) retains the earliest occurrence of each value and adds the
unique values in input order. This preserves checked integer overflow
behavior. Both support FILTER, NULL arguments, global aggregation and
multiple aggregates in the same query. Each active sorter has its own run
target. Base tables, active runs, merge buffers and batches share the
database memory limit. A zero sort target selects memory-only execution.

Use `db_set_sort_memory` and `db_set_temp_directory` before preparing a
statement. The CLI accepts `--sort-memory BYTES` and `--temp-dir DIR`.
`--sort-stats` writes runtime counters to stderr. `db_sort_stats` exposes
the output sort counters to C callers until the next reset or execution.
`db_group_sort_stats` reports the group input sort. `db_distinct_sort_stats`
reports totals for aggregate argument sorts, including SUM replay runs. A
temporary I/O failure returns DB_IO and releases the cursor's read guard.
`db_execute` can restart the same prepared query after the cause is resolved.

A live database with a long write history rewrites itself (see
`compact_ratio` in [Settings](performance.md#settings-set-show-and-reset-of-what-the-engine-trades-off)),
in a forked child while the writer goes on
([background compaction](live-storage.md#compact-in-the-background));
`VACUUM` between transactions does it at once. It writes one compact
catalog image through the DSA WAL, packs deleted slots and checkpoints
the new image. See
[the storage guide](live-storage.md).

[TPCAS](https://github.com/hydrastro/tpcas) is not a build dependency. The
inspected revision is a C11 logic parser, not a SQL parser. Meeting the C89
requirement currently means using a small native SQL lexer and Pratt parser;
a future TPCAS port can be assessed behind the frontend boundary.
