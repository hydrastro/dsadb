# Snapshot format 1

A snapshot is a complete image of an in-memory database on a local POSIX
filesystem. The C89 codec uses DSA's two-frame pager, POSIX page store and
IEEE CRC-32. The database allocator accounts for the codec's heap usage.
The SQL loader reconstructs the full working set in memory. The sequential
visitor retains the schemas and one decoded row.

## Page layout

Every page is exactly 4096 octets. All multi-byte integers use little-endian
order. Offsets below are relative to the beginning of each page.

| Offset | Size | Meaning |
| --- | --- | --- |
| 0 | 4 | ASCII `DSDB` |
| 4 | 4 | Unsigned format version, currently 1 |
| 8 | 4 | Unsigned zero-based page number |
| 12 | 4 | Unsigned payload byte count, 1 through 4076 |
| 16 | 4076 | Payload followed by zero padding on the last page |
| 4092 | 4 | IEEE CRC-32 of the preceding 4092 bytes, as returned by `ds_crc32(0, page, 4092)` |

Every page before the last uses all 4076 payload bytes. Concatenating the
used bytes forms one stream. Every field may cross a page boundary. An empty
database contains one page with a four-byte table count of zero. The decoder
requires the stream to end immediately after the final table. A file must
contain 1 through 4,294,967,295 complete pages.

## Catalog and rows

| Record | Fields in stream order |
| --- | --- |
| Database | Unsigned 32-bit table count, followed by that many tables |
| Table | Name, width byte, column definitions in declaration order, literal defaults, unsigned 32-bit live row count, optional ID high-water mark, rows |
| Name | One-byte length (1–63), followed by exactly those name bytes, with no embedded NUL |
| Column | Name, one-byte type, one-byte flags, optional type parameters |
| Row | Optional unsigned 32-bit row ID, then one cell per declared column in declaration order |
| Cell | One-byte presence flag. Zero ends a NULL cell. One introduces the typed value |

The low seven bits of the width byte contain the number of columns (1–64).
Bit 7 signals an explicit ID block. When set, the row count is followed by
the highest issued ID (u32). Each row begins with a positive u32 ID. IDs
must strictly increase and must be at most the high-water mark. An empty
table can retain a positive high-water mark after deletion. When bit 7 is
clear, IDs are implicit from 1 through the live row count. The writer emits
the implicit encoding whenever these sequences coincide. Readers before
0.16.0 reject the flagged width. A legacy image carries no information about
identities of rows deleted before the image was written.

Type codes are 1 for INTEGER, 2 for BOOLEAN and 3 for TEXT. An INTEGER is a
32-bit two's-complement value on disk. BOOLEAN uses one byte, zero or one.
TEXT uses an unsigned 32-bit byte length followed by those bytes, including
any embedded NULs. An empty TEXT has presence one and length zero.

Column flags are 0 for nullable, 1 for NOT NULL and 3 for an INTEGER PRIMARY
KEY. A table contains 1–64 columns and at most one primary key. Names are the
resolved names from the SQL catalog. The decoder checks schema consistency,
nullability, duplicate names and duplicate primary keys. It reconstructs the
row directory and hash index from the rows. Table enumeration order is
unspecified.

## C API and publication

`db_save_snapshot(db, path)` writes a private temporary file in the same
directory. It flushes all DSA pager frames, syncs the file, closes the store,
renames the temporary file over the destination, then syncs the containing
directory. The replacement file has the private permissions of `mkstemp`.
A process exit before rename can leave a `.dsadb-*` temporary file. Readers
open the named snapshot. Simultaneous successful saves to one name publish
in rename order. Applications coordinating updates across instances need to
serialize their full load/modify/save sequence.

| Outcome | Meaning |
| --- | --- |
| `DB_OK` from save | The file and containing directory acknowledged sync |
| Save error before rename | The previous destination is preserved |
| `DB_IO_UNCERTAIN` | Rename succeeded and the new image is visible. Directory sync failed, so post-crash publication is uncertain |
| `DB_NOT_FOUND` from open | The requested path does not exist |
| `DB_CORRUPT` | File length, checksum, record structure or schema/data checks failed |
| `DB_FORMAT` | A checksummed page declares an unsupported version |
| `DB_LIMIT` or `DB_NOMEM` | Host/configured limits or allocation prevented the operation |

