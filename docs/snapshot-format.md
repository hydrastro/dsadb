# Snapshot format 1

A snapshot is a complete image of an in-memory database on a local POSIX
filesystem. The C89 codec uses DSA's two-frame pager, POSIX page store and
IEEE CRC-32. The database allocator accounts for the codec's heap usage.
The SQL loader reconstructs the full working set in memory. The sequential
visitor retains the schemas and one decoded row.

An optional [indexed snapshot](indexed-snapshots.md) embeds the pages
described here in a DSIX container with its own manifest and B+ tree.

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


### PostgreSQL types kept as text

On TEXT (or an array of TEXT), flags 4 and 8 together mark a column of a
PostgreSQL type kept as text: one byte follows where a width would, 1
for uuid, 2 for json, 3 for inet, 4 for cidr, 5 for macaddr, 6 for
macaddr8, 7 for int4range, 8 for int8range, 9 for numrange, 10 for
daterange, 11 for tsrange, 12 for tstzrange, and 13 to 18 for their
multiranges in the same order (int4multirange to tstzmultirange). Its
cells are TEXT cells holding the type's normal form; the column has no
width. A range or multirange column's collation is its type's and is
not written. Table records, WAL
column records and compacted tables use the encoding alike. Earlier
readers reject a table record that has both flags.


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
as zero and 9999-12-31 as 3652058; 3652059 is `infinity` and 0xFFFFFFFF
`-infinity`, with zero time fields. A present TIME stores seconds since
midnight and fractional microseconds in two little-endian u32 fields.
A TIMESTAMP stores the ordinal followed by both time fields. The reader
validates each range and the fractional precision declared by the column.

Flag 64 selects the matching UTC statement clock as the column default.
It is mutually exclusive with flag 32 and occupies no literal-default
payload. The type identifies which clock to use. Committed rows contain the
actual timestamp selected by the writer, including in WAL records. Older
schema encodings retain their original byte layout.


### System-versioned tables (0.84.0)

No new records. A system-versioned table's row start and row end columns
are generated columns (bit 25) whose texts are `ROW START` and `ROW END`;
its kept versions are an ordinary table named `name$history` with the
same columns and no keys. Readers before 0.84.0 load both, but cannot
prepare statements that write the versioned table.

### Application-time periods (0.82.0)

Bit 29 of the constraint count word announces the table's application-time
period, written after the INTEGER primary key's name: the period's name,
then one byte for the start column's number and one for the end column's.
Readers check that both are columns of the table, distinct, NOT NULL, both
DATE or both TIMESTAMP of one fractional precision, and that no column has
the period's name. Bit 3 of a UNIQUE entry's flag byte (table records and
WAL tag 13) marks a WITHOUT OVERLAPS key, whose stored columns are the key
columns without the period; it excludes bit 1 (an index), and the table
must have a period. Readers do not recheck the rows' periods. Older
readers reject both bits.

### Primary keys (0.81.0)

Bit 2 of a UNIQUE entry's NULLS NOT DISTINCT byte (in table records and
WAL tag 13) marks the table's primary key; it excludes bit 1 (an index).
Readers check that a table has at most one primary key, counting an
INTEGER PRIMARY KEY column, and that the key's columns are NOT NULL; WAL
replay also checks that no stored row holds NULL in them, and makes the
columns NOT NULL. Bit 28 of the constraint count word announces the
INTEGER primary key's declared name, written as a name after the indexes;
the table must have an INTEGER primary key column. Older readers reject
both.

### Assertions (0.77.0)

A view record whose text starts with `ASSERTION ` is an assertion: then
`NOT DEFERRABLE`, `DEFERRABLE INITIALLY IMMEDIATE` or `DEFERRABLE
INITIALLY DEFERRED`, then ` CHECK (`, the condition and a closing
parenthesis. Its one column, `holds`, is BOOLEAN. Readers reject other
forms; readers before 0.77.0 load it as a view that fails when used.

### Procedures (0.98.0)

No new records. A procedure is a catalog entry like a function: a table
record whose view text is `PROCEDURE (parameters) characteristics body`,
read again by every CALL, with one BOOLEAN column named `procedure`.

### Roles and privileges (0.97.0)

