# A transactional writer for indexed live stores

Use this opt-in path for small writes to a large existing table. The writer
opens the [compacted base and B+ tree](live-index.md), recovers later
changes and holds the single writer slot. Independent [paged readers](live-views.md)
can keep older committed views open.
It can read its own changes before commit. Ordinary live recovery and paged
readers understand every committed change.

## Try it

Run from the repository root with a fresh directory. The first command
builds the example store with the resident writer. The second uses a 128 KiB
engine allocation limit for a small transaction against 120,000 rows.

```sh
bin=$(nix build --no-link --print-out-paths .#dsadb)/bin/dsadb
dir=$(mktemp -d)
"$bin" --database "$dir" --memory-limit 134217728 --vacuum-indexed -e '
  CREATE TABLE account(k INT PRIMARY KEY, balance INT CHECK(balance>=0));
  INSERT INTO account SELECT value,value%997 FROM generate_series(1,120000);'
"$bin" --database "$dir" --paged-write --memory-limit 131072 --memory-stats --scan-stats -e '
  BEGIN;
  UPDATE account SET balance=88 WHERE k=119999 RETURNING k;
  SAVEPOINT keep;
  DELETE FROM account WHERE k=7;
  ROLLBACK TO keep;
  INSERT INTO account VALUES (130000,73);
  COMMIT;
  SELECT * FROM account WHERE k IN (7,119999,130000) ORDER BY k;'
"$bin" --database "$dir" --paged -e 'SELECT COUNT(*) FROM account'
```

The count is 120,001. For an existing directory, use the offline command
below or run `VACUUM (INDEXED)` once from an ordinary writable connection.
Each rewrites the database and creates a fresh index.
Use `--rebuild-live-index` to replace only a missing
or damaged index on an already compacted store. A writer requires a valid
index at open and never automatically performs either operation.

```python
import dsadb

db = dsadb.connect(live=directory, paged_write=True)
try:
    db.execute("BEGIN")
    db.execute("UPDATE account SET balance=balance+? WHERE k=?", (10, 7))
    print(db.execute("SELECT balance FROM account WHERE k=7"))
    print(db.paged_write_stats)
    db.execute("COMMIT")
finally:
    db.close()
```

C callers use `db_open_paged_writer(&config, directory, &db)`, then the
usual prepare, bind, execute and fetch API. Check the return status of
commit and close. A definite write error on an explicit commit leaves the
transaction available for rollback. On `DB_IO_UNCERTAIN`, close, reopen
and determine the outcome before retrying. Closing discards uncommitted
work. Only one paged writer can hold the slot, even during a read-only transaction.

## Scope

