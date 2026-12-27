# Integer key-value access

An integer map uses an ordinary SQL table with two columns or three for expiry. The key is its
INTEGER primary key. The value is nullable, and can be an INTEGER or one of the
[other value types](#other-value-types): BIGINT, DOUBLE PRECISION, BOOLEAN,
TEXT or VARCHAR, BYTEA and JSONB.
SQL and map calls see each other's changes, share transactions and
savepoints, and recover from the same WAL. There is no separate map file.
Redis's clients keep their strings, hashes, lists, sets and sorted sets
in tables the same way, over [Redis's protocol](redis.md).

## Python

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE scores(id INT PRIMARY KEY, score INT CHECK(score>=0))")
    scores = db.kv("scores", "id", "score")
    assert scores.get(42) is dsadb.MISSING
    assert scores.compare_exchange(42, dsadb.MISSING, 8)
    db.execute("BEGIN")
    scores.put(17, None)
    assert scores.get_many([42, 17, 5, 42]) == [8, None, dsadb.MISSING, 8]
    assert scores.compare_exchange(42, 8, 11)
    assert not scores.compare_exchange(42, 8, 9)
    assert db.execute("SELECT score FROM scores WHERE id=42") == [(11,)]
    db.execute("ROLLBACK")
    assert scores.get(42) == 8
    assert scores.delete(42)
    assert not scores.delete(42)
    scores.close()
```

| Call | Result |
| --- | --- |
| `get(key)` | An integer, `None` for SQL NULL, or the `dsadb.MISSING` singleton for an absent key |
| `get_many(keys)` | A list in input order, including repeated keys and misses |
| `put(key, value)` | Insert or update the value, keeping an existing row ID |
| `delete(key)` | True if the statement removed a row |
| `scan(low, high, limit=100, reverse=False, after=None)` | Ordered pairs of keys and values. Both bounds are optional |
| `delete_range(low, high, limit=None, reverse=False)` | Number of keys removed from the inclusive interval |
| `compare_exchange(key, expected, desired)` | True when the conditional write matched, including setting a value to itself |
| `close()` | Release the cached plans. Closing a connection also closes all its maps |

Pass `dsadb.MISSING` as the expected state for insert-if-absent, or as the
desired state for delete-if-equal. At least one of the two states must
be present. `None` always means a present SQL NULL. A failed condition
returns False. Invalid inputs, constraint violations, read-only writes
and storage errors raise exceptions. In particular, INSERT validates
the proposed row before checking for an existing key.

## C

Include `db.h` and open with
`db_kv_open(db, "scores", "id", "score", &map)`. Check each return status.
`db_kv_close(map)` releases the read and write plans. Do this before
`db_close(db)` or the database will report `DB_BUSY`.

```c
db_status_t add_or_increment(db_kv_t *map, long key, int *matched)
{
    db_integer_hit_t before, after;
    db_status_t status;
    *matched = 0;
    status = db_kv_get(map, key, &before);
    if (status != DB_OK) return status;
    if (before.valid && before.value == DB_INTEGER_MAX) return DB_RANGE;
    after.found = after.valid = 1;
    after.value = before.valid ? before.value + 1 : 1;
    return db_kv_compare_exchange(map, key, before, after, matched);
}
```

`db_kv_get` and `db_kv_get_many` fill `db_integer_hit_t` values. Check
`found` first, then `valid` before using `value`. A successful miss has
both flags clear. Use disjoint input and output arrays for bulk reads.
`db_kv_put(map, key, NULL)` writes SQL NULL. Pass a pointer to a long
to store an integer. `db_kv_delete(map, key, &deleted)` and
`db_kv_compare_exchange` report the match separately from the status.

## Other value types

A map's value column can also be BIGINT, DOUBLE PRECISION, BOOLEAN, TEXT
(or VARCHAR), BYTEA or JSONB. Every call works the same way on it, and
Python takes and returns the values as `execute` does: int, float, bool,
str, bytes, and a JSONB document as its JSON text. A JSONB map takes JSON
text or any value `json.dumps` writes. A Python str is read as JSON text,
so the string `"x"` is written `'"x"'`.

```python
with dsadb.connect() as db:
    db.execute("CREATE TABLE sessions(id INT PRIMARY KEY, doc JSONB, until TIMESTAMP(6))")
    sessions = db.kv("sessions", "id", "doc", "until")
    sessions.put(7, {"user": "ada", "roles": ["admin"]}, ttl=3600)
    assert sessions.get(7) == '{"user": "ada", "roles": ["admin"]}'
    assert sessions.compare_exchange(7, '{"roles": ["admin"], "user": "ada"}', {"user": "ada"})
    db.execute("CREATE TABLE names(id INT PRIMARY KEY, name VARCHAR(20))")
    names = db.kv("names", "id", "name")
    names.apply([("put", 1, "Ada"), ("check", 1, "Ada"), ("put", 2, None)])
    assert names.scan() == [(1, "Ada"), (2, None)]
```

- Compare-exchange and a batch's `check` compare as SQL's `=` does for
  the column: JSONB documents as documents (key order and spacing aside),
  TEXT under the column's collation, -0.0 and 0.0 as equal.
- Values get the column's own checks: a VARCHAR's length, a CHECK
  constraint, JSON syntax.
- A value of the wrong Python type raises TypeError before anything runs.

In C, `db_kv_value_type(map)` names the column's type, and these calls
work on every map, INTEGER ones included:

| Call | Does |
| --- | --- |
| `db_kv_get_values(map, keys, count, out)` | `db_kv_value_t` per key: `found`, `valid`, then `integer`, `real` or `data` and `size` |
| `db_kv_put_value(map, key, &value, seconds)` | Positive seconds also set a deadline, 0 clears it |
| `db_kv_compare_exchange_value(map, key, &expected, &desired, &exchanged)` | As `db_kv_compare_exchange` |
| `db_kv_scan_values(map, low, high, reverse, entries, capacity, &count)` | `db_kv_entry_t` pairs of key and value |
| `db_kv_apply_values(db, ops, count, callback, user, &failed)` | Atomic batches whose operations each name their map |

INTEGER, BIGINT and BOOLEAN values use `integer`, DOUBLE PRECISION uses
`real`, and TEXT, BYTEA and JSONB use `data` and `size`. Text a call
returns is NUL-terminated and stays valid until the next call on the
same map. The calls that carry a `long` value (`db_kv_get`, `db_kv_put`,
`db_kv_compare_exchange`, `db_kv_scan`, `db_kv_apply` and
`db_kv_apply_multi`) need an INTEGER column and return `DB_TYPE` on
another. The key-only calls (delete, expiry, sweeps and range deletes)
work on all of them.

## Key expiry

Use a nullable `TIMESTAMP(6)` column for the absolute UTC deadline. A NULL
deadline keeps a key indefinitely. Once the deadline is reached, the map
treats the key as missing, even before cleanup. Ordinary SQL still exposes
the physical row. For repeatable experiments, set the connection clock.

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE cache(k INT PRIMARY KEY, v INT, until_at TIMESTAMP(6))")
    cache = db.kv("cache", "k", "v", expiry="until_at")
    db.set_clock("2040-02-28 23:59:58.125")
    cache.put(10, None, ttl=3)
    assert cache.deadline(10) == "2040-02-29 00:00:01.125"
    assert cache.get(10) is None
    db.set_clock("2040-02-29 00:00:01.125")
    assert cache.get(10) is dsadb.MISSING
    assert cache.sweep(limit=100) == 1
    db.set_clock(None)
```

- `put(key, value, ttl=seconds)` sets the value and deadline together.
  A plain put or a successful compare-exchange replacement clears any
  previous deadline. Compare-exchange with an absent expectation can
  replace an expired row in a single conditional UPSERT.
- `expire(key, seconds)` sets or extends a live key's deadline relative to
  the current UTC time. `persist(key)` clears a live deadline. Each returns
  a boolean indicating whether a row matched. Relative durations are
  whole seconds from 1 through 2147483647, within the SQL date range.
- `deadline(key)` returns a UTC timestamp string, `None` for a permanent
  key or `dsadb.MISSING` for an absent or expired key.
  `ttl(key)` has the same missing and permanent states and returns the
  remaining seconds rounded up for a live deadline.
- `get_many`, `scan`, `delete`, `delete_range` and batch guards all use
  the same visibility rule. Expired rows do not consume a page slot.
  `apply` also accepts `("put", key, value, seconds)`, `("expire", key, seconds)`,
  `("persist", key)` and `("delete_expired", key)`. One batch samples
  the clock once, including all its checks and writes.
- `sweep(limit=100)` deletes up to that many expired rows in deadline
  order, breaking ties by key. It returns the number removed. The sweep
  uses the normal SQL planner to find candidates and a guarded delete
  per key in one transaction or nested savepoint. Limit bounds the number
  of deletes. Schedule this from a writer to reclaim rows. There is no
  background thread.
- An index on the deadline column (`CREATE INDEX ON cache(expires)`)
  makes a sweep walk the expired rows in deadline order and stop after
  `limit` of them; EXPLAIN shows `RANGE IN ORDER USING INDEX`. Without
  one, a sweep scans and sorts the matching rows. On a paged table built
  with `paged_secondary`, the index's [typed postings](paged-secondary.md#typed-keys)
  find the expired rows (EXPLAIN shows `PAGED B+ TREE SECONDARY KEY RANGE`),
  which the sweep then sorts.
- `sweep_range(low, high, limit=100)` does the same work in an inclusive
  signed 32-bit key band. For example, `cache.sweep_range(1, 1000, limit=64)`
  lets a maintenance job reclaim keys from one band at a time. Deadline
  order and key tie-breaking apply within that band, not across bands.
  Reversed bounds or a zero limit remove nothing. The planner can restrict
  candidate reads by a primary-key access path. The engine
  keeps only a key per selected candidate before applying guarded deletes.
  Transaction journals and sorter memory still depend on the workload.
  The selection and every delete share one sampled cutoff.

For sparse deadlines, use `sweep_page(low, high, limit=100, after=None)`.
It works in **ascending key order**, not deadline order. Each page inspects
up to `limit` existing keys, including live and permanent keys, and deletes
only those with a deadline at or before the page's sampled clock. It
returns `(visited, deleted, next_after)`. The limit caps rows considered
for deletion, not storage page reads, recovery, or sort costs when an
ordered index path is unavailable. Reversed bounds or a zero limit give
an empty page.

```python
after = None
while True:
    visited, removed, after = cache.sweep_page(1, 1_000_000, limit=128, after=after)
    if after is None:
        break
```

Pass a continuation with the same inclusive bounds. The cursor is an
exclusive last-key value, not a row ID or pinned snapshot. Continue even
if no rows were deleted: a page can contain only live keys, and an exact
full page can be followed by an empty one. Committed changes between calls
are visible; new keys at or below the continuation are skipped until
another pass from the beginning. An error rolls back a whole page, and an
outer transaction can roll back multiple successful pages together.


Each call uses the connection's UTC wall clock. A pinned reader freezes
database contents, while time continues to advance. To freeze both,
set the reader clock explicitly. Moving the clock backwards can reveal
expired rows still awaiting cleanup. SQL constraints see physical rows
until deletion. Back up or compact the table like any other SQL data.

C programs open the same table with `db_kv_open_expiring` and use
`db_kv_put_ttl`, `db_kv_expire`, `db_kv_persist`, `db_kv_ttl`, `db_kv_deadline` and
`db_kv_sweep`. To restrict cleanup, use
`db_kv_sweep_range(map, low, high, limit, &deleted)`.
For key-order cleanup use `db_kv_sweep_page(map, low, high, after, limit, &page)`.
Pass `NULL` initially and use `&page.next_after` to resume when
`page.has_next` is true. Failed calls leave the page empty. For `DB_KV_PUT_TTL`
and `DB_KV_EXPIRE`, pass seconds in `expected.value`.
Supply a 32-byte UTC text buffer to `db_kv_deadline`.
An empty string with a true found flag identifies a permanent key.

Use `nix run .#benchmark-expiry` or `make bench-expiry` for a matched
comparison of SQL reads, single map calls, bulk calls and three ways
to delete the same expired rows: whole-map sweep, key-band sweep and
key-order paging. The report includes samples, paged I/O counters and
build metadata.
Use `--rows`, `--queries`, `--batch`, `--sweep` and `--repeat` to vary sizes.

## Ordered ranges

`scan` defaults to the full signed 32-bit key space and returns at most
100 pairs. Each bound is inclusive. Keys with SQL NULL values return
`(key, None)`. Missing keys take no space in the page. A zero limit or a
lower bound greater than the upper bound gives an empty page.

Pass the last key as `after` to skip it on the next call. The same rule
works in descending order, even at the smallest possible key. Keep the
bounds and direction fixed across calls. This example reads two pages,
then removes the two largest keys in the interval inside a transaction.

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE scores(id INT PRIMARY KEY, score INT)")
    scores = db.kv("scores", "id", "score")
    for k, v in [(1, 5), (10, 4), (30, None), (90, 8)]:
        scores.put(k, v)
    page = scores.scan(10, 90, limit=2, reverse=True)
    assert page == [(90, 8), (30, None)]
    assert scores.scan(10, 90, limit=2, reverse=True, after=page[-1][0]) == [(10, 4)]
    db.execute("BEGIN")
    assert scores.delete_range(10, 90, limit=2, reverse=True) == 2
    assert db.changes == 2
    assert scores.scan() == [(1, 5), (10, 4)]
    db.execute("ROLLBACK")
    assert len(scores.scan()) == 4
```

Each call sees the connection's current view. For a stable traversal
across concurrent commits, open a [pinned reader](live-views.md).
Python allocates the pair buffer and result list outside the engine
memory limit. Choose a modest page size for large tables.

**Deletion requires both bounds.** Omitting the limit or passing `None`
removes the entire interval. A numeric limit selects the lowest matching
keys first, or the highest with `reverse=True`. A bounded delete finds
the cutoff key on the same serialized handle, then issues one bound SQL
DELETE. The normal constraints, savepoints and WAL pressure rules apply.
A zero limit removes nothing. To keep change and undo metadata small,
use several bounded transactions. For time-based pruning see [key expiry](#key-expiry).

### C range API

```c
db_kv_pair_t page[64];
size_t count;
db_status_t status;

status = db_kv_scan(map, 10, 90, 1, page, 64, &count);
```

The fourth argument selects reverse order when nonzero. Supply space
for `capacity` pairs. On success, use the first `count` entries. Each
has a `key`, a `value` and a `valid` flag. For NULL the flag and value
are both zero. To continue, move the appropriate inclusive bound one
key past the last result, stopping first at the end of the interval.
`db_kv_delete_range(map, low, high, reverse, limit, &deleted)` uses
`DB_KV_ALL` for the whole interval. Finite limits and capacities must
be between zero and `DB_INTEGER_MAX`.

## Atomic batches

`apply` runs an iterable of operation tuples in order on one map. Each
operation can see what earlier operations in the batch wrote. There is
one result per operation. A failed `check` aborts the batch. A failed
`compare_exchange` condition simply returns False and processing continues.

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE scores(id INT PRIMARY KEY, score INT CHECK(score>=0))")
    scores = db.kv("scores", "id", "score")
    scores.put(10, 7)
    results = scores.apply([
        ("check", 10, 7),
        ("check", 20, dsadb.MISSING),
        ("put", 10, 4),
        ("put", 20, 3),
        ("get", 10),
        ("compare_exchange", 20, 0, 9),
        ("get", 20),
    ])
    assert results == [None, None, None, None, 4, False, 3]
    assert db.changes == 2

    try:
        scores.apply([("delete", 20), ("check", 10, 7)])
    except dsadb.Error as exc:
        assert exc.status == "CONSTRAINT" and exc.batch_index == 1
    assert scores.get(20) == 3
```

A `get`, `put`, `delete` or `compare_exchange` tuple takes the same arguments
and produces the same result as its individual method. A `check` takes
a key and expected state and returns None on success. Empty input returns
an empty list. `db.changes` counts successful writes, including multiple
writes to the same key. The integer `batch_index` on an engine operation
error is zero-based. Transaction boundary errors have no operation index.

Outside a transaction, a write batch opens a transaction and commits once.
Inside a transaction it uses a private savepoint. Failures undo only the
batch and leave preceding SQL and the caller's savepoints intact. After a
definite commit failure such as `BUSY` from WAL pressure, the stand-alone
batch is rolled back. Retry the batch after resolving the conflict.
For `IO_UNCERTAIN`, close and recover the store before deciding what to
repeat. A batch of just reads and checks can run on a pinned reader.
All operations run on the calling thread.

Python materializes and validates the input tuples before changing rows.
The command array and result list are Python allocations outside the engine
memory budget. Use bounded chunks for large inputs. To keep several chunks
atomic together, wrap them in a SQL transaction and roll back on failure.

### Batches across maps

Use `db.kv_apply(items)` when changes must be atomic across several maps
opened on the same connection. Each item must be a `(map, operation)`
tuple. Operation tuples and result values are the same as for `map.apply`.
The batch samples the UTC clock once for all expiry-enabled maps, even
when ordinary operations are interleaved. It can include multiple views
of the same table. A pinned reader accepts a batch containing only
`get` and `check`. A closed or another connection's view is rejected
before any operation runs.

```python
with dsadb.connect() as db:
    db.execute("CREATE TABLE jobs(k INT PRIMARY KEY, v INT, until_at TIMESTAMP(6))")
    db.execute("CREATE TABLE queue(k INT PRIMARY KEY, v INT)")
    jobs = db.kv("jobs", "k", "v", expiry="until_at")
    queue = db.kv("queue", "k", "v")
    assert db.kv_apply([
        (jobs, ("check", 7, dsadb.MISSING)),
        (jobs, ("put", 7, None, 60)),
        (queue, ("put", 7, 42)),
        (queue, ("get", 7)),
    ]) == [None, None, None, 42]
```

A write batch commits once or uses one nested savepoint. For example, a
failed check on the queue undoes any earlier changes to `jobs` in the
batch. The returned list is ordered globally across the input, and
`db.changes` is the total successful writes. Do not retry an uncertain
commit before closing and checking what survived.

Run `make bench-kv-multi` to compare this API with consecutive
single-map batches inside an explicit transaction. Both paths commit
once per batch, return the same results, and check values and expiry
values after reopening both resident and paged databases.

### C batch API

Fill an array of `db_kv_op_t`. Set `action` and `key` in every entry.
Use `expected` for `DB_KV_CHECK`, `desired` for `DB_KV_PUT`, and both for
`DB_KV_COMPARE_EXCHANGE`. Set the flags as for single-key operations.
A put requires a present desired value. The following example changes
two existing balances only when both still have the expected values.

```c
db_status_t transfer(db_kv_t *map, size_t *failed)
{
    db_kv_op_t ops[] = {
        {DB_KV_CHECK, 10, {7, 1, 1}, {0, 0, 0}},
        {DB_KV_CHECK, 20, {1, 1, 1}, {0, 0, 0}},
        {DB_KV_PUT, 10, {0, 0, 0}, {4, 1, 1}},
        {DB_KV_PUT, 20, {0, 0, 0}, {4, 1, 1}}
    };
    return db_kv_apply(map, ops, 4, NULL, NULL, failed);
}
```

`failed` receives the operation index on failure or the array length
on success and transaction boundary errors. Supply a `db_kv_result_fn`
and a user pointer in place of the two null pointers to consume each
provisional result. GET and CHECK include the observed state. For writes,
`changed` reports success. A negative callback status aborts the batch.
The callback must not reenter the connection. Keep results private until
the call and any enclosing transaction commit successfully. External effects
of the callback cannot be undone.

For multiple maps, put the target `db_kv_t *` and its `db_kv_op_t` into
each `db_kv_multi_op_t` and call `db_kv_apply_multi(db, ops, count, result,
user, failed)`. The same callback and failed-index rules apply. Aliases
of the same table see earlier writes within the batch. All views must
remain open, and callbacks must not reenter the connection or mutate
the input while the batch is running.

## Supported handles and semantics

- Use the embedded owner session and unqualified, exact ASCII identifiers
  of up to 63 bytes. Each name starts with a letter or underscore and
  may also contain digits after its first character.
- Use ordinary tables with an INTEGER key, a value column of one of the
  types above and an optional deadline, no additional UNIQUE
  constraints, identities, generated columns, triggers or row security.
  Key and value columns can appear in either order. The map rejects
  databases with row security metadata. Reopen after schema changes.
- Two-column maps use direct integer probes. Expiring maps also check the deadline. A resident table and
  an indexed paged table both qualify. Indexed snapshot and live readers
  keep their read-only semantics. See [live views](live-views.md).
- Every write runs one bound DML statement through the normal executor.
  The first use prepares that statement. Updating a present value uses
  a conditional UPDATE or DELETE. An absent expectation uses INSERT
  with ON CONFLICT DO NOTHING on a two-column map. Put uses [paged or resident UPSERT](paged-writer.md#conditional-upserts).
  Normal constraints, transaction rules and commit errors apply.
- The API follows the connection's serialization rules. A conditional
  match inside a transaction still needs a successful commit. On a
  paged writer a concurrent capture or a pinned WAL can cause
  [a retryable error](live-views.md#checkpoint-pressure-and-retries).

## Reproduce the comparison

```sh
nix run .#benchmark-kv
nix run .#benchmark-kv -- --rows 50000 --operations 5000 --batch 128 --repeat 5
make bench-kv
make test-kv
```

For forward and reverse range timings, see the
[ordered scan benchmark](live-index.md#ordered-scan-benchmark).

The benchmark uses the compiled Python module and a fresh indexed
database. The synchronous write comparison measures single autocommits
and groups of up to `--batch` puts with one commit per group. It verifies
all rows on resident reopen. Larger groups use `apply` for the map and
explicit BEGIN and COMMIT for SQL. The separate bar charts measure
warm calls in a transaction. Those times exclude setup, validation,
rollback and durable commit. Single-key calls use cached SQL as the
baseline. Bulk reads use `lookup_integers`.
The HTML report includes the per-run JSON lines and build manifest.
The C tests run under `make test-embedded`. Python tests use an independent
SQL database and a dictionary to check randomized histories on both writers.