No new records. Roles, role authorizations and privilege grants are the
ordinary tables `.roles` (name, creator), `.members` (role, grantee,
grantor, admin) and `.grants` (grantee, grantor, kind `T`/`S`/`D`/`F`,
object key, column or NULL, privilege name, grantable), written and read
like any table; a name starting with `.` marks a table SQL cannot name.
A database without them has no roles and no grants.

### Arrays and multisets (0.96.0)

Column type 64 + t is an array of type t and 96 + t a multiset of type t.
The element type's parameters (length, precision and scale, fractional
precision, interval qualifier) follow as they would for a column of type
t, then a u32 maximum cardinality (0 for none, at most 1,048,576), then
the domain, if any. A present cell is a u32 byte length and the value's
encoding: a little-endian u32 element count, then for each element a tag
byte (0 NULL, 1 a value, 2 a fixed-length CHARACTER value) and the value:
8 little-endian bytes for INTEGER and BOOLEAN; a sign byte, a scale byte
and 19 base-100 digit pairs for BIGINT, DECIMAL and intervals; 8 IEEE
bytes for DOUBLE PRECISION, with negative zero written as zero; u32 day,
second and microsecond words for datetimes, then the zone displacement
plus 32,768 as a u16 for zoned ones; a u32 length and the bytes for
character and binary strings. A multiset's elements are in ascending
order, NULLs first. Readers check that the encoding decodes to exactly its
length with valid elements. ADD COLUMN and SET DATA TYPE records (tags 9
and 11) use the same column layout. Older readers reject the type codes.

### Domains (0.75.0)

A column of a domain sets bit 7 (value 128) of its type byte. After the
column's type parameters come the domain's name and one byte: 1 when the
column's default is the domain's (the column then has a default), else 0.
The default is written as usual; readers take the domain's current
default instead once all records are read. Snapshot and WAL table images
and the ADD COLUMN record (tag 9) use this layout, so tag 9's cell is the
value existing rows received. A domain is a view record whose text starts
with `DOMAIN `: the data type, then optionally ` DEFAULT ` and the
literal, ` NOT NULL`, and for each constraint ` CONSTRAINT "name" CHECK
(condition)`, for example `DOMAIN INTEGER DEFAULT 1 CONSTRAINT "pos_check"
CHECK (VALUE > 0)`; its one column, `value`, has the type's code. Readers
check that the definition parses, that its type matches the column's code,
and that every column names a domain. Older readers reject the type bit
and load a domain as a view that fails when used.

### Intervals (0.68.0)

Column types 10 (INTERVAL YEAR TO MONTH) and 11 (INTERVAL DAY TO SECOND)
are followed by two bytes: the qualifier (start field × 16 + end field,
with YEAR = 1 through SECOND = 6) and the fractional seconds precision. A
cell is a sign byte and, little-endian in base 100, 5 pairs of months or
10 pairs of microseconds.

### Deferrable UNIQUE keys

Bit 4 of a UNIQUE entry's flag byte (table records and WAL tag 13) marks
a DEFERRABLE key, and bit 5 an INITIALLY DEFERRED one, which needs bit 4.
Neither goes with bit 1 (an index). A deferrable PRIMARY KEY on one
INTEGER column is stored as a UNIQUE entry with bits 2 and 4. Older
readers reject both bits.

### INCLUDE columns of UNIQUE keys

Bit 6 of a UNIQUE entry's flag byte (table records and WAL tag 13) marks
a key with INCLUDE columns: after its column positions come a count byte
(1 to 64) and the INCLUDE columns' positions, each below the table width
(they may repeat, and may be key columns too). A PRIMARY KEY on one
INTEGER column with INCLUDE columns is stored as a UNIQUE entry with bits
2 and 6. Older readers reject the bit.

### EXCLUDE constraints

Bit 7 of a UNIQUE entry's flag byte (table records and WAL tag 13) marks
an EXCLUDE constraint. It needs bit 3 (checked after writes, no map) and
goes with neither bit 0 nor bit 2. After the key's column positions and
any INCLUDE columns come one operator byte for each column (1 `=`, 2
`<>`, 3 `&&`, 4 `-|-`) and a method byte, 1 + the index method (1 btree,
3 gist, ...). Older readers reject the bit.

### Deferrable foreign keys (0.63.0)

Bit 7 of a foreign key's action byte (in table records and WAL tag 13)
marks it DEFERRABLE; one more byte follows, 1 for INITIALLY DEFERRED, else
0. Older readers reject the bit.

