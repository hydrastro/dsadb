# Indexed recovery for live databases

A paged reader can now use a persistent DSA B+ tree to find a row in a
live directory. It reads the compacted schema, skips eligible table bodies
and replays later commits into a sparse in-memory map. Writes, backups and
ordinary recovery continue to use the existing live format. The optional
`dsadb.idx` holds positions and key summaries. There is only one copy of
the base rows. See [paged writes](paged-writer.md) for transactions on this base.

## Try a new database

These commands use a disposable directory. An indexed vacuum has the same
history and replication consequences as [VACUUM](live-storage.md).

```sh
nix build .#dsadb
db=$(mktemp -d)
bin=./result/bin/dsadb
"$bin" --database "$db" --memory-limit 268435456 --vacuum-indexed -e '
  CREATE TABLE account(k INT PRIMARY KEY, balance INT);
  INSERT INTO account SELECT value, value%997 FROM generate_series(1,100000);'
"$bin" --database "$db" -e '
  BEGIN;
  UPDATE account SET balance=73 WHERE k=97001;
  DELETE FROM account WHERE k=7;
  INSERT INTO account VALUES (100001,NULL);
  COMMIT;'
"$bin" --database "$db" --paged --scan-stats --memory-stats -e '
  EXPLAIN SELECT balance FROM account WHERE k=97001;
  SELECT balance FROM account WHERE k=97001;'
"$bin" --database "$db" --paged --integrity-check
```

The example should return 73. The counters include the base serial, later
segments, changed slots and blocks, and reads from each store. Data reads
count pager misses on the query and replay paths. They exclude WAL recovery
itself and do not measure physical device I/O.

## Choose a maintenance operation

