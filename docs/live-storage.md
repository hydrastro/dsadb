# Live storage and transactions

A live database is a directory on a local Linux filesystem. Open it with
`db_open_live(config, directory, &db)` or `dsadb --database directory`.
This resident open keeps an exclusive advisory `flock` on the directory
until close. A competing open returns `DB_BUSY`, including in the same
process. [Paged live handles](live-views.md) use shared directory locks
so multiple readers can overlap one paged writer. Open a fresh handle
after forking. Calls on a handle require external serialization.

## Commit and rollback

| Operation | Effect |
| --- | --- |
| Standalone successful CREATE, INSERT, UPDATE or DELETE | Autocommits its changes. A no-op needs no WAL write. |
| START TRANSACTION or BEGIN | Starts an explicit transaction. Its own writes are immediately visible to its subsequent statements. |
| SAVEPOINT name | Records the current journal position. Repeated names shadow earlier names. |
| ROLLBACK TO [SAVEPOINT] name | Reverses later changes, discards intervening savepoints and retains the named one. |
| RELEASE [SAVEPOINT] name | Releases the latest matching savepoint and its descendants. |
| COMMIT [WORK] | Emits the transaction's change records and calls the DSA WAL sync. A successful sync acknowledges the commit. |
| ROLLBACK [WORK] or close | Discards uncommitted changes. Closing first requires all statements to be finalized. |
| VACUUM | Rewrites the live catalog and rows through the WAL, packs deleted slots, then checkpoints. Requires an idle database. In the server it compacts [in the background](#compact-in-the-background) while the other connections commit; `VACUUM FULL` is the ordinary one there. |
| VACUUM (INDEXED) | Also publishes a [live index](live-index.md) for subsequent paged opens. |
| CHECKPOINT | Copies committed pages to the home store and restarts the WAL. Requires an idle live database. |

An ordinary statement error leaves the existing transaction active. A failed
pre-commit page write leaves the previous durable state intact. The WAL
adapter discards its staging handle. An explicit transaction can retry COMMIT
or roll back. An autocommit statement rolls back its in-memory effects.

If writing or syncing the commit record fails, the handle reports
`DB_IO_UNCERTAIN`. Finalize statements, close, reopen and inspect the persisted
application state before deciding whether the operation should run again.
Opening syncs the recovered log before serving the database. Active read
cursors must finish or be reset before writes and transaction control.

UPDATE evaluates all assignments against the original row, including when
columns appear on both sides. A statement may permute primary keys if all
resulting keys are unique. DELETE leaves a vacant internal row slot. Both
operations support prepared bindings and reuse the integer-primary-key lookup
when the predicate qualifies. `db_changes` counts matched rows, including an
UPDATE assigning the current value. An error yields zero changes.

## Files and page format

The members `dsadb.pages` and `dsadb.wal` belong to one database. They are
regular files with a single link, opened relative to the locked directory.
During initial creation, `dsadb.initializing` identifies an unpublished
store. The engine syncs the files and directory, renames the marker directory
to `dsadb.ready`, and syncs that directory entry before accepting writes.
A missing member in an established store is an error. After a paged
writer's [online compaction](paged-writer.md#online-compaction) the members
are a later generation's, `dsadb.pages.N`, `dsadb.wal.N`, `dsadb.idx.N` and
`dsadb.instance.N`, and `dsadb.generation` holds N (as text, with a
newline); a writer or an exclusive open removes the members of any other
generation. A paged writer's [durable runs](paged-writer.md#durable-runs)
are `dsadb.run-K` (`dsadb.run-K.N`), named by the manifest `dsadb.runs`
(`dsadb.runs.N`): its head line, the store's instance and the runs'
numbers, oldest first, one a line. For a portable copy,
export a snapshot with `--database directory --save backup.snap </dev/null`.
An [encrypted store](storage.md#encrypted-stores) has a third member,
`dsadb.keys`, written and synced before `dsadb.ready` is published, and
keeps each logical page below sealed in 4128 bytes. A store made with
[compressed pages](storage.md#compressed-pages) keeps the data file's
logical pages LZ4-compressed in blocks of 16384 bytes under a map of its
own; the log's pages are as below.

Each nonempty SQL commit appends a page-aligned segment to the logical DSA
page store. The existing snapshot codec supplies the column types and cell
encodings. Live pages use magic `DSDL`, version 1, an absolute page ordinal,
used-byte count, zero padding and a per-page IEEE CRC-32. The 4096-byte
envelope matches the offsets in [snapshot format 1](snapshot-format.md).
A segment begins with a little-endian 32-bit record count. Tags are one byte.
Counts and physical row ordinals below are little-endian unsigned 32-bit.

| Tag | Payload |
| --- | --- |
| 1 | Table definition and row block as in snapshot format 1. Normal CREATE has zero rows. A snapshot import may supply all initial rows. |
| 2 | Table name, expected starting slot, count and newly inserted row values. |
| 3 | Table name, count, then increasing slot ordinals with complete replacement rows. |
| 4 | Table name, count and increasing slot ordinals to delete. |
| 5 | DROP. Table name. |
| 6 | RENAME TABLE. Old and new table names. |
| 7 | RENAME COLUMN. Table name, old column name, new column name. |
| 8 | TRUNCATE. Table name and one byte, 0 to continue identity, 1 to restart. |

Only the last page of a segment may be partially filled. DSA's WAL writes the
commit record after the segment pages. Its default automatic checkpoint
threshold is 1024 WAL pages. A checkpoint failure after a successful log
commit leaves the acknowledged transaction recoverable through the WAL.
Manual CHECKPOINT reports its own outcome.

`dsadb.wal` keeps its blocks (live.c, `reuse_log_t`, a page store over
DSA's POSIX store). The log restart that follows an automatic checkpoint
truncates it logically, and the file grows in zeroed runs of 256 pages,
so a commit overwrites blocks the file already has: its sync skips the
file system's block allocation and size update, which made an appending
commit about three times slower here. An explicit CHECKPOINT or VACUUM
truncates the file. Pages past the logical end are safe to read back at
recovery: DSA's WAL ends the log at the first page that is not a
checksummed group header of the current epoch and transaction, which
zeros, older epochs' pages and dsadb's own pages are not. A full device
during growth leaves the file to grow by the written page alone; any
other failed growth fails the write like a failed page write.

## Capacity and recovery cost

A small transaction uses at least one logical 4096-byte page. Grouping writes
shares that space and the commit sync. Opening the live directory replays its
change history and rebuilds the resident rows and primary-key indexes.
Checkpointing moves committed pages home, retaining that history. Long
transactions also retain row versions needed for rollback. The working set,
journal and DSA allocations share the configured memory budget.

### Compact a live directory

Two kinds of work compact a store. Explicit work (`VACUUM`, `CHECKPOINT`,
`--rebuild-live-index`) is synchronous: the statement returns once the
rewrite is done, and the writer waits for it. In the server, a `VACUUM`
returns once the rewrite is done too, but the rewrite runs in the
background and the other connections go on
([VACUUM while others write](server.md#vacuum-while-others-write)). The automatic compaction
that `compact_ratio` starts after a commit runs in the
[background](#compact-in-the-background) instead, unless
`compaction_background = off`, which makes it wait as VACUUM does.

```sh
nix run . -- --database /path/to/demo.db -e 'VACUUM;'
```

VACUUM rewrites current rows from page zero and cuts off the obsolete tail
inside one WAL transaction. Before the commit sync, an error discards the
staged rewrite. A failed commit sync requires closing and reopening the
handle with the usual uncertain-outcome rules. After a successful commit,
the engine packs row slots and updates primary-key positions without an
allocation. It then checkpoints and checks that physical tails were reclaimed.
If the checkpoint returns an error after commit, the compact image remains
recoverable. Retrying maintenance is safe.

Prepared statements retain their table bindings. An active cursor returns
DB_BUSY and an explicit transaction returns DB_STATE. An in-memory VACUUM
packs row slots. Vector capacity may remain allocated for later inserts.
The rewrite may temporarily need space for both the existing store and the
compact image. To reuse an existing compacted image without another
rewrite, close all handles and run `dsadb --database DIR --rebuild-live-index`.
See [indexed recovery](live-index.md) for fallback and publication rules.

### Compact in the background

The automatic compaction (`compact_ratio`) of a resident store or a
paged writer does not stop the writer (`compaction_background`, on by
default). The writer
forks; the child holds a copy-on-write snapshot of the database as the
fork left it and writes its image into the store's next generation of
files (`dsadb.pages.N`, then `dsadb.wal.N` and `dsadb.instance.N`, as an
[online compaction](paged-writer.md#online-compaction) makes them), syncs
them, tells the writer through a pipe and exits. The writer goes on
committing to the store it has.

The image numbers each table's slots afresh: the rows live at the fork
from 0, in slot order, then the slots made since, in order. Once the child
is done, after each commit the writer copies a slice of the segments it
committed since the fork into the new generation, after the image, their
slots renumbered so: at most half the time since its last slice and
5 ms, at least two segments. Caught up, at a moment between transactions,
it adds a segment for the compaction's own serial, publishes the
generation with one rename of `dsadb.generation`, and goes on in the new
files; a thread of its own removes the old ones.

The rows in memory keep their slots. Each table keeps the image's
numbering instead: commits write their slots as the store numbers them, a
two-phase commit's kept segment is mapped back before it is replayed, and
the next background compaction maps the store's slots to the table's
before its own. A `VACUUM` packs the slots and they are the store's again;
once the tables hold more holes than live rows, the next compaction is
such a `VACUUM`.

`VACUUM (BACKGROUND)` starts one at once and returns. In the server a
`VACUUM` starts one, or takes the one running, and returns once it is
published ([VACUUM while others write](server.md#vacuum-while-others-write)).
Elsewhere, and as `VACUUM FULL` in the server, `VACUUM` gives a
background compaction up and compacts as above, as do a schema change or a
truncation while one runs, and a child that fails or dies: its files go and
the store stays as committed. Closing the database waits for the child and
finishes. A kill at any step leaves the store as committed, in the old
generation or the new one; the next open removes the other's files.
`compaction_stats` (Python; `db_compaction_stats` in C) counts those
started, finished and given up, and times the start (the fork), the whole
compaction and the switch.

A [paged writer](paged-writer.md#online-compaction) compacts so too once
each table it writes has a live index and its runs are not held back (a
schema change since the base holds them). Its tails in memory are the
child's as the fork left them; tails that moved to their private pages,
which the writer goes on changing, go to a
[run](paged-writer.md#durable-runs) before the fork (runs do not change).
The child writes the next base and its
index (`dsadb.idx.N`) as an online compaction does, the slots numbered as
above, and the writer holds its checkpoints back while it reads (a
`CHECKPOINT` gives the compaction up). Once the child is done, the writer
opens the new index too and rebases copies of its tables on the image, as
an opening would: their shadow. Each commit it copies, it also replays onto
the copies, from the bytes it has just written, their bookmarks the new
files' pages. At the switch the copies' pages and changes, and the new
index, become the tables' own: the tables take the image's numbering
without a replay. A copied segment the shadow cannot replay (none of the
records a copy carries is one) gives the shadow up, and the switch replays
the copied commits itself, as an opening does. `compaction_stats` reports
what it replayed (`replayed`, 0 when the shadow had). Readers move to the
new files as they do after an online compaction.

Those that follow a store's changes follow its background compactions too.
Past one, the change stream numbers the slots anew, and a record `R` at
the compaction's serial says how: each table's slots then, and the bits of
those kept. An archive and the history kept for replication slots hold it
with the other records. A replica (`db_stream_apply`) or a recovery from
an archive applies it, and its own store keeps it as a segment of its own,
so that it opens with the rows numbered so; copies in memory (a server's
engine threads) renumber their rows. A change stream's consumer of your
own (`db_set_change_stream`) says that it follows them with
`db_set_stream_renumbering`; until it does, the store compacts as above.
So does a store with evicted rows (a buffer pool's file changes while the
child reads it). A server compacts in the background except while a base
backup copies its pages ([the
server](server.md#replication-hot-standbys-and-point-in-time-recovery)).
The child shares the database's memory with the writer: what the writer
changes while the child runs, the kernel copies. In a server with I/O or
engine threads the fork takes them along: the child uses the database's
memory and files only, never the server's queues, and the server holds
its own locks across the fork (`pthread_atfork`), so none is held in the
child. What it needs whole of what the threads share is the C library's
allocator, which glibc, musl and the BSDs keep usable in the child of a
threaded process; on a C library that does not, set
`compaction_background = off`.

On 1.5 million rows (a third deleted) with random single-row updates,
`bench/background_compaction.py` here: an automatic compaction kept one
update waiting 435 ms with `compaction_background` off. On, the writer took
8 ms to fork and 1 ms to switch; the slowest update while it ran took 19 ms,
and the copy carried 2,216 segments committed meanwhile. A paged writer of
as many rows (`--paged`, the compaction started after 10 s): `VACUUM` kept
an update waiting 1.39 s; `VACUUM (BACKGROUND)` took 9 ms to start and 1.9
ms to switch, after 15,950 commits made meanwhile, which the shadow had
replayed as they were copied (the switch that replayed them itself took 81
ms for 13,631). The slowest update while it ran took 45 ms, p99 0.36 ms.


## Stable identities

WAL inserts allocate the next table-local ID during replay, in commit order.
Update and delete records continue to address physical slots. Each slot
holds its stable ID through edits. VACUUM emits a complete table image with
the ID high-water mark and explicit live IDs when required, then packs the
same rows in memory. Ordinary CREATE emits an empty schema. Seeding from a
snapshot emits a complete table image, including a previously emptied
table's high-water mark.


## Schema changes and undo

Every write journal entry records the table name at execution. CREATE retains
its original column names until commit. WAL encoding can therefore replay a
transaction that creates, renames, edits, drops and reuses a name in order.
The DSA Robin Hood catalog retains capacity on removal. Reverse undo can
restore a dropped or renamed table without allocating. A pending DROP keeps
a reference to the detached table. Prepared statements holding the same
object remain safe until they are finalized.

TRUNCATE swaps the row vector and primary-key map into its journal entry.
Rollback swaps them back after undoing later writes. Commit releases their
storage. A live truncate occupies one change record independently of row count.
Reclamation at commit still visits the retired rows.