### Indexes (0.61.0)

Bit 27 of the constraint count word announces secondary indexes, written
after the foreign keys: a count byte (1 to 32) and, for each index, its
name, a column count byte and the column positions (distinct, below the
table width). Readers rebuild the chains from the rows. Bit 1 of a UNIQUE
entry's NULLS NOT DISTINCT byte marks a unique index (CREATE UNIQUE INDEX).
WAL tags 13 and 14 take kind 3 for plain indexes: name, then for tag 13 the
column count and positions. A plain index created or dropped on a table
created in the same transaction has no record of its own. Older readers
reject the bit, the flag and the kind.

A table created in the transaction that commits is written by its CREATE
record (tag 1) as the transaction leaves it: its columns with their
final names when the transaction changed or renamed them (no ADD, DROP
or ALTER COLUMN record, tags 9 to 11, 15 and 21, nor RENAME COLUMN
record, tag 7, follows for it), its integer key and identity, and the
constraints it was created with that remain. A constraint added after
the CREATE has its record (tag 13), and so does a DROP of one (tag 14).
An ALTER COLUMN record gives the column as the change left it, so later
changes of the same transaction do not alter it.

WAL tag 22 renames a constraint or index: the table's name, the kind
byte (0 CHECK, 1 UNIQUE, 2 FOREIGN KEY, 3 index, 5 the table's INTEGER
key), the old name and the new one (the key's new name twice when it had
none of its own). Replay renames the constraint of that kind and old
name; none so named is a rename an earlier record of the transaction
already carries, and leaves it. Older readers reject the tag.

### Index structures (1.8.0)

Bit 31 of the constraint count word (so the word's top byte may now reach
255; bit 31 requires bit 27) announces each index's structures, written
after the collated columns: for every index of bit 27's list, in order, a
u32 map spec, a u32 order spec and a method byte (0 btree, 1 hash, 2 gist,
3 gin, 4 brin, 5 spgist, 6 hnsw, 7 ivfflat, 8 rtree). A spec packs a kind
in its low 4 bits and three 7-bit parameters above (0: the kind's
default): maps 0 swiss, 1 robin_hood, 3 open (the only ones an index
takes); orders 0 auto, 1 array, 2 ab, 3 weight_balanced, 4 randomized, 5
treap, 6 avl, 7 chromatic, 8 none. Readers reject a spec that does not
read back as itself. The bit is written only when some index of the
table has other structures than the defaults (all three values 0), so
earlier readers open a database whose indexes all have them. WAL tag 13
of such an index sets 16 in its kind byte (3 | 16) and writes the same
nine bytes after the column positions; earlier readers reject it.

### Constraint changes in the WAL (0.60.0)

Tag 13 adds a constraint and tag 14 drops one: the table name, a kind byte
(0 CHECK, 1 UNIQUE, 2 FOREIGN KEY) and the constraint name. Tag 13 then
carries the definition in the layout of the constraint section: for CHECK
a u32 length and the source; for UNIQUE the NULLS NOT DISTINCT byte, the
column count and the column positions; for FOREIGN KEY the parent name,
the column count, the child and parent column positions and the action
byte. Replay checks the stored rows against an added UNIQUE (a duplicate
is corruption) but not against CHECK or FOREIGN KEY. Parent names and
parent column positions in tag 13, and in CREATE TABLE records, are those
the parent had when the record's statement ran: later renames and DROP
COLUMNs of the same transaction replay after it. Older readers reject both
tags.

### Foreign keys (0.59.0)

Bit 26 of the constraint count word announces foreign keys, written after
the generated column entries: a count byte (1 to 16) and, for each
constraint, its name, the parent table name, a column count byte (1 to the
table width), the child column positions, the parent column positions and
an action byte (bits 0-2 ON DELETE, bits 3-5 ON UPDATE: 0 NO ACTION,
1 RESTRICT, 2 CASCADE, 3 SET NULL, 4 SET DEFAULT; bit 6 MATCH FULL). The
parent name is the parent's name when the record was written; in a WAL
CREATE TABLE record it is the name the parent had when the child was
created, before any later rename of the same transaction. Readers bind a
parent present in the catalog at once and the rest after the snapshot or
log segment has been read; the referenced columns must be the parent's
primary key or a UNIQUE constraint, with comparable types. Older readers
reject the bit.