| Goal | Command | Effect |
| --- | --- | --- |
| Migrate or compact a closed store by streaming the rows | [`--database DIR --compact-paged`](paged-writer.md#offline-migration-and-compaction) | Validates and rewrites the store, preserves ROW_ID and builds a new tree. |
| Make a fresh base and tree | `VACUUM (INDEXED)` or `--vacuum-indexed` | Rewrites the live store, packs slots, checkpoints and publishes a new index. The CLI runs it after successful SQL. |
| Restore a missing or damaged index on an existing compacted store | `--database DIR --rebuild-live-index` | Reads the first compacted segment once and publishes a tree. Keeps later commits, the stream serial and the physical generation. |
| Flush committed WAL pages | `CHECKPOINT` | Keeps the base and index. Does not reduce the number of replayed segments. |
| Compact without building an index | `VACUUM` or `VACUUM (INDEXED OFF)` | Changes the physical generation. Any older index is ignored. |
| Check the active generation | `--database DIR --paged --integrity-check --scan-stats` | Validates the active tree, base mappings and visible versions. Check for `index_base_serial` to confirm that the index was adopted. |

Rebuild takes the same exclusive directory lock as an ordinary open. Close
all handles first. A store with no compacted generation returns `DB_STATE`.
Rebuild also works after a plain vacuum and can create a missing physical
instance identifier. It neither validates nor incorporates later segments
into the tree. Reopen normally to replay those segments. The resident writer also
works when the index is absent.

For example, after the update above, both directions can
stop after the requested rows. The live reader also resolves primary-key
extremes from the index and the current set of changed keys.

```sql
SELECT k FROM account WHERE k < 97003 ORDER BY k DESC LIMIT 5;
SELECT MIN(k), MAX(k) FROM account;
```

An offline operation builds a sidecar with secondary keys' posting
lists by default; pass `--set paged_secondary=off` for a v1 one. See
[offline builds](paged-secondary.md#offline-builds) for format selection,
downgrades and the equivalent C and Python calls.

## Ordered primary key scans

An eligible single-table query can stream directly in primary key order,
including queries without LIMIT and those whose LIMIT would exceed the
sort memory budget. The executor checks remaining filters as it goes.
OFFSET skips qualifying rows. A finite LIMIT can end the walk early.
EXPLAIN reports the paged B+ tree direction. Queries with WITH TIES,
percentage limits and unsupported bounds can use the regular sorter.

After the initial seek, a DSA paged B+ tree iterator follows leaf entries.
Within a run the cursor steps by the encoded row width. At edits it merges
the base keys with the current owners of changed keys, skipping deleted
and superseded rows. The reverse directory supports the same operation
from the upper bound. An ordered walk counts as one initial `key_probes`
increment. Track `index_reads` and `data_reads` separately to see how
many pages missed their respective caches.

Single probes, short scans and long contiguous runs keep two data frames.
For scans of at least 64 requested rows over fragmented runs, or bulk
lookups of at least 64 keys, the cursor can use up to 128 frames. The frame payload budget is one eighth of the
remaining engine memory, subject to a two-frame minimum. The allocation
also depends on the table span and requested window. If the larger pager
cannot allocate, the cursor retries with two frames. Each ordered or bulk cursor
checks the CRC on every page load, reusing verified immutable bytes only
while they remain in that cursor's private cache. A new execution starts
with an empty data pager.

Bulk primary-key and row-ID lookups can also use a temporary index
pager after their first hit. It shares the immutable tree metadata and
uses up to 128 frames, limited by the table's index size, the batch length
and one sixteenth of the remaining engine budget for frame data. The
original four-frame pager stays available when memory is tight. Both
temporary caches are released when the array finishes or a probe fails.

## Python and C

```python
import dsadb

writer = dsadb.connect(live="example.db")
writer.execute("CREATE TABLE account(k INT PRIMARY KEY, balance INT)")
writer.execute("INSERT INTO account VALUES (1,42),(2,NULL)")
writer.vacuum_indexed()
writer.execute("UPDATE account SET balance=73 WHERE k=1")
writer.close()

dsadb.rebuild_live_index("example.db", memory_limit=1024**2)
reader = dsadb.connect(live="example.db", reader=True)
print(reader.live_index_stats)
print(reader.lookup_integers("SELECT balance FROM account WHERE k=?", [1,2,9,1]))
# [(True, 73), (True, None), (False, None), (True, 73)]
print(reader.indexed_stats)
reader.close()
```

In C, call `db_vacuum_indexed(db)` on an idle writable live handle, or
`db_rebuild_live_index(&config, directory)` on a closed database.
`db_open_live_reader` automatically considers the index. A nonzero
`db_live_index_stats(db, &stats)` means it was selected. The Python property
returns a dictionary or `None`. The tail counters describe replay work,
including repeated updates. Changed slots and blocks count the first
touch within each indexed table incarnation. Use `db_indexed_stats` for
cumulative B+ tree probes, reads, entries and height. The
[bulk API](performance.md#prepared-integer-point-reads) shares a data pager
across a batch.

## Storage and recovery

* The first 4096-byte page of `dsadb.idx` starts with `DSLI`. Little-endian
  32-bit words give the version (1), physical page size, base page count,
  tree page count, root, height, entry count, final base offset, and the low
  and high halves of the compacted serial. The next 16 bytes identify the
  store instance. A CRC-32 ends the page.
* Each following page wraps a 4080-byte DSA tree page with its logical page
  number and checksum. The [snapshot index](indexed-snapshots.md) run
  encoding maps row IDs and integer primary keys to encoded rows. Live
  tables with sparse IDs get an inverse slot directory as WAL edits name
  physical slots. Table spaces follow the original encoded catalog order.
  A reverse directory stores each primary key run under the complement
  of its first key. This supports descending top-N and indexed MIN/MAX
  even with later changes. It adds one entry per primary key run.
* Writers stream the tree into a private file during compaction. Rebuild
  reconstructs the same offsets by decoding one row at a time. Both paths
  flush and verify the tree, sync the complete file, rename it into place,
  and sync the directory. An interrupted writer can leave a private
  `.dsadb-index-*` file. Readers ignore it.
* A later commit can share the last base page. The stored boundary marks
  the end of the compacted segment within that page. An update shadows
  the old slot and can move a key. Deletion records a tombstone. Key reuse
  and swaps track the current owner. Ordered probes merge surviving base
  keys with sorted changed keys. Truncation discards the table's mapping.
* A missing file, unrecognized manifest, stale instance, invalid file
  length or unreadable tree header triggers ordinary paged recovery. After
  adoption, inconsistent metadata or a bad page is an error. Rebuild a
  damaged tree on a closed store. Publication refuses to replace symlinks,
  multiply linked files and files without a recognizable magic. If the
  magic itself is gone, inspect and move the file aside first.
* Publication failure can occur **after** a successful vacuum. On an
  uncertain I/O result, close and inspect the recovered database before
  retrying. The index is disposable. Keep normal backups of the live store.

## Expression indexes and row-layout changes

Expression indexes and partial UNIQUE indexes use stored generated
columns. An immutable indexed snapshot or a compacted live base can be
read with `--paged` after those columns have been written into the
base image. The paged reader does not claim a specialized expression
lookup: a filter on the expression can use a scan, while ordinary
indexed paths remain eligible. The resident writer maintains the index
and its generated keys.

A paged reader can replay a column add or drop, including the hidden
column of an expression index, when the target has no physical row
slots. For example, an empty table or a table just truncated in the
resident writer can take this path. Its stable ID high-water mark is
preserved, and subsequent inserts in the log use the new layout.
Unrelated tables stay paged. Deleting all rows without truncating or
compacting is different: old physical slots remain.

An ordinary column's literal `SET DEFAULT` or `DROP DEFAULT` can be
replayed without changing any row decoder or historical value. A paged
writer allowed by the rest of the catalog sees the new default for
future assignments without compaction. Clock, sequence and inherited
domain defaults are outside this replay subset.

For a layout change with old slots still present, the paged reader
returns `UNSUPPORTED` (`0A000`), rather than omitting an index or
reporting a corrupt store. WAL I/O failures or checksum errors retain
their own status. Close readers and use the resident connection for
repair-free recovery and, if you need paged reads, a new compacted base:

```sh
dsadb --database DIR --vacuum-indexed
dsadb --database DIR --paged --integrity-check
```

A rebuild of only the index does not absorb the WAL tail. Resident
compaction needs memory for the resident working set; the subsequent
paged reader does not. A replayed empty-table layout is read-only
until resident compaction. Expression-indexed catalogs still require a
resident writer. A live paged reader cannot run concurrently with that
writer; use an exported snapshot if you need an independent old view.
No disk format change is required.

## Limits and measurement

The read-only handle can [share a store with one paged writer](live-views.md).
The ordinary writable open builds resident metadata. The opt-in
[paged writer](paged-writer.md) uses the tree for DML. This index covers tables
with an INTEGER primary key or no primary key on targets with 64-bit
`unsigned long`. Other tables use ordinary paged replay. Existing paged
schema restrictions still apply. The changed-row map grows with the tail.
A new indexed vacuum resets it. A rebuild alone leaves the tail intact.
Random key order and widely varying row widths can make runs short and
the sidecar large.

```sh
nix run .#benchmark-live-index
nix run .#benchmark-live-index -- --layout permuted --rows 1000 10000 100000 --changes 64 --repeat 8
make bench-live-index BENCH_ARGS="--rows 1000 10000 --repeat 4"
make test-live-index
```

The benchmark creates private temporary databases. It alternates which
reader runs first, making the same index available or unavailable between
processes. It verifies every answer and checks the indexed counters.
Results include an HTML report, SVG plots, a manifest and raw and summary
JSONL files under `bench/results`. Times include process startup, recovery,
one point query and shutdown with OS caches retained. Compare these with
each other, separately from steady-state throughput. File lengths include
the WAL, which can be preallocated. Memory is the engine allocator's peak,
excluding process and operating-system overhead.

## Ordered scan benchmark

```sh
nix run .#benchmark-ranges -- --rows 20000 --limit 5000 --repeat 9
make bench-ranges BENCH_ARGS="--rows 20000 --limit 5000 --repeat 9"
```

Choose either command. The benchmark builds sequential and shuffled
tables, then compares ascending and descending queries before and after
updates and deletes. It times ordinary ordered SQL, an
[integer map scan](integer-maps.md#ordered-ranges) and an equivalent
computed sort key (`ORDER BY k+0`). To compare a compatible earlier build,
add `--previous-module /path/to/earlier/dsadb.so` using an extension built
for the same Python ABI. It runs the same SQL on the same files in a
separate process.

Each case warms once. Timings include Python result construction and
exclude database open, setup and result validation. The benchmark checks
every pair against an independent expectation. Pager misses can be
served by the OS file cache. Engine peak memory excludes Python allocations.
The output directory under `bench-results` contains an offline HTML report,
a JSON manifest and individual JSONL samples. Set `--output` to choose a
fresh directory.