- Ordinary indexed base tables with one explicit INTEGER primary key, a
  BIGINT one ([below](#bigint-keys)) or no primary key. Reads can also
  access other recovered tables. Another primary key is written by a
  resident writer; the paged writer says so (55000).
- Single-target INSERT, UPDATE and DELETE, including prepared parameters,
  multi-row VALUES, RETURNING, CHECK, NOT NULL, ordinary defaults and
  ON CONFLICT DO NOTHING or [DO UPDATE](#conditional-upserts).
  Changes of primary key validate the complete set
  of new owners, so two rows can exchange keys in one UPDATE.
- BEGIN, COMMIT, ROLLBACK, nested savepoints, read-only transactions, and
  CHECKPOINT and [VACUUM](#online-compaction) outside transactions.
  Autocommit uses the same commit path.
- With [paged_secondary](paged-secondary.md) enabled on a v2 base,
  ordinary single-column integer secondary and UNIQUE keys are supported,
  and on a base with [typed keys](paged-secondary.md#typed-keys) those on
  BIGINT, DATE, TIMESTAMP, DOUBLE, TEXT and BYTEA columns too, and
  composite ones whose first column has postings. New UNIQUE
  values are looked up through the postings, or share a validation scan
  ([how](paged-secondary.md#live-edits)). Unchanged keys and complete swaps
  need neither. ON CONFLICT on tables with these unique keys still needs
  a resident writer.
- Use the resident writer for schema changes, other secondary and UNIQUE keys,
  identities, automatic keys, sequences (`nextval` and `setval`: the paged
  writer says so, 55000), versioned tables, joined updates and
  multi-session work. A store with foreign keys, hidden
  service tables, triggers, assertions or prepared transaction state needs
  a resident writable connection. Unsupported operations return an error.

## BIGINT keys

A table keyed by BIGINT is indexed with 64-bit keys, whatever they are,
and the paged writer writes it: keys from -2^63 to 2^63 - 1, a
`bigserial` past 2^31, snowflake IDs, timestamps in microseconds.

- An index that holds such a table has 64-bit keys, versions 9 to 16
  (the bit 8 over the others; [layout](indexed-snapshots.md#64-bit-keys)):
  its entries' words that can hold a key are 64 bits wide, and the table's
  key runs are grouped by the high half of the key under a directory.
  An index without such a table keeps the older versions, which readers
  that predate 64-bit keys open.
- `paged_bigint_keys` (build option `DSADB_DEFAULT_PAGED_BIGINT_KEYS`)
  chooses: `on`, the default, 64-bit keys; `fit`, the wide layout of
  versions 3 and 4 (4 with [paged secondary keys](paged-secondary.md)),
  which indexes such a table only when every key fits in 32 bits, from
  -2,147,483,648 to 2,147,483,647, refuses a paged write of a key outside
  them with 22003 and changes nothing, and keeps a table with one on the
  ordinary layout, read as before and written by a resident writer (55000
  from the paged one); `off`, such tables not indexed at all, as readers
  older than both expect. Indexes in these layouts stay readable and
  writable as they were; a compaction (`VACUUM (INDEXED)`,
  `--compact-paged`) or an index rebuild (`--rebuild-live-index`, which
  meets the catalog as it scans and so takes 64-bit keys whenever the
  setting is `on`) brings them to the chosen one.
- Secondary postings of BIGINT columns (and other typed ones) need no
  32-bit values: see [typed keys](paged-secondary.md#typed-keys).

A lookup reads the directory, then the group: one more step than a
32-bit key. Runs of consecutive keys stay whole within a group of 2^32
keys, so a table of consecutive keys has one directory entry per 2^32
of them, and one of scattered keys up to one per key.

`tests/paged_bigint.py` runs random paged inserts, key moves, updates,
deletes, upserts and ordered reads both ways on BIGINT keys from one end
of the 64-bit range to the other, with runs of consecutive keys past 2^32
and 2^40, with and without a paged secondary index, and checks every
result against a resident copy across savepoints, rollback, checkpoints
and reopening; and the older layouts, offline compaction and index
rebuilds.

## Conditional upserts

For the indexed account table above, this statement adds to a balance
if the proposed amount is positive and inserts any missing account.

```sql
INSERT INTO account(k, balance) VALUES (7, 5), (140000, 20)
ON CONFLICT(k) DO UPDATE SET balance = balance + excluded.balance
WHERE excluded.balance > 0
RETURNING ROW_ID(), k, balance;
```

The conflict target must be the integer primary key. The writer processes
input rows in order. A repeated key sees the change made by the preceding
row. The predicate can skip an update. Skipped rows produce no result and
do not count as changes. An update keeps the existing row ID, including
when the assignment changes the key to a free key.

Each accepted input becomes an ordinary private insert or update record.
The whole statement commits once in autocommit. A late constraint error,
expression error or failed RETURNING calculation undoes every earlier
input of that statement and preserves earlier work in the transaction.
The statement's input and output rows must fit in memory even when the
private records spill. [Integer maps](integer-maps.md) use this same
path for put.

## What changes on disk

The tree stays immutable. Point updates and deletes use the base directory
and sparse changes to locate the row. A scan passes over the base images
of changed slots without decoding them and reads their latest rows from
the log through a second page stream, so a run of changed rows written
together does not make it fetch and checksum the base page and the log
page again for each one: a full scan of a million rows, half of them
updated, took 2.3 s and now takes 0.4 s here. Short of memory (64 KiB of
room) a scan reads them through its own stream, as before. Each statement checks its results,
encodes a normal change record, and replays it through the recovery code
over a private page view. The first virtual page can share the last
committed page. Savepoint undo retains the previous locations, owners and
range summaries for touched slots and blocks. Rollback restores those
entries in reverse order and truncates the pending bytes. Commit appends
one ordinary DSDL segment to the WAL using the configured sync policy.
There is no second durable copy of the changes in the index.

The base and private transaction payload can be much larger than the
memory limit. Individual statements, the sparse change map, undo metadata
and WAL metadata still need memory. CHECKPOINT flushes committed WAL pages. It does not shorten
the change history. [VACUUM](#online-compaction) folds the history into a
new base, and `compact_ratio` runs it by itself. Close all paged readers of
the current files before an explicit checkpoint.
See [checkpoint pressure and retries](live-views.md#checkpoint-pressure-and-retries)
for the optional WAL limit and retry behavior.

## The change tail on pages

Each reader and writer keeps, for every indexed table, the slots that
changed since the last compaction: their newest rows' bookmarks, row
IDs and keys, and which slot owns each changed primary key (`tail.c`).
Recent changes are hash maps in memory. Past `paged_tail_rows` changed
slots (zero, the default, as many as a quarter of the memory budget
holds at 146 bytes a slot; at least 4096) they move to three B+ trees,
DSA's paged B+ tree on the pages of private temporary files in the
temporary directory, unlinked once open and sealed under a key of their
own when the store is encrypted: the versions by slot, the owners by
key, and the owners again under their keys' complements, so that the
largest key at or below one is a forward walk too. A later change goes
to memory again and shadows the pages until the next move. A bitmap
over slots and a Bloom filter over the keys on pages (16 bits a key)
spare lookups of unchanged rows a trip to the pages, which their own
pagers cache (a sixteenth of the memory budget between them). Readers
of the tail see one table either way.

On a million-row table with half its rows updated since compaction, a
reader under a 16 MiB budget opens the store and sums the table in
1.3 s holding 7.9 MB here (1.2 s and 69 MB with the tail in memory under
1 GiB); a primary-key lookup from Python took 14.6 µs instead of
12.3 µs, ordered reads of ten keys up and down 34 and 37 µs. Updating
half the rows under 64 MiB takes 1.8 s with a peak of 57 MB; with the
tail in memory it needed 200 MiB. [Durable runs](#durable-runs) keep
what opening replays to the segments after the newest run, and an
[online compaction](#online-compaction) folds the tail into a new base
(`compact_ratio` does so by itself).
An undo that cannot restore a tail (an I/O error on its pages, say)
leaves the table refusing reads until the database is reopened, rather
than answering from changes that are not the log's.

For each column with postings the tail also keeps the keys of the
versions it records, a word each in an ordered tree, so that a
secondary probe reads only the changed slots that held its keys
([how](paged-secondary.md)); past a sixteenth of the memory budget they
move to B+ trees on private pages too.

`db_live_tail_stats` (Python `live_tail_stats`, CLI `--scan-stats`)
sums the tails: slots in memory and on pages, keys on pages, moves and
pages, the secondary keys kept and the tables that gave theirs up.
`tests/paged_tail.py` runs random histories with the least
`paged_tail_rows`, key moves and swaps, savepoints and rollbacks
included, against a resident copy, and readers that replay under 4 MiB.

## Durable runs

With `paged_runs` on (the default), a paged writer writes its tables'
changed slots as an immutable run after a commit once they pass
`paged_run_rows` (zero, the default: as many as the tail keeps in memory;
at least 4096): for each table that changed, its newest versions in slot
order, the keys they own in key order and the keys of its posting
columns, each in pages of fixed-size entries with the first key of every
page in a directory, a bitmap of its slots, a Bloom filter of its keys
(16 bits a key), and the table's state at that commit (its appended
blocks and its changed base blocks). The file, `dsadb.run-K` (in a later
generation `dsadb.run-K.N`), is sealed as the store's pages are; once it
is synced, a manifest (`dsadb.runs`, renamed into place) names it after
the runs before it, and the tail lets those changes go.

Opening a reader or a writer reads the manifest and the runs before it
captures the log, takes each table's state from the newest run that has
the table, and replays only the segments after the newest run. A lookup
reads the tail in memory, then the runs from the newest to the oldest
(their bitmaps and filters skip most), then the base. A run's key can be
stale (a newer change moved the key without a mark in that run): a
lookup keeps a key only if the slot's newest version still holds it.

Four newest runs of like size (the largest at most four times the
smallest) merge into one, again while they can, so runs grow by fours
and an entry is written again once a size; past `paged_run_limit` runs
(16) all of them merge. A merge takes the newest version and owner of
each slot and key, all the codes, and each table's newest state; the
manifest then names the merged run in the place of its inputs, and the
files it replaced are removed (readers that opened them keep them until
they close). A merge is spread over the commits after it begins: each
writes `paged_merge_pace` of its entries per slot it changed (8; at
least 4096 a commit), so no one commit pays for it all, unless the runs
pile up past `paged_run_limit` and it finishes at once; zero merges at
once. An online
compaction folds the runs into the new base, and a compaction, rewind or
refresh in place removes them, since they name segments no longer there.

A crash leaves the manifest of the last completed flush or merge: a run
it does not name is removed by the next writer or exclusive open, and
the segments after the named ones replay. A reader whose budget the
runs' bitmaps and filters would pass an eighth of replays the segments
instead.

### Flushes in the background

With `paged_flush_background` on (the default), the commit that fills
the tails does not write their run. It forks a child that writes the
run, syncs it and says so through a pipe, and it freezes the tails'
changes so far; the writer goes on committing into new ones, and a
lookup reads the new changes, then the frozen ones, then the runs and
the base. After a later commit, once the child is done, the manifest
names the run and the tails read it in place of their frozen changes.
The frozen changes and the new ones share what the tails keep, so with
`paged_run_rows` zero a run starts at half of it, before a tail would
move to its pages (a flush in the background cannot take a tail on its
pages). Should the tails fill again before the child is done, that
commit waits for it, and so does a statement that would move a frozen
tail to its pages; a checkpoint, a compaction and a close wait for it
too. No merge begins while a child works (the merged run would take a
later number than the child's and a place before it, and the manifest
lists runs in the order of their numbers); one in progress goes on.

A child that fails or dies gives its run up: its file goes and the
frozen changes come back into the tails, under the changes made since,
all of them or, short of memory, none: they then stay frozen, read
there, and the next run takes them too. The child reads only memory
(the run's end in the log is read before the fork), writes only its
run's file, and allocates on a budget of its own; on Linux it ends with
the writer, and the next writer removes a file no manifest names. The
pages the writer changes while it works are copied once for the child.
The commit writes the run itself, as before, with
`paged_flush_background` off, with a tail on its private pages, during
a background compaction, or when the fork fails.

`tests/paged_runs.py` runs random histories through flushes and both
kinds of merge against a resident copy with readers kept open across
merges, kills the writer at each step of a flush and of a merge
(`DSADB_TEST_RUN_KILL=1` to 4), and opens readers in a loop while the
writer flushes and merges, with flushes in the background and at the
commit. Children kept at work across many commits
(`DSADB_TEST_FLUSH_CHILD=delay:N`, milliseconds), failing (`fail`) and
dying (`die`) check the frozen changes, their return and the writer
closed, compacted and killed meanwhile. `live_tail_stats` reports the
runs, their slots, the flushes and merges a handle wrote and those that
failed, and `flushing` while a child works.

On a million rows under 64 MiB, a million random updates in commits of a
thousand (with a primary key, a secondary and a unique key):

| | Updates per second | Commits: median, p99, slowest | Written | Store | Reader opens in | Holding |
| --- | --- | --- | --- | --- | --- | --- |
| `paged_runs` on, flushed in the background (16 flushes, 4 merges) | 54,700 | 16.9, 44.5, 85.6 ms | 360 MB | 316 MB | 176 ms | 11.1 MB |
| `paged_runs` on, flushed at the commit (8 flushes, 2 merges) | 61,400 | 13.7, 57.9, 206.9 ms | 387 MB | 295 MB | 53 ms | 5.6 MB |
| `paged_runs` off | 55,100 | 14.7, 100.5, 491.0 ms | 268 MB | 258 MB | 5,018 ms | 33 MB |
| resident live store, 1 GiB | 124,700 | 6.6, 41.3, 70.3 ms | 195 MB | 258 MB | 1,577 ms | 367 MB |

Written is what the process and its children sent to the disk (the log,
checkpoints, the private tail's pages and the runs). A run flushed at
the commit stalls the commit that writes it; in the background the
slowest commit took 86 ms instead of 207 ms, and the 99th percentile
45 ms instead of 58 ms, for 11% fewer updates a second (the child shares
the two cores here) and runs half the size, so a reader opens four
instead of two. The runs add 34 to 44% to what is written and open the
store 28 to 95 times faster than replaying the log, with a third to a
sixth of the memory; the store is 4 to 11% larger than compacted, the
resident one 36%. Reproduce it with `python3 bench/paged_runs.py
--module build/python/dsadb*.so --rows 1000000 --rounds 1000 --batch
1000`.

## Online compaction

`VACUUM` (or `VACUUM (INDEXED)`, Python `vacuum_indexed()`) on a paged
writer, outside a transaction, folds the change history into a new base
while readers go on. The writer writes its committed rows in physical
order as the base of the store's next generation of files, beside the
current one: `dsadb.pages.1`, its index `dsadb.idx.1` and its own instance,
then an empty log `dsadb.wal.1`, each synced. Renaming a file that names
the generation (`dsadb.generation`) publishes them in one step; the writer
then goes on with the new files, its tables rebased onto the new index
with no change tail, and removes the old ones. ROW_ID values and the
history are kept, and the stream serial advances by one, as with any
compaction.

Readers that opened the old files keep them, open and unchanged, until
they close: their view does not move and their queries do not wait. The
space of the old files comes back when the last of those readers closes.
A reader that opens after the rename reads the new base, with nothing
to replay. A reader that opens while the old files are being removed
opens the new ones instead. Readers of an older generation never hold
back the writer's checkpoints, which lock only the current data file.

With `compact_ratio` (2 by default) the writer compacts by itself after
a commit once the changes since the base outnumber its rows that many
times (plus 65,536), as a resident store does; 0 leaves it to VACUUM.
`live_view_stats` (C `db_live_view_stats`, CLI `--scan-stats`) reports the
generation of the files a handle has, and the writer's compactions and
their milliseconds.

A crash at any step leaves one complete generation: before the rename the
store opens with the old files, after it with the new ones, and the next
writer or exclusive open removes the files of any other generation. A
failure before the rename (no space, an I/O error) removes what it made
and leaves the writer with its files. `tests/online_compaction.py` kills
the writer at each step (`DSADB_TEST_COMPACTION_KILL=1` to 4), opens
readers in a loop while the writer commits and compacts, keeps readers
pinned across several generations, compacts a tail on pages under 32 MiB,
blocks each file the next generation needs, and recovers a base backup
from an archive kept across a compaction.

On a million rows with half of them updated and a tenth deleted (a tail
of 600,000 slots on pages, 296 MB), the compaction took 5.0 s under 64 MiB
with a peak of 34 MB, and the store went to 214 MB. A reader then opened
in 13 ms holding 0.7 MB (1.9 s and 34 MB with the tail), and summed the
table in 0.16 s instead of 0.53 s.

`VACUUM` keeps the writer's own statements waiting while it builds the
new base; readers do not wait. The automatic compaction and `VACUUM
(BACKGROUND)` build it in a forked child instead, while the writer goes
on committing, and then carry its commits over to the new slots
([background compaction](live-storage.md#compact-in-the-background)): a
writer whose commits must go on runs `VACUUM (BACKGROUND)` and reads
`compaction_stats` for the end. In the server, a plain `VACUUM` compacts
so and waits for it while the other connections commit
([VACUUM while others write](server.md#vacuum-while-others-write)).

## Offline migration and compaction

Close all connections first. Back up the directory before maintenance.
Use the command below to build the first index on a plain store or to
merge committed changes into an existing base. Pick a memory limit that
can hold the current recovery metadata, the index builder and the new
WAL frame directory. The operation reads the whole logical database.

```sh
"$bin" --database "$dir" --compact-paged --memory-limit 16M --memory-stats
"$bin" --database "$dir" --paged --scan-stats --integrity-check
```

Python exposes `dsadb.compact_paged(directory, memory_limit=16777216)`.
C uses `db_compact_paged(&config, directory, NULL, &stats)`. The output
includes [secondary keys' postings](paged-secondary.md#offline-builds)
by default; to leave them out, pass `--set paged_secondary=off`, the
Python keyword `paged_secondary=False` or the C field
`config.paged_secondary = 0`. The same options apply to offline index
rebuilds. If keeping an archive, supply its directory with `--archive
DIR` on **every** writing command including compaction, the Python
`archive` keyword or the third C argument. This preserves the compaction
record between earlier and later edits. The archive follows the normal
DSADB archive policy. See the [recovery guide](server.md).

The compactor takes the directory lock, replays the store and checks its
integrity. A checkpoint puts a stable input image in the data file.
The writer sends visible rows in physical order to a new WAL generation
while building the index in a private file. The old data remains readable
until the WAL commits. After checkpointing the new generation, the
compactor verifies, syncs and publishes the index. The operation preserves
ROW_ID values and the history identity, changes the physical instance and
advances the stream serial by one. Sparse IDs may require an explicit ID
per row, so a compacted image can grow. Allow space for both generations,
the WAL and the new sidecar.

The result gives before and after page counts and serials. When
`indexed_before` is true, `segments` and `changed_slots` describe the
input replay tail. Otherwise they are zero and ordinary paged recovery
was used. The output has no replay tail. Ordinary paged validation of
overlapping key ranges may need a table-sized set of keys. The first
migration can therefore need more memory than later compactions.
Catalog restrictions of the paged writer apply throughout.

If interrupted, reopen to check which generation committed. A failure at
index publication can follow a successful data commit. If the index is
missing or stale, rebuild it with `--rebuild-live-index` on the closed
compacted database. See [live index recovery](live-index.md) for details.

## Transactions larger than the memory limit

The writer buffers up to one sixteenth of the engine memory limit, capped
at 256 KiB by default. Over that threshold the private segment moves to
one unlinked file in the configured temporary directory, otherwise in
`TMPDIR` or `/tmp`. Choose a local filesystem with enough free space.
A tmpfs consumes system memory outside the tracked engine budget.
The database directory is never used for this file unless you choose it.

| Interface | Payload threshold | Temporary directory |
| --- | --- | --- |
| CLI | `--paged-write --write-memory 4K` | `--temp-dir PATH` |
| Python | `paged_write=True, write_memory=4096` | `temp_directory=path` |
| C | `db_set_paged_write_memory(db, 4096)` | `db_set_temp_directory(db, path)` |

Set the threshold before writing. Zero forces immediate spill. The
threshold controls the encoded payload only. The engine memory limit
continues to apply to all tracked allocations.

Cap the length of the private file with `--write-spill-limit 64M`,
`write_spill_limit=67108864` in Python or
`db_set_paged_spill_limit(db, 67108864)` in C. By default no separate
file cap applies. Zero prohibits disk spill. Exceeding the cap fails the
statement with DB_LIMIT and preserves earlier changes. The limit covers
the private segment including its record headers. It excludes the WAL,
other temporary files and filesystem allocation overhead. Rewriting
space released by a savepoint counts toward cumulative bytes written
without increasing the file length.

```python
# Use an indexed base with a table t(k INT PRIMARY KEY, label TEXT).
with dsadb.connect(live=directory, paged_write=True, write_memory=4096,
                   memory_limit=512 * 1024) as db:
    db.execute("BEGIN")
    db.executemany("INSERT INTO t VALUES(?,?)",
                   ((k, "x" * 32768) for k in range(1, 193)))
    print(db.memory_stats, db.paged_spill_stats)
    db.execute("COMMIT")
```

All prior changes remain visible through the same virtual page addresses.
The writer checks a CRC per 4 KiB scratch block on read and again during
commit. Short writes are retried. A failed migration keeps the original
in-memory prefix. Rolling back to a savepoint shortens the valid prefix
without allocating or touching the disk. Later writes reuse the suffix.
Disk space can stay at the high-water mark until transaction end. Commit,
rollback and close release the file descriptor. A process exit also
releases it. Temporary bytes never serve as a recovery log.

Runs of inserts on one table share an undo record. Runs of updates, or
of deletes, on one table share records too: a finished statement's
record joins the one before it unless that is much larger, so a
transaction of many one-row statements keeps a few records and each
changed slot's earliest previous version (about 210 tracked bytes a
changed row here, against 670 with a record each; one statement over
the same rows takes about 190). The writer preserves every SQL record
in the durable segment and splits undo groups at savepoints.

A DELETE without RETURNING keeps no rows, only the slots it deletes
(its log record names slots), and decodes only the columns its WHERE
reads. An UPDATE holds the old and new images of its rows. Past
`paged_statement_rows` rows (16,384 by default, build option
`DSADB_DEFAULT_PAGED_STATEMENT_ROWS`; zero holds them all) it stages the
rows it holds, keeps only the physical slots of the others, and when its
scan is done reads them again a batch at a time, staging each; a DELETE
stages its slots that way. `paged_statement_batches` says when:
`memory` (the default, build option
`DSADB_DEFAULT_PAGED_STATEMENT_BATCHES`) once a quarter of the memory
budget is in use, `always` as soon as the statement holds that many
rows. The batches are one statement: a later batch's failure (a CHECK,
say) undoes the earlier ones, and savepoints and rollback see the
statement whole. This needs an UPDATE that assigns no primary key, no
UNIQUE column and no column a generated one depends on (each batch's
checks are then the statement's) and no RETURNING (whose rows keep the
scan's order); other statements hold all their rows. Past the rows it
holds, the scan decodes only the columns the WHERE reads, and the second
pass decodes only the rows it stages, passing over the others. On a
million-row table here, updating a third of the rows took 0.8 s holding
them all (158 MB at the peak) and about 10% more a batch at a time
(60 MB); deleting a third took 0.35 s with 59 MB at the peak (47 MB in
batches), where holding the deleted rows had taken 0.43 s and 112 MB.

An INSERT batches the same way, without reading anything again: past
`paged_statement_rows` rows, by the same `paged_statement_batches` rule,
it stages the rows it holds and goes on, and its later rows' keys are
checked against the staged ones through the index. Failing a key, a
UNIQUE value or a CHECK in a late batch undoes the statement's earlier
batches too. An INSERT whose source reads the table (`INSERT INTO t
SELECT ... FROM t`, through a join or a subquery too) holds its rows,
since a later batch's source would see an earlier batch, and so do
RETURNING and ON CONFLICT ... DO UPDATE. Half a million rows went in
under 64 MiB in 1.6 s with a peak of 31 MB; all at once they needed
258 MB.

`COPY ... FROM` and `LOAD DATA` read their file `copy_rows` rows at a
time (16,384 by default; 0 reads the whole file first), through a
window that moves along the file. The INSERT runs its source again for
each piece, so its batches are the same as any INSERT's. 300,000 rows
from an 18 MB file went in under 48 MiB in 2.7 s with a peak of 25 MB.
Read whole, the same file failed at the limit; the same rows from
`INSERT ... SELECT` took 2.4 s.

Each distinct changed slot keeps a compact version until the next
compaction (see [the change tail](#the-change-tail-on-pages)): in
memory, 64 bytes of hash entries (a 24-byte version under a 32-bit
slot, a 32-bit owner under its encoded key; the edits of indexed tables
live in the version), 73 to 146 bytes as the tables fill; half a million
updated rows retain 69 MB here, 140 MB before. Past `paged_tail_rows`
they move to pages, in runs of 8,192 so that a move needs a bounded
amount of memory however far level 0 has grown.

The writer keeps consecutive compatible changes together. Once the
resident undo records, saved blocks and slot images exceed a
thirty-second of the memory budget, the writer saves them in order on
checksummed private pages. An encrypted store seals these pages too.
The threshold leaves room for vector growth and for merging two
records. One statement or batch can temporarily exceed the threshold.

A rollback reads backwards to the saved record count. New records
start on a fresh page after a rewind, preserving the retained prefix
even if a write fails. A failed undo read or checksum invalidates the
connection until reopen. Commit uses in-memory totals per touched table
and requires no scratch reads after publishing the WAL.

Under 64 MiB, one transaction inserted 2.5 million rows and
updated a third of them (a 722 MB store, peak 62 MB) and committed in
29 s; reopening replayed it in 16 s (peak 40 MB), and deleting half the
rows and rolling back took 18 s (peak 64 MB). Killed right after the
commit, the store reopened under 64 MiB with every row (peak 51 MB);
killed before it, with none of them. The alternating-table test commits 20,000
single-row updates under 2 MiB. Under 16 MiB, a transaction of 600
rounds, each a savepoint, an UPDATE of 4,000 rows, an INSERT of 3,000
and every third round a DELETE, every seventh rolled back to its
savepoint (1.8 million rows inserted in all), committed in 13.5 s at a
peak of 16.7 MB and reopened with every row: a savepoint costs a mark
(96 bytes, given back when it is released or rolled back past), and its
undo goes to pages with the rest. Payload checksums, WAL frame
locations, per-table state, rows of statements that hold them all,
RETURNING batches and optional change-stream capture still grow with a
transaction, and `PREPARE TRANSACTION` needs a resident writer.
`make test-paged-undo` checks interleaved writes, nested savepoints,
process exit, encrypted undo and private page errors.
`tests/paged_batches.py` compares batched statements with a resident
copy, failing batches and rollbacks from undo pages included, and
`tests/transaction_memory.py` runs 160 such rounds, nested savepoints
released among them, against a resident copy, and kills one before its
commit.

`db_paged_spill_stats` and Python `db.paged_spill_stats` report the
threshold, current and maximum logical file bytes, file count and cumulative
I/O, and the undo records in memory and on pages (now and at the
most). Python `db.memory_stats` exposes used, peak and limit in bytes.
The CLI prints spill counters with either `--memory-stats` or `--scan-stats`.

```sh
nix run .#benchmark-paged-spill
nix run .#benchmark-paged-spill -- --budget-kib 512 --width 32768 --rows 16 64 192
make test-paged-spill
make bench-paged-spill
```

The report compares the same savepoint, commit and rollback workloads
under a tight spill budget and a larger in-memory reference budget.
Full resident verification runs after each trial outside the timer.

## Counters and benchmarks

`db_paged_write_stats(db, &stats)` returns true for a paged writer. The
Python property is a dictionary or None. Commits count nonempty committed
transactions. Records count changed statements. Inserts, updates and
deletes count affected rows, including repeated edits. Pending records
and bytes describe the current private segment. CLI `--scan-stats` also
reports tree probes and recovery counts. `--memory-stats` measures tracked
engine allocations, excluding process overhead and the OS page cache.

```sh
nix run .#benchmark-paged-writer
nix run .#benchmark-paged-writer -- --rows 1000 10000 100000 --repeat 6 --updates 8
make bench-paged-writer BENCH_ARGS="--rows 1000 10000 --repeat 4"
make test-paged-writer
```

Each sample starts a process on a fresh copy of the same indexed database.
It includes recovery, a transaction with distinct point updates, one delete
and one insert, synchronous commit, verification of those keys and close.
Order alternates. A separate reopen through the opposite path checks the
keys and row count outside the timer. The output directory contains an
offline HTML plot with downloads, the original samples, the summary and a
manifest. Copying warms filesystem caches. Use this experiment for short
sessions. A long-lived writer amortizes recovery differently.