### Generated columns (0.57.0)

Bit 25 of the constraint count word announces generated column entries,
written after the identity entry: a count byte (1 to the table width) and,
for each generated column in increasing column order, its position byte
and a u32 length from 1 to 1,048,576 followed by the expression source.
The column cannot be the primary key or the identity column. Older readers
reject the bit.

### Expression defaults

A column whose default is an expression to compute for each row (`DEFAULT
now() + interval '1 day'`) carries no default flags. Its text is a
generated column entry of its table (bit 25) whose position byte has bit
7 set; such entries follow the generated columns', in increasing column
order, and the column has no other default. WAL tag 21 adds such a
column: tag 9's parts with the column's flags clear, the cell existing
rows received (NULL for an empty table), then a u32 length and the text.
Tag 11's SET DEFAULT writes clock flag byte 4 for it, then the length and
the text. Older readers reject the three.

### Sequences and identity columns (0.56.0)

A table record with width byte zero followed by a column count of zero is
a sequence: a type byte (1 INTEGER or 4 BIGINT), a flags byte (1 SMALLINT,
2 CYCLE, 4 the current value has been returned) and five present BIGINT
cells: START, INCREMENT, MINVALUE, MAXVALUE and the current value.
Decoders check that the bounds fit the type, MINVALUE is below MAXVALUE,
INCREMENT is nonzero and START and the current value lie within the
bounds. In live databases the stored current value is the WAL reservation
when that is further along.

Bit 24 of the constraint count word announces an identity entry after the
UNIQUE entries: the column position, an ALWAYS byte (0 or 1) and a
sequence state in the same layout. The UNIQUE count now uses bits 16 to
23. WAL tag 12 sets a sequence state: relation name, a kind byte (0 a
sequence, 1 an identity column generated BY DEFAULT, 2 ALWAYS) and the
state. Live databases also write tag 12 as a segment of its own when a
NEXTVAL passes the logged reservation. Older readers reject all three.

WAL tag 13 with the identity kind (ADD GENERATED ... AS IDENTITY) gives
the column's name, the ALWAYS byte and the state; tag 14 with it is DROP
IDENTITY, the column's name alone, and replay refuses a column that is
not the identity. Older readers reject tag 14 with the kind.

### UNIQUE constraints (0.52.0)

The constraint section's u32 count word now holds the CHECK count in its
low 16 bits and the UNIQUE count (up to 16) in its high 16 bits. After the
CHECK entries come the UNIQUE entries: name, a NULLS NOT DISTINCT byte (0 or
1), a column count byte and that many column position bytes, all distinct
and below the table width. Readers rebuild the maps from the stored rows and
report duplicates as corruption. Older readers reject a nonzero UNIQUE
count.

### Column changes in the WAL (0.51.0)

Tag 9 adds a column: the table name, one column definition in table-record
layout and, when the column has a default, one cell. For a clock default
that cell holds the value the existing rows received. Tag 10 drops a column
(table name, column name). Tag 11 alters one: table name, column name and
an action byte (1 SET DEFAULT, 2 DROP DEFAULT, 3 SET NOT NULL, 4 DROP NOT
NULL); action 1 adds a clock flag byte and, without the flag, the default
cell.

### Views (0.50.0)

A table record whose width byte is zero is a view: one byte with the
number of columns (1 to 64), then each column's name and type byte, then a
u32 length from 1 to 1,048,576 and the query text. Views have no rows.
Older readers reject the zero width.

Since 0.69.0 the same record holds an SQL-invoked function when the text
starts with `FUNCTION ` followed by the definition from the parameter list
to the end of the body, for example `FUNCTION (a INTEGER) RETURNS INTEGER
RETURN a + 1`; the single column is named `result` and has the return
type. Readers before 0.69.0 load it as a view that fails when used.

Since 0.72.0 a view's text may end with ` WITH CASCADED CHECK OPTION` or
` WITH LOCAL CHECK OPTION`, exactly so spelled, after the query. Readers
before 0.72.0 load such a view and fail when it is read.

Since 0.70.0 a view record whose text starts with `TRIGGER ` is a trigger:
the text holds the definition from BEFORE or AFTER to the end of the
action, and the single column, of type INTEGER, is named after the table
the trigger belongs to (RENAME TABLE renames it). Readers before 0.70.0
load it as a view that fails when used.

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
