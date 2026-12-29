# Indexed snapshots

Use an indexed snapshot when a read-only process needs a few rows from a
large table soon after startup. The opt-in DSIX format stores an ordinary
[DSDB data stream](snapshot-format.md) and a DSA paged B+ tree in one file.
Ordinary snapshots stay the default. For a live directory that continues
to accept writes, see [live indexed recovery](live-index.md).

## Try it

From a clean source tree with the files added to Git, run

```sh
nix build .#dsadb
./result/bin/dsadb --memory-limit 268435456 --save-indexed example.dsix -e '
  CREATE TABLE t(k INT PRIMARY KEY, payload INT);
  INSERT INTO t SELECT value, value%997 FROM generate_series(1,100000);'
./result/bin/dsadb --paged --load example.dsix --scan-stats --memory-stats -e '
  EXPLAIN SELECT payload FROM t WHERE k=97001;
  SELECT payload FROM t WHERE k=97001;
  SELECT k FROM t WHERE k>70000 ORDER BY k LIMIT 5;'
./result/bin/dsadb --paged --load example.dsix --integrity-check
```

The Python module exposes the same format.

```python
import dsadb

db = dsadb.connect()
db.execute("CREATE TABLE t(k INT PRIMARY KEY, name TEXT)")
db.execute("INSERT INTO t VALUES (7, 'Ada'), (4, 'Linus')")
db.save_indexed("names.dsix")
db.close()

reader = dsadb.connect(snapshot="names.dsix")
print(reader.execute("SELECT name FROM t WHERE k=?", (4,)))
print(reader.indexed_stats)
reader.integrity_check()
reader.close()
```

In C, export a resident database with `db_save_indexed_snapshot` outside
a transaction. Existing `db_open_snapshot_reader` and `db_open_snapshot`
recognize both formats. Use `db_indexed_stats(db, &stats)` for the tree height,
entry and page counts, and cumulative reads and probes since the reader
opened. Ordinary files and resident handles report zeroes. Reads count
page-store calls, excluding the manifest. The OS may satisfy them from cache.
Per-statement scan statistics count data pager misses during execution.

## What uses the tree

- Tables with an INTEGER or SMALLINT primary key get a key map and a
  stable row-ID map. Tables without a primary key get the row-ID map.
  A BIGINT primary key uses the ordinary range-building path. A file can
  mix these tables, views and sequences.
- Indexed tables open by reading schema pages and table descriptors. The
  reader seeks past the encoded rows and fetches 256-row block summaries
  on demand. Row-ID ranges binary-search those summaries. An exact integer
  hit decodes one row, which can span several pages. A miss can skip data
  reads entirely. MIN and MAX of the primary key or ROW_ID() on the whole
  table can use the table summary.
