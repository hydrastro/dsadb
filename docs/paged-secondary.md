# Paged secondary keys

This is an experimental first part of S04. An equality, a range or an IN
list on a single indexed column can find the matching base rows directly
through the DSA paged B+ tree: an INTEGER or SMALLINT column, and a
BIGINT, DATE, TIMESTAMP, TIMESTAMP WITH TIME ZONE, DOUBLE PRECISION, TEXT
or BYTEA one ([typed keys](#typed-keys)). The setting defaults to `on`,
[posting lists](#posting-lists) of a few bytes a row; `entries` builds
a tree entry for each row, as before lists, and `off` no postings (build
option `DSADB_DEFAULT_PAGED_SECONDARY`: 1, 2 or 0). The producer's
setting decides the image and the querying connection's whether its
plans read postings; set it before preparing statements.

## Try it on a disposable snapshot

~~~sh
bin=./build/dsadb
dir=$(mktemp -d)
"$bin" --set paged_secondary=on --save-indexed "$dir/items.dsix" -e '
  CREATE TABLE item(id INT PRIMARY KEY, vendor INT);
  CREATE INDEX by_vendor ON item(vendor);
  INSERT INTO item SELECT value, value%199 FROM generate_series(1,1500);'
"$bin" --paged --load "$dir/items.dsix" --integrity-check
for mode in off on; do
  "$bin" --paged --load "$dir/items.dsix" --set paged_secondary="$mode" --scan-stats -e '
    EXPLAIN SELECT id FROM item WHERE vendor=41;
    SELECT id FROM item WHERE vendor=41 ORDER BY ROW_ID();'
done
~~~

Both queries should return the same eight IDs. The enabled plan should
include "PAGED B+ TREE USING SECONDARY KEY" and decode eight base rows.
The disabled plan should decode 1,500. These are test expectations.
A seek that would read more rows than a scan costs reads the pages
instead ([posting lists](#posting-lists)).

## Semantics

- Eligible tables already have an indexed base, with no primary key or a
  single integer primary key (or a BIGINT one, [in a wide
  index](paged-writer.md#bigint-keys)). A single-column secondary index or
  UNIQUE constraint on another integer column qualifies, and on a column of
  one of the [typed keys](#typed-keys)' types. Duplicate declarations
  share one posting per non-NULL base row. SQL equality never matches NULL.
- The planner selects one literal or parameter equality, including reversed
  operands and terms of an AND. Without one it takes an IN list of
  literals and parameters, and else a range: `BETWEEN`, `<`, `<=`, `>`
  and `>=` on one column, its two ends combined when an AND gives both.
  EXPLAIN shows "SECONDARY KEY MULTI-PROBE" and "SECONDARY KEY RANGE" for
  them. Open ends and values past 32 bits are clipped; a bound that is
  NULL or of another type at run time scans instead, and an empty range
  reads nothing. The executor checks the full predicate.
  Scans handle other types, NULL parameters, OR without a necessary
  equality, joins, active row security and conflicting access paths.
  Primary-key order and descending ROW_ID can use their existing paths.
- On a live store the cursor merges base postings and changed slots in
  physical order. The latest version wins even when it moved to another
  key, became NULL or was deleted. A newly inserted row can match a key
  that never existed in the base. The change tail keeps, for each column
  with postings, the keys of every version it recorded (its codes, a
  word each in an ordered tree), so a cursor reads only the changed slots
  whose versions held the keys it seeks, checking each row's latest
  version, and passes over the base postings of other changed slots. On
  a 200,000-row table with half its rows updated, an equality probe took
  77 ms reading every row and now takes under 1 ms, as on a clean
  table. Past a sixteenth of the memory budget the codes move to B+
  trees on the tail's private pages, as its versions do, so they cost
  pages, not memory. Should memory or a page refuse one, the table's
  codes are given up (`tail_codes_dropped` in `--scan-stats`,
  `codes_dropped` in Python's `live_tail_stats`); the cursor then reads
  every changed slot, sorting at most 4,096 of them, and scans instead
  if the list needs more than a quarter of the remaining memory budget,
  or if more than 32 slots changed and they cover over a quarter of the
  table.
- A writer with the setting enabled on a v2 base accepts ordinary
  single-column integer B-tree and hash indexes, and those on the typed
  columns the base has postings for, and composite ones whose first column
  has postings. A UNIQUE constraint or unique index on such columns also
  works, single-column or composite, including NULLS NOT DISTINCT.
  The other [paged writer restrictions](paged-writer.md) still apply.
  ON CONFLICT on tables with a secondary UNIQUE key needs a resident writer.
- Rebuild a live base with --vacuum-indexed (the setting is on by
  default). This is a real vacuum with the history and replication
  effects described in [live storage](live-storage.md). Test on a
  disposable directory. For a closed store, use one of the offline
  operations below.

## Typed keys

With `paged_secondary` on, the setting `paged_secondary_types` (on by
default; build option `DSADB_DEFAULT_PAGED_SECONDARY_TYPES`) gives these
columns postings too:

| Column | Equality and IN | Ranges | A posting's key |
|---|---|---|---|
| BIGINT | yes | yes | the value, exact within +-1,879,048,192; beyond, its 23 leading bits |
| DATE | yes | yes | the day, exact |
| TIMESTAMP, TIMESTAMP WITH TIME ZONE | yes | yes | the second since 2000 (UTC for WITH TIME ZONE), exact from 1940 to 2059; beyond, its 23 leading bits |
| DOUBLE PRECISION | yes | yes | its sign, exponent and 20 bits of fraction |
| TEXT, VARCHAR, CHAR | yes | no | a hash of its bytes (CHAR without its padding) |
| BYTEA | yes | no | a hash of its bytes |

The first column of a composite index or UNIQUE constraint gets
postings as well (of its type's kind): a predicate on it alone, or with
the other columns, reads the rows with its value, and the executor checks
the rest.

A key orders as the values do (a hash only tells equal values), but
several values can share one: the rows of a timestamp's second, of
neighbouring large BIGINTs, of nearby DOUBLEs, or two strings whose hashes
collide. The cursor reads them all and the executor checks each row
against the whole predicate, so a shared key costs reads, never answers.
An epoch-milliseconds BIGINT around 2024 shares a key with the values of
about four minutes; a timestamp after 2059 with those of four minutes
(eight after 2068, and so on).

A bound may be a literal, a parameter or a quoted string the comparison
reads as the column's type (`ts >= '2024-01-01'`): an INTEGER, BIGINT or
integral DECIMAL beside a BIGINT, a DATE beside a TIMESTAMP (its
midnight), an INTEGER, DOUBLE, BIGINT or DECIMAL beside a DOUBLE (the last
two read one key wider, and scan for an equality). A TEXT bound with a
collation of its own (`s = 'x' COLLATE "nocase"`), a TIMESTAMP beside a
TIMESTAMP WITH TIME ZONE (read in the session's zone), and other types
scan. TEXT columns with a collation or of a domain (enumerated types
among them) get no postings: their equality is not their bytes'.

An index with typed postings has DSIX/DSLI version 6 (8 with
[wide keys](paged-writer.md#bigint-keys)); the writer takes it at the
first table with such a column or a composite key, so an image without
one keeps versions 2 and 4. Readers that predate version 6 reject it: build with the setting
off (`--set paged_secondary_types=off`) for them. Offline compaction and
index rebuilds follow the setting like `paged_secondary`.

[Paged maps](integer-maps.md) index their deadline column this way: with
`CREATE INDEX ON cache(expires)` and `paged_secondary`, a sweep on a
paged table reads the expired rows' postings rather than every row.

`make bench-paged-typed` builds a paged table of a million events with
four typed indexes and answers four queries with the postings and by a
scan of the same table (best of five, here):

| query (1,000,000 rows) | scan ms | postings ms | speedup |
|---|---:|---:|---:|
| one hour of a TIMESTAMP (3,600 rows) | 217.6 | 1.69 | 129x |
| one user (TEXT =, 200 rows) | 141.2 | 0.56 | 252x |
| a DOUBLE range (270 rows) | 197.3 | 0.22 | 891x |
| a BIGINT IN list (3 rows) | 402.8 | 0.10 | 4241x |

`tests/paged_typed.py` compares random equalities, IN lists and ranges on
every type, with keys crowded at the edges above, typed and untyped
literals and parameters, with a resident copy, through the postings and
after random paged writes, rollback, checkpoints, reopening and
compaction, and checks the versions and the columns without postings.

## Text search

With typed keys, a text index (`CREATE INDEX ... USING GIN
(to_tsvector(...))`, or of `setweight` or `strip` of one) is posted by
lexeme: each row's tsvector once under each of its lexemes, a hash of the
lexeme's bytes as a TEXT key's. A text search on the index's expression,
its query fixed for one run (a literal, a parameter, `to_tsquery`,
`plainto_tsquery` and the like of them), plans `PAGED B+ TREE USING TEXT
POSTINGS`. Each run reads the query as `@@` does and takes a cover of it:
lexemes one of which every row it matches holds, with the fewest
postings, as the index counts them: a lexeme's own, the rarer side's
under AND or a phrase, both sides' under OR. The cursor reads those
lexemes' rows in physical order, each once, merged with a live tail's
changed rows that held one of them, and the WHERE decides each, so a
shared hash costs reads, never answers. A query with no cover (a NOT
alone, a prefix `w:*`, an OR with a side of neither), or one whose cover
holds a quarter of the table's rows, reads the pages instead; a query of
no lexemes reads nothing. A row's check reads the tsvector the index
keeps rather than making it again from the document, paged or not.

Here, over a paged snapshot of 20,000 documents of 5 to 25 words drawn
from 400 with Zipf's weights (best of seven):

| search | scan ms | postings ms | speedup |
|---|---:|---:|---:|
| a rare lexeme (109 rows) | 31.7 | 0.77 | 41x |
| it AND a common one (69 rows) | 36.4 | 1.09 | 34x |
| two rare lexemes, OR (208 rows) | 38.5 | 1.20 | 32x |
| a phrase of two (no row) | 37.5 | 0.58 | 64x |

The scan itself takes 32 ms where it took 174 ms making each row's
tsvector again.

Each lexeme of each row is a posting. In [posting lists](#posting-lists)
the 242,698 lexemes of these 20,000 rows made a 6.9 MB image, built in
100 ms, against 6.2 MB (40 ms) without postings and 7.4 MB (45 ms) with
a TEXT key for each row; as entries (`paged_secondary = entries`),
about 60 bytes each, they made 21.0 MB (1.8 s). The
setting `paged_text_postings` (on by default; build option
`DSADB_DEFAULT_PAGED_TEXT_POSTINGS`) chooses: off, or with
`paged_secondary_types` off, the column keeps one TEXT key for each
tsvector, as before, and text searches read the pages. An index with
lexeme postings has DSIX/DSLI version 17 or later, which older readers
reject. Offline compaction and index rebuilds follow the setting like
`paged_secondary_types`. `tests/paged_text.py` compares random
queries (lexemes, AND, OR, phrases, NOT, prefixes, empty and NULL ones)
with a resident copy on a snapshot and a live store, through inserts,
updates and deletes in the tail, reopening, compaction and the integrity
check, and checks the plan and that a rare lexeme's search reads a tenth
of the pages a scan does or fewer.

## Posting lists

With `paged_secondary = on` a key's postings in a stripe are one tree
entry, which names a list of them on the index's pages: each posting's
slot, place in the data, ROW_ID and primary key, as differences from
the posting before, so a few bytes each (and no ROW_ID or primary key
when the slots give them). A list holds up to 4,096 postings; a key
with one posting in the stripe keeps its entry of six words. The writer
gathers a table's postings as it writes the rows, in up to a quarter of
its memory budget (sorted runs past it go to temporary files, merged
after), and writes the lists in key order. `paged_secondary = entries`
writes a tree entry of about 55 bytes for each posting, as images
before posting lists, which older readers read.

A million rows here, with an INTEGER column of 77 values and a TEXT
column of 5,000, both indexed (best of two):

| postings | build ms | store MB | of it, the index |
|---|---:|---:|---:|
| none (`off`) | 133 | 24.1 | 1.2 |
| lists (`on`) | 567 | 37.9 | 15.0 |
| entries | 11,251 | 134.4 | 111.5 |

SQLite's file of the same table and indexes takes 45.7 MB.

A seek counts its postings first, a list by its entry's words without
reading it. When they are more rows than a scan would read in the time
the seek reads them, the statement scans instead: a row read through
its posting costs about four of a scan's, and both test the WHERE on
the rows they read (build options `DB_SEEK_ROW_COST`, 24, and
`DB_SCAN_ROW_COST`, 6, in a WHERE instruction's cost; a predicate the
fast filters take costs three a term). On the table above (best of
five; EXPLAIN shows the plan, the run decides):

| query | scan ms | with postings ms |
|---|---:|---:|
| `sum(id)` where n = 5 (12,987 rows) | 48.6 | 7.13 |
| where n < 40 (519,481 rows) | 49.5 | 50.0, a scan |
| where the TEXT is one user's (200 rows) | 81.9 | 0.22 |
| where n IN thirty values (389,610 rows) | 59.0 | 59.0, a scan |

## Counts

With posting lists, a `COUNT(*)`, or a COUNT of ROW_ID or of a NOT NULL
column, of a statement whose WHERE is one equality, one range (an end
each at most) or one IN list of a posting column, or one
[text search](#text-search), and which joins, groups and aggregates
nothing else, counts postings rather than reading rows: a list by its
entry's words. An INTEGER or DATE key is its value, so its count is the
postings'. A TEXT, CHAR or BYTEA key, and a lexeme's, is a hash: the
writer keeps the values each key of a column had (in an eighth of its
memory budget, shared by the columns) and marks the column exact when
no two shared a key. An equality or a lexeme on an exact column reads
its first posting's row to tell whether that value is the query's.
BIGINT, TIMESTAMP and DOUBLE keys, which can be several values', an IN
list of hashes, a column past the writer's budget or with a shared key,
a live store's tail and deleted rows count through the rows, as before.

On the table above, against SQLite with the same indexes (best of 200,
each through Python):

| count | dsadb µs | SQLite µs |
|---|---:|---:|
| where n = 5 (12,987 rows) | 6.3 | 258.8 |
| where n < 40 (519,481 rows) | 42.1 | 11,313.2 |
| where n IN (3, 9, 27) (38,961 rows) | 17.8 | 761.3 |
| one user (200 rows) | 9.7 | 8.0 |
| a user who is not there | 5.3 | 3.3 |

A rare lexeme's text search on the documents of [text
search](#text-search) counts in 6.7 µs, where SQLite's FTS5 takes 12.1.
`tests/paged_typed.py` and `tests/paged_text.py` compare such counts,
and the statements around them, with a resident copy, and check that
they read no row or one.

## Live edits

~~~sh
"$bin" --database "$dir/live" --load "$dir/items.dsix" --set paged_secondary=on --vacuum-indexed
"$bin" --database "$dir/live" --paged-write --set paged_secondary=on -e '
  BEGIN;
  UPDATE item SET vendor=500 WHERE id=41;
  DELETE FROM item WHERE id=240;
  INSERT INTO item VALUES(2000,41);
  COMMIT;'
"$bin" --database "$dir/live" --paged --set paged_secondary=on --scan-stats -e '
  SELECT id FROM item WHERE vendor=41 ORDER BY ROW_ID();'
~~~

The last query should return seven IDs, ending in 2000. It decodes six
unchanged rows and two live versions. The cursor reads every changed
nondeleted slot, even on a miss. Large deltas can make this expensive.

Before staging an INSERT or UPDATE, the writer skips unchanged UNIQUE
columns. For each changed column it checks for duplicates among the
proposed rows, then removes keys already owned by those same slots.
A swap or cycle that introduces no new key needs no validation. The new
keys of a column the base has postings for (a composite key's: its first
column's) are looked up through them (`paged_unique_probes`, on by
default; build option `DSADB_DEFAULT_PAGED_UNIQUE_PROBES`): the cursor
reads the latest version of each row whose posting code is a new key's,
the changed slots and earlier pending changes among them, and compares
it exactly, so a check reads a few rows rather than the table: an
INSERT staged a batch at a time no longer reads every earlier batch's
rows for each new one (300,000 rows with a UNIQUE column, batched, took
0.9 s, where they took 2.0 s; under 48 MiB, 1.5 s instead of 2.2 s).
A NULL key of a NULLS NOT DISTINCT constraint has no posting, and a
cursor needs memory for a stripe's postings and the tail's codes or few
enough changed slots (as for reads above): the remaining sets share one
pass over the visible rows, the only check with the setting off. A
table that was empty when its base was built has postings of no rows,
so a paged writer can fill it: its rows' keys come from the tail's
codes (300,000 rows with a UNIQUE column into an empty base took 1.1 s,
where every batch read the earlier ones in 2.0 s). On memory pressure
the writer retries in smaller groups before staging. At worst it checks
one constraint at a time.

`python3 bench/paged_unique.py --rows 100000` checks row counts and
measures unrelated updates, swaps, fresh keys and inserts with the
lookups and with the scan: on 200,000 rows here a fresh key took 2.6 ms
looked up and 29 ms scanned, each including a process start.
`tests/paged_unique_probes.py` runs random inserts, moves, swaps, cycles
and deletes with frequent violations and colliding codes on BIGINT,
TEXT, TIMESTAMP, DOUBLE and INTEGER keys, with lookups, with the scan
and on a resident copy, which must agree on every outcome and row.

Pinned readers keep the previous generation. Rollback restores the
existing slot map, and reopen rebuilds it from the log.

## Offline builds

The default build writes posting lists when the setting is omitted,
whatever the previous index was: pass `--set paged_secondary=off` (v1)
or `entries` on **each** maintenance invocation that should write
another format. Every version remains readable. The on-disk header
selects the input layout independently of the requested output.

~~~sh
"$bin" --database "$dir/live" --rebuild-live-index --set paged_secondary=on
"$bin" --database "$dir/live" --paged --set paged_secondary=on --integrity-check
~~~

Rebuild requires an existing compacted base. It can replace a missing
sidecar and keeps later committed edits as a replay tail. It leaves the
serial alone. Pass `--set paged_secondary=off` to rebuild in v1 format.

To fold changes into a new base or migrate an older store, choose
[offline compaction](paged-writer.md#offline-migration-and-compaction).
This advances the serial and requires space for both generations.
Include the archive option if the store uses one.

~~~sh
"$bin" --database "$dir/live" --compact-paged --set paged_secondary=on
"$bin" --database "$dir/live" --paged --set paged_secondary=on --integrity-check
~~~

Python exposes the keyword-only argument `paged_secondary` on
`dsadb.rebuild_live_index` and `dsadb.compact_paged`: True or `"on"` for
posting lists, `"entries"`, False or `"off"` for v1, or None for the
build default. In C, call `db_config_init(&config)`, then set
`config.paged_secondary` to 1, 2, 0 or the default -1. This initializes
the setting on ordinary connections as well. The size-aware C entry
points still accept older configurations.

## Format and recovery

The setting selects DSIX/DSLI version 2 for new indexed output: 4 when
the index holds a table keyed by BIGINT ([the wide
layout](paged-writer.md#bigint-keys), 3 without the setting), 6 and 8
with [typed keys](#typed-keys), 17 and later with [lexeme
postings](#text-search), and 33 to 64 with [posting
lists](#posting-lists) ([their layout](indexed-snapshots.md#posting-lists)),
the default; with the setting off, version 1. DSDB
rows, DSDL records and WAL bytes are unchanged. All versions open with
either setting in the new reader. Old binaries
reject a v2 snapshot and ignore a v2 live sidecar. Keep the old image until
validation succeeds. To export for an old binary, use the new reader to
load the snapshot in resident mode and save a new one with the setting off.

Each indexed table keeps its existing four namespaces (five for live data).
The v2 reader derives the list of eligible columns in base schema order.
The sixth table-summary word counts non-NULL postings across columns
(a tsvector's, one for each lexeme, or one under key 0 for text that is
no tsvector, which every text search reads), or with posting lists
their entries.
Each column adds a contiguous namespace range. Split the physical slots
into stripes of width W, the next power of two covering the row count,
capped at 65,536. In each stripe the 64-bit key consists of the namespace
base shifted by 32 bits plus the sign-adjusted value times W plus the slot
offset. The stripe reserves W high words. This separates duplicate values
even when ROW_IDs are sparse. Each posting stores the page, offset, ROW_ID,
physical slot, encoded primary key and a reserved zero. Namespace exhaustion
or too many entries fails the build with DB_LIMIT.

The iterator seeks once per stripe and streams duplicate slots in physical
order. Cursor memory is independent of the match count. A range or an IN
list reads each stripe's postings within its intervals (seeking from the
root for each interval, then stepping on, over the namespaces of keys
without postings too) and sorts them by slot, so the rows still come in
physical order and merge with a live tail's changes.
That buffer holds at most a stripe's width of postings (48 bytes each);
when the memory budget cannot spare four times that, the statement scans.
A range that matches most of the table reads more pages through the index
than a scan would: with posting lists it scans. A probe validates
the target bookmark and the actual row. The integrity check recomputes
every expected posting and compares the total to the manifest. Missing
postings can cause false misses before a full check, as with other derived
indexes. Use the existing [recovery procedures](live-index.md) if a check
fails. No independent publication or transaction log is introduced.

## Verification

~~~sh
make test-postings
nix run .#benchmark-paged-unique -- --rows 100000 --repeat 7 > unique.json
nix develop -c make test-paged-secondary
nix flake check
nix run .#benchmark-paged-secondary -- --rows 100000 --repeat 5 --live-edits 16 > secondary.json
~~~

The standalone C test needs only a C89 compiler. The database test compares
a forced scan and the optimized path against resident execution, including
rollback, later commits, reopen, sparse IDs and a changed value with a valid
CRC. The benchmark verifies every ID and the decoded-row counts. It reports
v1/v2 file sizes and build times, raw counters and median hit and miss times
using the same v2 file, alternating order after warmup. Each timing includes
process startup and open. The OS page cache is shared. The optional live run
also verifies moved keys, remaining base hits and misses after WAL replay.
The embedded suite injects allocation failures during scans and writes.
It also interrupts v2 snapshot publication, indexed live vacuum, offline
rebuild, compaction, and paged commits with and without a private spill.
On reopen it checks both the superseded and newly visible keys. These
process-exit tests keep kernel buffers intact. Full power loss with torn
writes to the v2 sidecar is a separate failure model.
Persistent delta trees, online rebuild, postings on a composite key's
other columns, ranges on TEXT, and keys on NUMERIC, TIME and collated
TEXT columns remain open.
