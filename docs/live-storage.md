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
| VACUUM | Rewrites the live catalog and rows through the WAL, packs deleted slots, then checkpoints. Requires an idle database. |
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