- `COUNT(*)` over an interval of an INTEGER primary key (`BETWEEN`,
  comparisons, equalities, with literals or parameters) counts the key
  map's runs of consecutive keys, reading no row (EXPLAIN: `PAGE RANGE
  COUNT`), while no write has changed the table; a block the interval
  covers counts from its summary otherwise, and one it covers in part
  from its ends when its keys are consecutive. Here 64 keys of 100,000
  counted in 1.1 µs, against 4.4 µs for SQLite's file and 154 µs before.
- An eligible ascending primary-key ORDER BY can stream from the key map
  with or without a LIMIT. The cursor applies remaining filters and can
  stop once it reaches a requested limit. An eligible
  equality join can probe the right table's primary key. SQL still checks
  the join predicate.
- Eligible positive IN lists, OR equalities and independent membership
  subqueries gather stable IDs, remove duplicates and visit candidates
  in physical order. SQL rechecks the original predicate. Unsupported
  bounds and large lists can fall back to a scan. Descending key sorts
  use the ordinary sort path.
- Stable IDs survive deletion gaps. A record's physical ordinal in the
  exported snapshot counts live rows only. It never substitutes for the ID.
- With `paged_secondary`, secondary indexes' columns get postings too
  ([paged secondary keys](paged-secondary.md)), and a text index's
  tsvectors postings by lexeme, which text searches read ([paged text
  search](paged-secondary.md#text-search)).

## Costs and operating limits

Opening reads the manifest, the schema and the table descriptors, not the
rows, so it costs about the same whatever the file's size. Here the
complete benchmark's tables at 100,000 rows (15.5 MB as DSIX) opened in
0.07 ms and read their first key in 0.015 ms. The same database as an
ordinary snapshot (10.2 MB) took 39 ms to open, because a reader of that
format reads every row first, at some 260 MB/s here. Reuse an open
reader where its snapshot is fresh enough, and use DSIX for readers that
open often.

A reader keeps the tree's pages in a 128th of its memory limit (32 pages
of the default 16 MiB, never more than the tree has, at least four), so
random probes stop reading and checking the same index pages again. A
streaming cursor uses two data frames. Open costs also depend on schema
size, number of tables, and any tables that need the ordinary path. Full
integrity checks intentionally read the rows and verify index contents.
The exporter measures the stream, then encodes data and index together.
This adds CPU and disk work to export.

The point maps share a single entry per run in each map when encoded row
lengths match and IDs and primary keys increase consecutively. A run ends
at a block boundary, gap, size change or out-of-order key. Permuted keys
and variable-width rows can need two B+ tree entries per row. Measure both
space and latency before choosing the format. This prototype targets the
flake's 64-bit Linux systems and requires a 64-bit unsigned long for the
tree. DSIX files require a compatible reader. Export an ordinary snapshot
for older versions.

## Checks and recovery

The writer builds a temporary file beside the destination, verifies the
tree, writes the manifest, syncs and publishes with the same rename and
directory sync as ordinary snapshots. An already open reader keeps its
original file descriptor. A directory sync failure after rename can leave
publication uncertain. Inspect the destination before retrying.

A paged open checks pages as it touches them. An unrelated damaged page
can remain undiscovered until a scan or integrity check. Run the paged
integrity check to verify tree structure, IDs, physical positions, key
maps, block summaries and table boundaries. CRCs detect accidental damage.
They do not authenticate files.

If the manifest and data region are intact and only an index page is
damaged, a resident load can read the original data and rebuild the tree.
Use a fresh destination and enough RAM for the resident load.

```sh
./result/bin/dsadb --load example.dsix --save-indexed rebuilt.dsix -e 'SELECT 1'
./result/bin/dsadb --paged --load rebuilt.dsix --integrity-check
./result/bin/dsadb --load rebuilt.dsix --save portable.snap -e 'SELECT 1'
```

A missing region, invalid manifest or damaged data page requires an intact
copy. The streaming visitor and resident import read only the DSDB region
after validating the container layout.

## DSIX v1 layout

Physical pages are 4096 bytes. Manifest and wrapper words are little-endian
unsigned 32-bit integers. Each page ends in the CRC-32 of its first 4092
bytes.

| Physical page | Contents |
| --- | --- |
| 0 | Magic DSIX, version 1, page size, data page count N, tree page count M, root, height, entry count, reserved zeroes, CRC |
| 1 through N | Ordinary DSDB pages numbered from zero in their headers |
| N+1 through N+M | Magic DSIP, zero-based tree page number, N, 4080 bytes of DSA paged B+ tree data, CRC |

Each eligible table gets four consecutive namespaces in catalog stream
order, starting at 4. The namespace forms the high 32 bits of the tree key.
Signed INTEGER keys have bit 31 flipped to preserve order. Every leaf value
contains six words. Positions point into logical 4076-byte DSDB payloads.

| Namespace | Low word | Value |
| --- | --- | --- |
| Base | 0 | Start page and offset, end page and offset, live count, ID high-water mark |
| Base | 1 | Run count, first and last live ID, min and max encoded key, zero |
| Base + 1 | Block ordinal | Page, offset, first ID, last ID, min and max encoded key |
| Base + 2 | Final ID in run | First page, offset, starting ID, starting slot, starting encoded key, byte stride |
| Base + 3 | Final encoded key in run | Same run fields as the ID map |

Lower-bound lookup finds the first run ending at or after the requested
key. A start above the target means a gap for equality. Otherwise the
distance from the start times the stride gives the byte displacement.
A zero stride represents a singleton too large for a 32-bit byte length.

## 64-bit keys

Versions 9 to 16 (the bit 8 of the version less one) index tables keyed
by BIGINT with their 64-bit keys: the signed key with its top bit
flipped. Every leaf value then has three 32-bit words followed by three
64-bit ones (36 bytes), so that the words that can hold a key (minimum and
maximum, a run's first key, a posting's row key) hold one whole. Such a
table's runs keep to one value of the key's high half, a group. Its key
namespace (base + 3) maps each group's high half to a directory entry of
two namespaces, handed out from the top of the namespace range down: the
group's runs under the low half of their final key, and in a live tree
its reverse runs under the complement of the low half of their first key;
a live tree's base + 4 maps the complement of each group's high half to
the same entry. Base + 1 keeps the table's group count under the low
word 2^32 - 1. A lookup reads the directory, then the group, going on to
the next group when the first has no run past the key.

## Posting lists

Versions 33 to 64 (the bit 32 of the version less one, beside the bit
of [paged secondary keys](paged-secondary.md#format-and-recovery)) keep
a key's postings in a stripe, when it has two or more, as entries of up
to 4,096 of them, each under its first posting's tree key. Its six
words are the list's page and offset, its number of postings and of
bytes, its last posting's slot, and 1 with the list's flags shifted left
by 8. The list's bytes are each posting's slot, position, ROW_ID and
primary key as varints of seven bits a byte, low first: the first
posting's whole, each later one's its difference from the one before
(the primary key's zigzagged). Flag 1 leaves out the ROW_IDs (each is
its slot plus one), flag 2 the primary keys after the first (they step
as the slots do) and flag 4 the same (they all are the first's). A key
with one posting in the stripe keeps an entry of six words, the last
zero. List pages are tree pages: each holds the next list page's number
plus one (zero for none) in its first word, then 4,076 bytes of lists,
a list running on into the next. A table's sixth summary word counts
its entries. Base + 1 keeps, under the low word 2^32 - 2, the table's
posting columns whose keys are each one value's, a bit for each in
posting order, in its first two words: INTEGER and DATE columns always,
a TEXT, BYTEA or lexeme column when no two of its values shared a key
within the writer's budget.

## Reproduce

```sh
nix run .#benchmark-indexed -- --repeat 7
nix run .#benchmark-indexed -- --layout permuted --repeat 7
make test-indexed
make bench-indexed BENCH_ARGS="--rows 1000 10000 100000 --repeat 7"
```

Each benchmark creates fresh files and runs a new CLI process per hit.
It alternates execution order, discards one warmup, checks each answer
and records elapsed time including startup and close. OS caches remain
warm. Output under `bench/results` includes JSONL samples and medians,
a manifest, creation time, file sizes, engine memory and an SVG chart.
These are DSADB format comparisons. They measure neither cold physical
disk latency nor steady-state prepared-query throughput.