`db_open_snapshot(config, path, &db)` reads a regular file through a single
descriptor. It returns a new, independent database after the entire image
validates. Failure leaves the output handle NULL. Later SQL statements
modify memory. A subsequent explicit save publishes a new image. Local
filesystem rename and sync semantics determine crash behavior. The tests
exercise short writes, sync/rename failures and process exits. The live database
uses a separate DSA WAL and change-page format. Snapshot export from a live
handle requires a completed transaction. [Live storage](live-storage.md)


### VARCHAR column extension (0.10.0)

On TEXT columns flag bit 2 (value 4) adds a little-endian four-byte unsigned
bound after the flags. Zero means unbounded VARCHAR, and positive bounds up
to 2147483647 count Unicode scalar values. Readers validate UTF-8 and bounds
while decoding rows. Legacy column definitions have this bit clear. Earlier
readers reject schemas carrying this bit. WAL schema records and compacted
tables use the same column encoding.


### Fixed-width character and small integer extensions (0.11.0)

On TEXT, flag value 8 selects CHAR and adds a four-byte unsigned width
from 1 through 2147483647. Row text includes the padding bytes. Decoding
checks UTF-8 and requires exactly the declared number of Unicode scalar
values. Flags 4 and 8 are mutually exclusive.

On INTEGER, flag value 16 selects SMALLINT. Each present value uses two
little-endian bytes in signed two's-complement representation. The flag can
be combined with nullability and primary-key flags. Snapshot and WAL replay
use the same schema and value codecs. Older readers reject these new column
flags. Tables using earlier declarations keep their original byte layout.


### Exact numeric types (0.12.0)

Type 4 is BIGINT. A present cell contains eight little-endian bytes in
signed two's-complement representation. Type 5 is DECIMAL. The column
flags are followed by one precision byte and one scale byte. A present
cell contains one sign byte (zero or one) and ceil(precision/2) unsigned
base-100 coefficient bytes, least significant pair first. Zero has sign
zero. WAL records use the same encoding. Older readers reject new types.


### Column defaults (0.14.0)

Column flag 32 indicates an explicit literal default, including DEFAULT
NULL. After all column definitions, each flagged column contributes one
ordinary typed cell in declaration order. The table's row count follows
these defaults. Unflagged schemas retain the prior layout. Reading the
default extension requires 0.14.0. Snapshot, WAL schema and compaction
records all use this encoding.


### Temporal types (0.15.0)

Column types 6, 7 and 8 denote DATE, TIME and TIMESTAMP. TIME and
TIMESTAMP add one fractional-precision byte after the flags (0 through 6).
A present DATE stores one little-endian u32 day ordinal, with 0001-01-01
as zero and 9999-12-31 as 3652058. A present TIME stores seconds since
midnight and fractional microseconds in two little-endian u32 fields.
A TIMESTAMP stores the ordinal followed by both time fields. The reader
validates each range and the fractional precision declared by the column.

Flag 64 selects the matching UTC statement clock as the column default.
It is mutually exclusive with flag 32 and occupies no literal-default
payload. The type identifies which clock to use. Committed rows contain the
actual timestamp selected by the writer, including in WAL records. Older
schema encodings retain their original byte layout.


### CHECK constraints (0.46.0)

Bit 128 of the first column's flag byte announces a CHECK section, written
after the literal defaults and before the row count: a u32 count from 1 to
64, then for each constraint its name (one length byte and 1 to 63 bytes)
and a u32 length from 1 to 1,048,576 followed by the SQL source of the
expression, without NUL bytes. Names are unique within a table. The bit is
invalid on other columns, so older readers reject such a schema. Snapshot
and WAL table images, including CREATE records, use the same layout.

### Approximate numbers (0.45.0)

Column type 9 is DOUBLE PRECISION. It has no type parameters. A present
cell contains the eight bytes of an IEEE 754 binary64 value, least
significant byte first. The value must be finite and decoders reject NaN
and infinities as corrupt. Literal defaults, WAL row images and compacted
tables use the same encoding. Older readers reject the new type code.
