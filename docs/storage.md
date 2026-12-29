# Storage

Where the data lives: in memory, in a live directory, in snapshots, and past memory in the buffer pool. The live directory's format and recovery are in [live-storage.md](live-storage.md), the snapshot format in [snapshot-format.md](snapshot-format.md).

**On this page:** [Stable row IDs and snapshot scans](#stable-row-ids-and-snapshot-scans) · [Page-backed SQL reads](#page-backed-sql-reads) · [Small commits share pages](#small-commits-share-pages) · [Buffer pool: data larger than memory](#buffer-pool-data-larger-than-memory) · [Encrypted stores](#encrypted-stores) · [Compressed pages](#compressed-pages) · [Dumps](#dumps) · [COPY, LOAD DATA and INTO OUTFILE](#copy-load-data-and-into-outfile) · [Import upserts](#import-upserts)

The sections below were written as each feature landed. Measurements name the machine and, in parentheses, the release they were taken on.

## Stable row IDs and snapshot scans

See the [identity audit](identity.md) for rollback, identity restart, forks,
physical rewrites and the scope of each identifier.

Use `ROW_ID()` to identify a stored row independently of its primary key.
Each table assigns IDs in insertion order, starting at one. Updates, primary
key changes, committed deletes, VACUUM, checkpoint and reopen preserve the
IDs of surviving rows. RESTART IDENTITY explicitly resets the sequence. A rolled-back insert releases its ID. SQL returns a
BIGINT. Each sequence runs through 4,294,967,295.

```sh
nix run . -- --sort-memory 1 < examples/row-ids.sql
nix run . -- --save accounts.snap < examples/demo.sql
nix run . -- --list-snapshot accounts.snap
nix run . -- --scan-snapshot accounts.snap accounts
```

Equality, inequality ranges and asymmetric BETWEEN on the first input's row
ID can seek by binary search when the comparison uses a literal or parameter.
EXPLAIN reports `SEARCH USING ROW ID` or `RANGE USING ROW ID`.
Single-table, ungrouped reads can walk slots forward or backward for a single
`ORDER BY ROW_ID()` key, including LIMIT, OFFSET and FETCH WITH TIES.
In a join, identify the input with `ROW_ID(alias)`. An outer join produces
NULL for an absent input. ROW_ID is a dsadb extension.

The two snapshot commands read an exported snapshot sequentially through
DSA's pager. The C API `db_visit_snapshot` supplies table metadata, stable
IDs and typed one-row batches. Engine heap use depends on the schemas and
the largest decoded row. Each statement issued with `--load` or `--database`
continues to use the resident SQL engine. Dense legacy snapshots acquire
IDs in stored order.

## Page-backed SQL reads

```sh
nix run . -- --paged --database demo.db --memory-stats --scan-stats -e 'SELECT name, balance FROM accounts WHERE id=1;'
```

Use `--paged --load FILE` for an exported snapshot. The paged reader supports
joins, sparse ROW_ID access and aggregation. Ordinary opens scan the
history. [Indexed snapshots](indexed-snapshots.md) and [live indexes](live-index.md)
let the reader skip eligible base rows and check their pages on demand.
Live readers replay changes after the compacted generation. Writes use
the resident open.

The left input streams. Equality joins on an ordered right primary key can
probe candidate blocks, including for RIGHT and FULL joins. Other joins keep
projected right rows in memory when they fit and can rescan the right input
when memory is tight. Repeated scans trade elapsed time for memory. RIGHT and
FULL joins also need a bitmap to track matches. Use `--join-stats` to see the
number of streaming scans and `--scan-stats` to see page work on both sides.

For supported row-ID and primary-key predicates, a paged count can add the
live-row count of a fully covered block and inspect rows at the boundaries.
`EXPLAIN ANALYZE` reports how many rows were counted from metadata.
Primary-key MIN and MAX can skip blocks whose bounds cannot improve the result.

```sh
nix run . -- --paged --load accounts.snap --integrity-check
```

The check validates catalog entries, row IDs, live counts and primary keys.
A resident check verifies index positions. A paged check reads current rows
and checks uniqueness one block at a time for ordered, disjoint key ranges.
Overlapping ranges require a table-wide key set.
The CLI checks after an optional SQL script and before saving a snapshot.
The C entry point is `db_integrity_check(db)`.

Use `EXPLAIN` to see which lookups use sparse bookmarks. For example:

```sql
EXPLAIN SELECT id FROM accounts WHERE ROW_ID() IN (1, 257, 2049);
SELECT COUNT(*), MIN(ROW_ID()), MAX(ROW_ID()) FROM accounts;
```

With `--scan-stats`, the first query's execution reports the distinct candidate
blocks visited, and the second can report zero base rows decoded after open.

Paged reads also track INTEGER and BIGINT primary-key minima and maxima per
block. For `WHERE id = ?` and bounded key ranges, the engine binary-searches
ascending, non-overlapping block intervals. When intervals overlap, it checks
their bounds individually. A primary-key update can widen its original
block's interval. Candidate rows still pass through the full SQL predicate.

For `ORDER BY ROW_ID() DESC LIMIT 10`, the paged reader starts at the last
candidate block. It builds a temporary directory of up to 256 row locations
and streams the results in reverse order. Unfiltered OFFSET can jump whole
blocks in either direction using their live-row counts.

## Small commits share pages

A commit's changes continue the last page of the live store while it has
room, so 3,000 one-row commits take an 86 KB data file rather than 10.5 MB
at a page each, and a checkpoint copies home the few pages they share
rather than one per commit: the longest commit, the one that runs the
checkpoint, takes under 4 ms rather than 12.8 ms, and the mean one-row
commit with synchronous_commit off 20 µs rather than 45. The pages'
CRC-32 is computed 64 bytes a step by the processor's carry-less
multiply where x86-64 has it (PCLMULQDQ: 0.34 µs a page here, 11.9 GB/s),
else eight bytes a step (3.1 µs, against 10 µs a byte at a time); build
with `-DDSADB_CRC_PORTABLE` for the tables alone. Under callgrind a scan
of 200,000 paged rows spends 1.3% of its instructions checksumming the
pages, where it spent 8.9%, and a read of a few rows a page through
postings 28%, where it spent 74%.

## Buffer pool: data larger than memory

```sh
dsadb --database /srv/main --serve --memory-limit 8GB --buffer-pool 2GB   # rows past memory leave for the pool
```

```sql
SHOW buffer_pool_size;                              -- 2GB (shared_buffers answers too)
SET buffer_replacement = 'sieve';                   -- lru, fifo, clock (default) or sieve
SET row_eviction_threshold = 85;                    -- percent of memory_limit that starts eviction
SELECT evicted_rows, hits, reads, writes, rows_restored FROM dsadb_buffer_pool;
SELECT relname, heap_blks_read, heap_blks_hit FROM pg_statio_user_tables;
```

With a buffer pool (`--buffer-pool`, `buffer_pool_size` in `db_config_t`,
`buffer_pool=` in Python), a database is no longer bound by its
`memory_limit`. When memory passes `row_eviction_threshold` percent of the
limit (80) at a safe point, rows leave for a heap file until memory is
back under `row_eviction_target` (60). The heap file holds them on
slotted pages that DSA's pager caches: the pool is its frames, with pin
counts, dirty pages written back when a frame is reused, and the
replacement policy `buffer_replacement` chooses (DSA's LRU, FIFO, CLOCK or
SIEVE). The file is a cache beside the store (or in `--temp-dir`),
unlinked from the start: the store stays the database.

- An evicted row's slot keeps a handle; its keys stay in the primary-key
  map, the UNIQUE maps and the indexes, so lookups find it as before. A
  lookup or a write brings it back; a scan reads it in place, decoded
  into the scan's own buffer, and it stays evicted. Rows are chosen by a
  clock per table: rows read by key or brought back are spared once, rows
  a scan passed are not.
- Safe points are the start of a top-level statement with no cursor
  open, and every 1,024 rows while a store opens, so a store larger than
  memory opens under the limit. Rows a transaction's journal names (its
  own changes, a parked transaction's, or commits a snapshot still reads)
  stay in memory: one transaction's changes must fit. Since rows leave
  only between statements, a safe point also keeps free what the largest
  recent statement added (decaying, at most half the limit), so loads in
  large batches fit.
- In C, set `buffer_pool_size` after `db_config_init`. Programs built
  against an older header keep working with this library: the header's
  macros pass the struct's size, and the plain symbols read only the
  eight fields the struct first had.
- Statements over tables that may evict are planned as a paged table's
  are: what they keep past the next row, they copy.
- Each row keeps about 40 bytes in memory (its slot and primary key),
  plus its UNIQUE keys' strings; the rest leaves.
- `DSADB_EVICT_TORTURE=1` gives every database a pool and evicts every row
  it may at every safe point; `make test-torture` runs the whole suite so.

Against SQLite on the same machine, 400,000 rows of 300 bytes (120 MB)
with dsadb limited to 64 MB and a 16 MB pool, SQLite with a 16 MB page
cache, both durable (`bench/buffer_pool.py`): random point lookups took
3.9 µs at the median (SQLite 3.8), lookups of a hot 1% 1.0 µs (2.1) and
durable updates 54 µs (51); a full scan took 0.18 s (0.13) and the load
1.5 s (0.5), as evicted rows are written once to the heap file besides
the store. With every row resident the pool costs nothing measurable:
without one, the embedded benchmark and pgbench ran within their
run-to-run spread.

## Encrypted stores

```sh
dsadb --database /srv/main --key-file /etc/dsadb/main.key --serve        # made encrypted; opens with the key alone
dsadb --database /srv/main --key-file old.key --new-key-file new.key     # a new key: no page is rewritten
dsadb --database /srv/plain --base-backup /srv/sealed --backup-key-file main.key   # a plain store, encrypted
dsadb --database /srv/sealed --key-file main.key --base-backup /srv/open --backup-plain
```

```python
db = dsadb.connect(live="/srv/main", key="correct horse battery staple")
db.rekey("another passphrase")
db.backup("/backups/monday")                     # sealed as the store is: the same key opens it
db.backup("/backups/offsite", key=offsite_key)   # under a random key of its own, behind offsite_key
db.archive("/srv/archive")                       # every change kept, sealed under the store's key
```

```sql
SHOW data_encryption;                             -- chacha20-poly1305, or off
SELECT checksum_failures FROM pg_stat_database;   -- pages that failed their tag
```

A live directory made with a key (`encryption_key` in `db_config_t`,
`--key-file FILE`, `key=` in Python) is encrypted, and opens only with
it; one made without a key is plain, and refuses one (`DB_STATE`), so a
store is never half one and half the other. The key is any bytes, a
passphrase: it goes through PBKDF2-HMAC-SHA-256, 256,000 rounds over a
random salt (`encryption_iterations`, `--key-iterations`), and the result
seals the store's own key, 32 random bytes drawn when the store was made,
in `dsadb.keys`. A wrong key fails with `DB_DENIED` and SQLSTATE 28P01,
no key with 28000; a damaged `dsadb.keys` with `DB_CORRUPT`. Without
`dsadb.keys` the store cannot be read: back it up with the store.

Every page of `dsadb.pages`, `dsadb.wal` and the live index `dsadb.idx`
is sealed with ChaCha20-Poly1305 (RFC 8439, written in this tree, with
no library to link) under the store's key. A page of 4096 bytes takes
4128 on disk: the sealed page, its nonce (12 bytes, fresh at every
write: eight random bytes drawn at open and a counter), its tag (16) and
the generation of the key (4). The tag covers the file, the page's
number and the generation, so a page changed, torn, or moved to another
place or file fails as a damaged page does; such a page reads as bytes
that no page format accepts, the log ends there as it does at a torn
page, and `pg_stat_database.checksum_failures` counts it. The buffer
pool's heap file is sealed the same way under a key that exists only in
memory and dies with the file. Temporary files are sealed too, under the
store's key with ChaCha20 alone: each tape of a sort that spills under a
nonce of its own, and a paged writer's private transaction file in runs,
each under its own: a write below the furthest offset written (after a
savepoint's rollback, or a failed write) starts a new run, so that no
nonce ever seals two texts and no byte before the rollback is written
again.

- **A new key** (`db_rekey`, `rekey()`, `--new-key-file`) seals the same
  store key under the new passphrase and replaces `dsadb.keys` at once (a
  new file renamed over the old): no page is rewritten, and the old
  passphrase stops working.
- **Base backups** (`db_backup`, `--base-backup`) of an encrypted store
  are sealed with the same key: `dsadb.keys` goes with them, and the same
  passphrase opens them. `db_backup_with_key` (`--backup-key-file`,
  `key=`) seals a copy under a new store key behind another passphrase,
  and `--backup-plain` (`plain=True`) writes it in the clear: that is how
  a plain store becomes encrypted, an encrypted one plain, or a store gets
  a new random key. A replica made from a server's base backup (`--replica-of`)
  is sealed under its own `--key-file`, or plain without one.
- **The archive** (`--archive`, `db_set_archive`, `archive()`) of an
  encrypted store is sealed: each record's bytes under the store's key,
  with the history's identity and the record's serial, time and kind
  bound to them, and each file names the key by a check value. The
  history's directory keeps a copy of the store's `dsadb.keys`
  (`dsadb-CHECK.keys`, renewed when a new key wraps the same keys).
  Recovery (`--recover-from`, `db_recover`, `recover()`) reads the
  archive with the keys of the store it runs in, the store itself or a
  base backup that kept them; any other store (a backup under another
  key, a plain one, a replica's) reads it given the archiving store's
  passphrase (`--archive-key-file`, by default `--key-file`'s;
  `recover(..., key=)`; `db_recover_with_key`), which opens that copy.
  Without it the recovery is refused with `DB_DENIED` (28P01), and a
  record altered on disk with `DB_CORRUPT`. Archiving goes on in the last
  file only if it is sealed the same way: a history that a plain store
  began goes on in sealed files once a backup of it is encrypted.
- **What stays in the clear**: what leaves the store by request
  (`--save` snapshots, dumps, `COPY TO`), and the change stream between
  servers (use TLS). The names of the files, their sizes, and when pages
  change are visible too, and replacing a whole file, or every file,
  with an earlier copy of it is not detected; so is an archive file
  removed from the end of a history.
- **Cost.** `bench/encryption.py` here (medians of three rounds): a
  durable one-row commit took 74 µs against 49 plain, loading 200,000 rows
  in one statement 0.34 s against 0.26, reopening the store 0.08 s against
  0.06, and a paged reader's scan of them 0.094 s against 0.065; the files
  were 0.8% larger. Sealing a page takes about 12 µs (ChaCha20 8, Poly1305
  2.6), opening one as long.
- `make test-encrypted` runs the C suites, the fault cases of a live store
  and `make test-python`'s suites with every store encrypted
  (`DSADB_TEST_KEY`); an encrypted store needs about 4.5 kB more memory
  (a sealed page's buffer and the keys);
  `tests/wal_crash.c` crashes, tears and replays the log through sealed
  pages; `tests/encryption.py` checks the cipher against RFC 8439 and the
  cryptography package, changes, swaps and tears pages on disk, opens an
  archive's records with the key it unwraps from `dsadb.keys`, and reads
  the temporary files of sorts and paged transactions through `/proc` while
  they live: a plain store's hold its rows, an encrypted store's none; and
  `tests/sort_io.c` fails each stdio call of sealed sort tapes in turn.

## Compressed pages

```sh
dsadb --database /srv/main --page-compression lz4 --serve             # made with compressed pages
dsadb --database /srv/main --base-backup /srv/packed --backup-compression lz4   # an existing store, compressed
```

```python
db = dsadb.connect(live="/srv/main", page_compression="lz4")
db.backup("/backups/plain", compression="off")
```

```sql
SHOW data_compression;                                               -- lz4, or off
SELECT stored_pages, plain_pages, blocks, free_blocks, record_bytes FROM dsadb_store;
```

A live directory made with page compression (`page_compression` in
`db_config_t`, `--page-compression lz4`, `page_compression="lz4"`) keeps
its data file's pages compressed with LZ4 (the codec in this tree, as
CQL's frames use) and packed into blocks of four pages: a page that
compresses to half takes about 2 kB, eight to a block; a page of zeros
takes nothing, and one that does not compress below 3.5 kB is kept as it
is. The log stays as it was, its pages written once and recycled. A store
keeps what it was made with: a base backup copies a store compressed or
not (`--backup-compression`, `compression=`), and with
[encryption](#encrypted-stores) the compressed blocks are sealed.

Where each page is, is a map kept in the file itself, written at each
checkpoint copy-on-write beside a directory of its blocks, and named by a
superblock in one of two slots, the newer of which a reopening reads:
records and map blocks only ever go to blocks that the last durable map
does not name, and a block that a checkpoint leaves unused is free only
once the next superblock is durable. A crash anywhere leaves the store as
of one checkpoint or the next, and the log replays what came after. Each
record carries its page's number and a CRC-32, so a block that is
damaged or holds another page fails as a damaged page does. When more
than an eighth of the file is free (after VACUUM rewrote every page), the
checkpoint moves the records of the highest blocks down, makes that
durable too, and cuts the file.

A store's memory grows by the blocks it works in: a paged reader holds
the block it last read (16 kB) and the map, a writer also the block it
fills and a compression buffer. A reader keeps a map of more than one
block (a data file of over 2047 pages, 8 MB) on disk and reads a block of
it at a time, so its memory does not grow with the store; an encrypted
block is opened where it was read, with no second copy.

- **Cost.** `bench/compression.py` here (medians of three rounds,
  200,000 rows): a table of short, repetitive text rows took 4.7 MB
  against 16.2 plain (29%), and one of numbers 5.2 MB against 5.6 (92%).
  A durable one-row commit took 49 µs either way for the text table (59
  against 50 for the numbers'), a load of the rows in one statement
  0.36 s either way, reopening the store 0.073 s against 0.062, and a
  paged reader's scan 0.077 s against 0.072. A page compresses in about
  5.5 µs and opens in 4.8.
- `make test-compressed` runs the C suites, the fault cases of a live store
  and `make test-python`'s suites with every store compressed
  (`DSADB_TEST_COMPRESS`), with `DSADB_TEST_KEY` set too compressed and
  encrypted; `tests/test_pack.c` checks the store against a model through
  reopenings and 240 crashes, some in the middle of a checkpoint;
  `tests/wal_crash.c` crashes the log over compressed and sealed pages;
  `tests/compression.py` runs a compressed store beside a plain one under
  a random workload and damages blocks on disk.

## Dumps

```sh
dsadb --database ./data --dump-to backup.sql    # create a new file, no overwrite
dsadb --paged --load snapshot.db --dump-to paged.sql
dsadb --save copy.db < backup.sql                # a new database from it
```

`--dump` writes the database as SQL: roles, schemas, types, sequences,
tables and their rows, views, routines, triggers, policies, privileges
and comments, in an order a new database accepts. The command-line tool
also reads MySQL's `DELIMITER` lines, so mysqldump's routines and
triggers load. Large dumps want `--memory-limit`.

For pipelines, `--dump` still writes to stdout. Shell redirection can
truncate an existing file before dsadb runs, so use `--dump-to FILE`
for backups. The destination must be absent; existing files,
directories and symlinks are refused even if they appear while the
dump is being written. The command writes to a private 0600 staging
file (or stricter under the process umask), syncs it before linking the
complete file at the destination, removes staging, then syncs the
parent directory. Choose a trusted output directory on a local
filesystem with hard links and directory sync support. Normally a
failed write leaves no destination
or temporary bytes. Forced termination can leave a private
`.dsadb-dump-*` staging directory. If the command reports
`IO_UNCERTAIN` after publication, the destination may contain the
complete file, but the parent directory sync was not confirmed. Inspect
or restore the dump before deciding whether to repeat it at a new path.

## COPY, LOAD DATA and INTO OUTFILE

```sql
COPY orders TO '/tmp/orders.csv' (FORMAT csv, HEADER);
COPY (SELECT id, total FROM orders WHERE total > 100) TO '/tmp/big.txt';
COPY orders FROM '/tmp/orders.csv' (FORMAT csv, HEADER MATCH, ON_ERROR ignore) WHERE total > 0;
LOAD DATA INFILE '/tmp/orders.tsv' REPLACE INTO TABLE orders IGNORE 1 LINES (id, total);
SELECT * FROM orders INTO OUTFILE '/tmp/o.csv' FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"';
```

PostgreSQL's COPY in its text and CSV formats, with DELIMITER, NULL,
HEADER [MATCH], QUOTE, ESCAPE, FORCE_QUOTE, FORCE_NOT_NULL, FORCE_NULL,
ON_ERROR and ENCODING 'UTF8' (also spelled the pre-9.0 way, `WITH CSV
HEADER`), and MySQL's LOAD DATA INFILE and SELECT ... INTO OUTFILE or
INTO DUMPFILE with FIELDS TERMINATED BY, [OPTIONALLY] ENCLOSED BY,
ESCAPED BY, LINES STARTING BY and TERMINATED BY, IGNORE n LINES, REPLACE
and IGNORE. COPY ... FROM is an INSERT: columns not listed take their
defaults, generated columns compute, identity columns take the file's
values, and checks, keys and triggers apply; a row that does not
convert fails the whole file, naming its line and column, unless
ON_ERROR ignore skips it. The file is read through a window that moves
along it, `copy_rows` rows at a time (16,384 by default; 0 reads it
whole first). The INSERT takes each piece before the next is read, so a
file larger than the memory budget goes into a paged table batch by
batch (see [transactions larger than the memory
limit](paged-writer.md#transactions-larger-than-the-memory-limit)).
Values are written as PostgreSQL writes them
(booleans t and f, binary strings as \x and hex digits, arrays as
{1,2,NULL}) and read in those forms and PostgreSQL's boolean words. Only
the database owner reads and writes files; STDIN, STDOUT, PROGRAM and
the binary format are not supported.

## Import upserts

```sql
INSERT INTO stock(id, quantity, revision) VALUES (7, 3, 12)
ON CONFLICT(id) DO UPDATE
SET quantity = stock.quantity + excluded.quantity, revision = excluded.revision
WHERE excluded.revision > stock.revision;
```

Unqualified and target-qualified names read the stored row. `excluded`
reads the proposed row. Each assignment sees the same pair of rows, and
the predicate runs before assignments. FALSE and NULL skip the conflict
and contribute zero to the change count. Primary-key assignments update
the index and enforce uniqueness. A later input row sees the results of
earlier inputs. An error rolls back the full statement. With INSERT SELECT,
source placeholders precede conflict placeholders in the C binding API.

The format is specified in [snapshot-format.md](snapshot-format.md).
