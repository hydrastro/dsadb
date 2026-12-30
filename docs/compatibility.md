# Compatibility with other engines

What dsadb reads of PostgreSQL's, MySQL's and other engines' SQL, and what PostgreSQL's drivers and tools need from it. The server itself is in [server.md](server.md).

**On this page:** [Statements from other engines](#statements-from-other-engines) · [PIVOT and UNPIVOT](#pivot-and-unpivot) · [Format models](#format-models) · [More statements from other engines](#more-statements-from-other-engines) · [Hierarchical queries (CONNECT BY)](#hierarchical-queries-connect-by) · [Other engines' functions and syntax](#other-engines-functions-and-syntax) · [Set-returning functions in the select list](#set-returning-functions-in-the-select-list) · [UPDATE ... FROM and DELETE ... USING](#update--from-and-delete--using) · [DISTINCT ON](#distinct-on) · [Strings read as other types](#strings-read-as-other-types) · [SHOW CREATE TABLE](#show-create-table) · [Loading MySQL dumps](#loading-mysql-dumps) · [Loading PostgreSQL dumps](#loading-postgresql-dumps) · [Dumping with PostgreSQL's pg_dump](#dumping-with-postgresqls-pg_dump) · [What PostgreSQL's drivers and tools ask for](#what-postgresqls-drivers-and-tools-ask-for) · [Cassandra's drivers](#cassandras-drivers)

## Statements from other engines

```sql
SHOW TABLES;  SHOW TABLES FROM shop LIKE 'o%';  SHOW SCHEMAS;
DESCRIBE orders;  SHOW COLUMNS FROM orders;  SHOW INDEXES FROM orders;
CREATE DATABASE shop;  USE shop;  DROP DATABASE shop;      -- schemas
CREATE TABLE t (id INTEGER AUTO_INCREMENT PRIMARY KEY, v TEXT);
CREATE TABLE u (id SERIAL PRIMARY KEY, n BIGINT);
INSERT INTO t VALUES (DEFAULT, 'a');                        -- numbered
INSERT IGNORE INTO t VALUES (1, 'b');  INSERT OR IGNORE INTO t VALUES (1, 'b');
REPLACE INTO t VALUES (1, 'c');        INSERT OR REPLACE INTO t VALUES (1, 'c');
INSERT INTO stock VALUES (1, 5) ON DUPLICATE KEY UPDATE qty = stock.qty + VALUES(qty);
BEGIN; LOCK TABLE t IN EXCLUSIVE MODE NOWAIT; SELECT * FROM t WHERE id = 1 FOR UPDATE SKIP LOCKED; COMMIT;
```

Functions people reach for: `MD5(s)` gives hex text and `SHA256(s)` a
binary string (`HEX(SHA256(s))` for text); `RANDOM()` and `RAND()` a
DOUBLE in [0, 1); `GEN_RANDOM_UUID()`, `UUID()` and `UUID_GENERATE_V4()`
a random version 4 UUID; `NOW()` is CURRENT_TIMESTAMP, `STRPOS(s, t)`
and `INSTR(s, t)` are POSITION(t IN s), `DATE_PART('year', d)` is
EXTRACT(YEAR FROM d).

SHOW and DESCRIBE are queries of information_schema (DESCRIBE's columns:
name, type, nullability, default, key, identity or generation, comment;
an unknown table is 42P01); `SHOW search_path`, `SHOW TRANSACTION
ISOLATION LEVEL` and `SHOW server_version` answer too. A database is a
schema: CREATE DATABASE creates one, USE sets it, DROP DATABASE drops it
with its objects. AUTO_INCREMENT (MySQL) and AUTOINCREMENT (SQLite) name
the numbering an INTEGER or BIGINT primary key has already; elsewhere
they are 42601. DEFAULT for such a key numbers the row as leaving it out
does; NULL is still 23502. SERIAL, BIGSERIAL and SMALLSERIAL (also
serial4, serial8 and serial2) are PostgreSQL's: a sequence
table_column_seq (AS integer, bigint or smallint; seq1, seq2 ... when
the name is taken), the column NOT NULL DEFAULT nextval of it, and the
sequence OWNED BY the column, so it goes with the column or table,
TRUNCATE ... RESTART IDENTITY restarts it and a table has any number of
them; in a GLOBAL or LOCAL TEMPORARY table one is an identity column BY
DEFAULT. PostgreSQL's system types are column types too: bool,
bpchar(n) (CHAR(n)), oid and xid (INTEGER), xid8 (BIGINT) and name (a
text, without the 63-byte bound). INSERT IGNORE and INSERT OR IGNORE
skip rows whose key is taken (ON CONFLICT DO NOTHING); REPLACE and
INSERT OR REPLACE replace them, every column from the new row (defaults
for the ones it leaves out) but identity and generated columns; ON
DUPLICATE KEY UPDATE is DO UPDATE on the primary key, with VALUES(c) the
value proposed for c. A transaction already holds every lock, as one
writer runs at a time: LOCK TABLE (any mode, NOWAIT, in a transaction:
25P01 outside one), MySQL's LOCK TABLES and UNLOCK TABLES, and the
locking clauses of queries (FOR UPDATE, NO KEY UPDATE, SHARE and KEY
SHARE, with OF, NOWAIT or SKIP LOCKED, and LOCK IN SHARE MODE) check
their tables and wait for nothing.

## PIVOT and UNPIVOT

```sql
SELECT * FROM sales PIVOT (SUM(amount) FOR quarter IN ('Q1', 'Q2', 'Q3'));
SELECT * FROM (SELECT region, quarter, amount FROM sales)
  PIVOT (SUM(amount) AS total, COUNT(*) AS n FOR quarter IN ('Q1' AS q1, 'Q2' AS q2));
SELECT * FROM readings UNPIVOT (value FOR sensor IN (t1, t2, t3 AS 'outside'));
SELECT * FROM wide UNPIVOT INCLUDE NULLS ((lo, hi) FOR band IN ((a_lo, a_hi) AS 'a', (b_lo, b_hi) AS 'b'));
```

PIVOT follows the FROM items it reads (the first ones, joined by JOIN):
the columns the clause does not name group the rows, and each aggregate
gives one column per IN value, its rows those whose FOR column equals the
value. A single aggregate's columns take the values' names (a string's
characters, `AS name`, or SQL Server's bare and bracketed names, which are
values too); several take `value_aggregate`. An aggregate may keep its
FILTER; `FOR (a, b) IN ((1, 'x') AS ax, ...)` compares rows. UNPIVOT makes
one row per input row and IN item, the item's literal (by default its
column names, joined by `_`) in the FOR column and its columns in the
value columns; rows whose values are all NULL are left out unless
INCLUDE NULLS. The result is a derived table named by the alias after the
clause, else by the FROM item's; it joins, nests and takes WHERE, GROUP
BY and ORDER BY like any other. The clause cannot contain parameters
(the FROM items can).

## Format models

```sql
SELECT TO_CHAR(TIMESTAMP '2025-03-14 13:05:09', 'FMDay, DDth FMMonth YYYY HH12:MI AM');
-- Friday, 14th March 2025 01:05 PM
SELECT TO_CHAR(DATE '2025-03-14', 'IYYY-"W"IW-ID "day" DDD "Q"Q');   -- 2025-W11-5 day 073 Q1
SELECT TO_CHAR(TIMESTAMP '2025-03-15 02:00:00' - TIMESTAMP '2025-03-14 00:00:00',
               'DD "days" HH24:MI');                                  -- 01 days 02:00
SELECT TO_CHAR(1234567.891, 'FM9,999,999.00'),                      -- 1,234,567.89
       TO_CHAR(-42, 'S000'), TO_CHAR(-7, '9999PR');                 -- -042, <   7>
SELECT TO_DATE('14/03/2025', 'DD/MM/YYYY'),                         -- 2025-03-14
       TO_TIMESTAMP('2025-03-14 13:05', 'YYYY-MM-DD HH24:MI'),
       TO_NUMBER('-1,234.50', 'S9,999.99');                         -- -1234.50
```

Oracle's and PostgreSQL's format models. For datetimes: YYYY, YYY, YY,
Y, IYYY, MM, MONTH, MON, DD, DDD, D, ID, DAY, DY (each name in the case
it is written: MONTH, Month or month), IW, WW, W, Q, J, CC, HH24, HH12,
HH, MI, SS, SSSS, MS, US, FF1 to FF6, AM/PM and A.M./P.M., TZ and tz
(the zone's abbreviation, `CEST` or `cest`), TZH, TZM and OF; FM turns
padding off and on, TH or th adds an ordinal suffix, and "quoted" text
is copied. As in PostgreSQL, a date formats as the timestamptz of its
midnight in the session's zone (`HH24` is 00, `TZ` the zone's), a
timestamp's zone fields are empty and +00, and TZ of a fixed
displacement is its digits (`+05:30`). An interval takes PostgreSQL's
fields of one: YYYY to Y (years), MM (months), DD (days), DDD (30-day
months and days), WW, W, CC, Q, HH24 and the rest of the time fields,
AM/PM, each with the value's sign (`-01:-30` for -90 minutes); names, D,
ID, IW, IYYY, J and the zone fields are 22007, as in PostgreSQL, and a
time's zone fields too (PostgreSQL formats a time as an interval). A
day-time interval keeps hours below 24 here (`INTERVAL '26' HOUR` is 1
day 02:00), where PostgreSQL may keep 26. For numbers: 9 and 0, `.` or
D, `,` or G, S (at either end), MI, PL, SG, PR and FM; a number too wide
for its model prints as #s. TO_DATE and TO_TIMESTAMP read the same
fields back: text that does not match the model is 22007, an impossible
date 22008 (`TO_DATE('31/02/2025', 'DD/MM/YYYY')`). tests/formats.py
compares 4,500 values with Python's datetime and decimal.

## More statements from other engines

```sql
SELECT price::INTEGER, '2025-03-14'::DATE + 1;                        -- PostgreSQL casts
SELECT TOP 3 name FROM staff ORDER BY wage DESC;                       -- SQL Server; TOP 10 PERCENT, WITH TIES
SELECT 17 DIV 5, 17 MOD 5;                                            -- 3, 2
SELECT DECODE(grade, 'A', 'top', 'B', 'good', 'other') FROM marks;     -- Oracle
SELECT DATEADD(month, 1, d), DATEDIFF(day, a, b), ADD_MONTHS(d, -1),
       MONTHS_BETWEEN(a, b), DATE_ADD(d, INTERVAL '2' DAY), DAYNAME(d), WEEKDAY(d) FROM t;
SELECT CONCAT('n=', 42, ' at ', CURRENT_DATE), TO_HEX(255);            -- n=42 at today's date, ff
SELECT * FROM GENERATE_SERIES(DATE '2025-01-01', DATE '2025-12-01', INTERVAL '1' MONTH) AS g(d);
SELECT STRING_TO_ARRAY('a,b', ','), ARRAY_TO_STRING(ARRAY[1, 2], '-'), ARRAY_POSITION(ARRAY[5, 6], 6),
       ARRAY_APPEND(ARRAY[1], 2), ARRAY_LENGTH(ARRAY[1, 2], 1);
CREATE USER 'ana'@'localhost' IDENTIFIED BY 'x';  ALTER ROLE ana WITH LOGIN;  DROP USER IF EXISTS ana;
CREATE INDEX CONCURRENTLY t_a ON t (a) INCLUDE (b) WITH (fillfactor = 90);
ANALYZE t;  CLUSTER t;  OPTIMIZE TABLE t;
```

`x::type` is CAST(x AS type), with the type names int2, int4, int8,
tinyint, mediumint, timestamptz and timetz. As in PostgreSQL, a BOOLEAN
casts to an integer (1 or 0) and an integer to a BOOLEAN (true unless
0), and text casts to a BOOLEAN from `t`, `true`, `y`, `yes`, `on`, `1`
and `f`, `false`, `n`, `no`, `off`, `0`, in any case and with spaces
around. `TOP n [PERCENT] [WITH
TIES]` after SELECT is FETCH FIRST (WITH TIES needs ORDER BY; TOP with
LIMIT, OFFSET or FETCH is 42601). DIV is integer division truncated
toward zero and MOD the remainder. DECODE with three or more arguments
compares as IS NOT DISTINCT FROM, so a NULL search matches NULL (with
two it is PostgreSQL's decode of encoded text). SQL Server's DATEADD and
DATEDIFF count boundaries crossed (weeks start on Sunday), MySQL's
DATEDIFF(a, b) counts days, Oracle's ADD_MONTHS keeps a month's last day
the last day, and MONTHS_BETWEEN gives whole months when both days are
the same or both are last days, else a fraction over 31 days. DATE_ADD
and ADDDATE add an interval as MySQL does: a DATE stays a DATE when the
interval has no time fields (with `+` a DATE and a day interval give a
TIMESTAMP, as in PostgreSQL); DATE_SUB and SUBDATE subtract one;
DAYOFWEEK (Sunday 1), WEEKDAY (Monday 0), DAYOFMONTH, WEEKOFYEAR,
DAYNAME and MONTHNAME are MySQL's. CONCAT
and CONCAT_WS take values of any type as text, as does `||` with one
string side. TO_HEX is two's complement for negative numbers (32 bits
for INTEGER, 64 for BIGINT). GENERATE_SERIES also counts dates and
timestamps by an interval (dates by whole days). CREATE USER, DROP USER
and ALTER USER/ROLE are the role statements (`'name'@'host'` names the
role; login options are accepted and ignored). ANALYZE, CLUSTER and
OPTIMIZE TABLE check their tables and have nothing to do; INCLUDE
columns must exist, and WITH options are accepted. CONCURRENTLY builds
the index while others write when a server runs it
([online index builds](server.md#building-an-index-while-others-write-create-index-concurrently)),
and at once embedded; `DROP INDEX CONCURRENTLY` drops it at once. A
UNIQUE index may be `NULLS NOT DISTINCT`. As migration tools write
PostgreSQL's DDL, `ADD CONSTRAINT ... NOT VALID` (CHECK or FOREIGN KEY)
checks the rows already there at once, so `VALIDATE CONSTRAINT name` has
nothing left to do (42704 for no such constraint), and `ALTER COLUMN c
TYPE t USING c::t` (or `CAST(c AS t)`, or `c`) converts as SET DATA TYPE
does; another USING expression is 0A000.
PostgreSQL's `INSERT INTO t AS alias` names the target's row for ON
CONFLICT's DO UPDATE and for RETURNING, in the table's place; MERGE's
`WHEN NOT MATCHED THEN INSERT DEFAULT VALUES` gives each column its
default. `SELECT ... INTO [TEMP | UNLOGGED] [TABLE] name FROM ...`,
outside a routine, is CREATE TABLE name AS the query without INTO.
`CREATE [OR REPLACE] TEMP VIEW` and `CREATE TEMP SEQUENCE` are the
session's, as its temporary tables are: never stored, gone with the
connection, and a temporary view may read a temporary table (a stored
view may not; PostgreSQL makes such a view temporary). `ORDER BY x USING
<` sorts ascending and `USING >` descending, and `char 'c'` and `name
'n'` are typed literals. PostgreSQL's `SELECT FROM t` (no select list)
gives rows of no columns, which `EXISTS (SELECT FROM ...)` and
`count(*)` read (a server sends such a result as a command's); SELECT
DISTINCT needs a list. `EXPLAIN` takes INSERT, UPDATE, DELETE and MERGE,
giving the plan of the change and the rows it reads and writing nothing;
EXPLAIN ANALYZE of one is 0A000.
tests/compat.py compares 3,600 writes with SQLite and the date
functions, TO_HEX and TOP with Python.

## Hierarchical queries (CONNECT BY)

```sql
SELECT LPAD(' ', 2 * (LEVEL - 1)) || ename AS chart, SYS_CONNECT_BY_PATH(ename, '/') AS path,
       CONNECT_BY_ROOT ename AS top, PRIOR ename AS boss, CONNECT_BY_ISLEAF AS leaf
FROM emp
START WITH mgr IS NULL
CONNECT BY PRIOR empno = mgr
ORDER SIBLINGS BY ename;
SELECT ename FROM emp START WITH ename = 'adams' CONNECT BY empno = PRIOR mgr;   -- up the chain
SELECT LEVEL FROM DUAL CONNECT BY LEVEL <= 10;                                    -- 1 to 10
SELECT empno, CONNECT_BY_ISCYCLE FROM emp START WITH empno = 1 CONNECT BY NOCYCLE PRIOR empno = mgr;
```

Oracle's hierarchical queries. START WITH picks the roots (every row
without it); CONNECT BY joins each row found to its children, with
PRIOR naming the found row's columns and LEVEL the depth (`CONNECT BY
PRIOR id = parent AND LEVEL <= 3`). Rows come depth first, siblings in
ORDER SIBLINGS BY's order (ASC or DESC, NULLs last ascending and first
descending as in Oracle, or NULLS FIRST/LAST), else by the PRIOR
columns. WHERE filters the rows after the walk. LEVEL, PRIOR c,
CONNECT_BY_ROOT c, SYS_CONNECT_BY_PATH(x, 's'), CONNECT_BY_ISLEAF and
CONNECT_BY_ISCYCLE work in the select list and the later clauses. A row
whose PRIOR columns repeat an ancestor's is a loop: an error (SQLSTATE
22000) unless NOCYCLE, which stops there and sets CONNECT_BY_ISCYCLE on
the row above it. The FROM item is one table, view or derived table;
parameters may appear in START WITH and CONNECT BY, or in WHERE. The
query becomes a recursive WITH query with SEARCH DEPTH FIRST and CYCLE,
whose recursive step is a hash join: 10,000 rows in a tree take 27 ms.
DUAL is Oracle's and MySQL's one-row table when no table has the name.
SEARCH DEPTH FIRST BY columns of recursive queries also take ASC or DESC
and NULLS FIRST or LAST. tests/hierarchical.py compares 300 random
forests, some with loops, with a Python model of Oracle's rules.

## Other engines' date and time functions

```sql
SELECT date('2024-01-31', '+1 month', 'floor'), strftime('%j %W', d), julianday(d), unixepoch(d, 'subsec');
SELECT DATE_ADD(d, INTERVAL 2 WEEK), d - INTERVAL '1-2' YEAR_MONTH, WEEK(d, 3), YEARWEEK(d), DATE(ts);
SELECT TRUNC(d, 'MM'), TRUNC(ts, 'HH'), TRUNC(d, 'IW');                       -- Oracle
SELECT DATEPART(iso_week, d), DATENAME(weekday, d), DATEPART(tzoffset, tz);   -- SQL Server
SELECT CONVERT(VARCHAR(10), ts, 103), CONVERT(DATETIME, '31/01/2024', 103), FORMAT(n, 'N2'),
       FORMAT(ts, 'dddd, MMMM d, yyyy'), FORMAT(n, '#,##0.00;(#,##0.00)'), SYSDATE;
```

SQLite's `date`, `time`, `datetime`, `julianday`, `unixepoch` and
`strftime` are SQLite's own: its time values (text, a Julian day number,
a Unix time with `'unixepoch'` or `'auto'`) and modifiers (`'+1 month'`,
`'-02:30'`, `'+0001-02-03'`, `'start of month'`, `'weekday 0'`,
`'floor'`, `'ceiling'`, `'subsec'`, and `'localtime'` and `'utc'` in the
session's time zone), with SQLite's text, REAL and INTEGER answers and
NULL for what SQLite cannot read. tests/dialect_dates.py runs 1,264
queries with SQLite 3.53's answers, under three time zones, and with a
Python whose SQLite is that new compares 1,500 random queries more.
With one datetime, `DATE(x)` and `TIME(x)` are MySQL's: its date, its
time.

MySQL's `INTERVAL n unit` takes MICROSECOND to YEAR, WEEK and QUARTER,
and the compound units with their text (`INTERVAL '1 2' DAY_HOUR`,
`INTERVAL '1-2' YEAR_MONTH`); a fraction of a whole unit is rounded, as
MySQL rounds it (`INTERVAL 1.5 HOUR` is two hours), and a column named
interval is still a column. WEEK(d[, mode]) and YEARWEEK(d[, mode]) are
MySQL's in all eight modes. Oracle's TRUNC(datetime[, format]) truncates
by CC and SCC, the year forms (SYYYY, YYYY, YEAR, SYEAR, YYY, YY, Y),
the ISO year (IYYY, IYY, IY, I), Q, MONTH, MON, MM and RM, WW (the weekday of January 1), IW, W
(the weekday of the month's first), DDD, DD and J, DAY, DY and D (from
Sunday), HH, HH12, HH24 and MI; a zoned value in the session's local
time; another format is 22007. SQL Server's DATEPART and DATENAME take
every datepart and its abbreviations (weeks start on Sunday, as with
DATEFIRST 7; ISO_WEEK; TZOFFSET of a zoned value), a time's date parts
being January 1, 1900's.

SQL Server's CONVERT(type, x[, style]) and TRY_CONVERT write and read
datetimes by its date styles: 0 to 14 and 100 to 114, 20 to 25, 120,
121, 126 and 127, styles 1 to 12 with two-digit years (read as 1950 to
2049); a date leaves out a style's time, a time its date. Without a
style CONVERT is CAST, and MySQL's CONVERT(x, type) and CONVERT(x USING
utf8mb4) are its CAST too (CHAR without a length keeps the whole text).
FORMAT(value, format[, culture]) is SQL Server's when the value is a
datetime or a number: .NET's custom and standard date formats (`d`,
`D`, `f`, `F`, `g`, `G`, `M`, `o`, `R`, `s`, `t`, `T`, `u`, `Y`), a TIME
as .NET's TimeSpan (`hh\.mm`, `c`, `g`, `G`), and numbers by C, D, E,
F, G, N, P, R and X with a precision, or by custom patterns (`#,##0.00`,
`(###) ###-####`, sections for negatives and zero, `%`, quoted text),
as .NET Framework writes them in the en-US culture: a double is read to
15 digits and rounded half away from zero, `P` puts a space before `%`,
and `C` writes a negative amount in parentheses. Other cultures are
0A000, and a format .NET rejects gives NULL, as in SQL Server.
FORMAT(text, ...) stays PostgreSQL's. DATETIME2, SMALLDATETIME,
DATETIMEOFFSET, MONEY, SMALLMONEY, UNIQUEIDENTIFIER, VARCHAR(MAX) and
NVARCHAR(MAX) name types (DATETIME2(7) and DATETIMEOFFSET(7) keep
microseconds), as do MySQL's SIGNED and UNSIGNED in CAST. Oracle's
SYSDATE (to the second) and SYSTIMESTAMP need no parentheses, in queries
and in column defaults.

## Other engines' functions and syntax

MySQL's LOCATE, UCASE, LCASE, SPACE, CHAR, DATABASE, CURDATE, CURTIME,
SYSDATE, ISNULL(x), UNIX_TIMESTAMP, FROM_UNIXTIME, SHA1, SHA2, CRC32,
DATE_FORMAT and STR_TO_DATE (their % formats become format models); SQL
Server's LEN, CHARINDEX, GETDATE, SYSDATETIME, NEWID, ISNULL(x, y) and
EOMONTH; PostgreSQL's LOG2, DIV, PG_TYPEOF (with PostgreSQL's names:
`integer`, `numeric`, `double precision`, `timestamp without time zone`,
`integer[]`), FORMAT (`%s`, `%I` and `%L` with argument positions `n$`,
the `-` flag and widths `n`, `*` and `*n$`, and `%%`, as PostgreSQL
writes them), QUOTE_IDENT (keywords quoted as PostgreSQL quotes them),
QUOTE_LITERAL and QUOTE_NULLABLE (`E'...'` around backslashes),
TO_TIMESTAMP(seconds),
STATEMENT_TIMESTAMP, TRANSACTION_TIMESTAMP, NUM_NULLS, NUM_NONNULLS,
ISFINITE, SCALE, MIN_SCALE, TRIM_SCALE and `ARRAY_AGG(DISTINCT v)`, and
its json functions: `to_json`, `row_to_json` and `array_to_json`
(pretty too), `json_build_object`, `json_build_array`, `json_object` of
text arrays, `json_agg` and `json_object_agg` give json text as
PostgreSQL writes it, and the reads (`->`, `->>`, `#>`, `#>>`,
`json_typeof`, `json_array_length`, `json_extract_path[_text]`,
`json_strip_nulls`, `json_each[_text]`, `json_array_elements[_text]`,
`json_object_keys`) work on a json value's text as written (see [json
results](sql-json.md#json-results)), a FROM item's name in `to_json(t)`
or `json_agg(t)` its rows as objects, and `json[b]_populate_record`,
`json[b]_populate_recordset` and `json[b]_to_record[set]` read each
member as PostgreSQL reads it into a field of its type; its json type
as a string:
`CAST(x AS json)`, `x::json` and `json
'...'` check a string as JSON and keep it as written (22P02 otherwise)
and give a document's text, a document stored into a json or text column
is its text and a string stored into a jsonb column the document it reads
as (PostgreSQL's assignment casts), and `->`, `->>`, `#>`, `#>>`,
`json_each` and the other reads of documents take json strings;
SQLite's
UNIXEPOCH; and VERSION() and SCHEMA().
PostgreSQL's E'\n' strings and $$dollar-quoted$$ (or $tag$...$tag$)
strings; `CREATE FUNCTION f(x INT) RETURNS INT AS $$ SELECT x + 1 $$
LANGUAGE SQL IMMUTABLE STRICT` (several statements too, the last one's
first row the value) with `$1` for the first parameter (in
any body, SQL/PSM ones too), parameters without names (`add(integer,
integer)`, read as `$1` and `$2`, and shown without names in the
catalogs), and `CREATE PROCEDURE p(...) LANGUAGE SQL AS $$ statements
$$`, which runs them as `BEGIN ATOMIC ... END`; SET
search_path TO ..., SET timezone TO ... and the session settings drivers
send (client_encoding, application_name, SET NAMES, ...); CREATE
UNLOGGED TABLE and table options (WITH (fillfactor = 70), TABLESPACE,
ENGINE=InnoDB, DEFAULT CHARSET=..., WITHOUT ROWID, STRICT, ...), of
which WITH (storage = ...), USING heap | columnar and ALTER TABLE ... SET
ACCESS METHOD set the table's [storage policy](performance.md#storage-policies); WITH
name AS [NOT] MATERIALIZED (...). tests/dialects.py checks them against
Python.

The functions of PostgreSQL's common contrib modules are built in, as if
`CREATE EXTENSION` had made them (it changes nothing):

- pg_trgm: `similarity`, `word_similarity`, `strict_word_similarity`,
  `show_trgm`, `show_limit` and `set_limit`; `text % text` (similarity at
  least `pg_trgm.similarity_threshold`, 0.3 by default) and `text <->
  text` (one less the similarity; between vectors `<->` stays the L2
  distance). Trigrams are made as pg_trgm makes them (words of letters
  and digits, lower-cased, two spaces before and one after, a trigram of
  other characters folded by PostgreSQL's legacy CRC-32), so the numbers
  are its, as real values. A `gin_trgm_ops` or `gist_trgm_ops` index is
  accepted; it does not speed up `%`, `LIKE` or `<->` yet.
- unaccent: `unaccent([dictionary,] text)`: letters without their
  accents (canonically decomposed, their marks dropped) and the
  ligatures, strokes, symbols and quotes that unaccent's rules spell out
  (`Æ` AE, `ß` ss, `Ł` L, `ﬁ` fi, `“` "). Its `unaccent` dictionary is the
  only one.
- fuzzystrmatch: `levenshtein` (with costs too) and
  `levenshtein_less_equal`, over characters, at most 255 each (an empty
  string's distance whole). Past its bound `levenshtein_less_equal`
  gives the larger distance the module gives (it fills only the band
  of the matrix that can still end within the bound, so a tight bound
  is fast); a distance outside integer range fails (22003). The
  phonetic codes: `soundex` and `difference` (H and W part letters as
  vowels do, as in the module: `Ashcraft` is A226), `metaphone(text,
  n)` (at most n phonemes, 1 to 255), `dmetaphone` and `dmetaphone_alt`
  (Double Metaphone's primary and alternate code, four characters
  each) and `daitch_mokotoff` (a `text[]` of every six-digit
  Daitch-Mokotoff code, in the module's order; NULL without a coded
  letter). They read the text as the module does in a UTF-8 database
  with the C character type: soundex and both metaphones see ASCII
  letters only, Daitch-Mokotoff also Latin-1 letters (as their ASCII
  letter) and the chart's Ą, Ę and Ţ. An expression index on any of
  them works as on any immutable function.
- pgcrypto: `digest(data, type)` and `hmac(data, key, type)` with md5,
  sha1, sha224, sha256, sha384 and sha512, and `gen_random_bytes(n)`;
  `crypt(password, salt)` and `gen_salt(type [, rounds])` with bcrypt
  (`bf`: `$2a$`, rounds 4 to 31, 6 by default; `$2b$` and `$2y$` hashes
  of other systems check too, `$2x$` with its old bug), md5crypt (`md5`,
  `$1$`) and PostgreSQL 18's sha256crypt and sha512crypt (`$5$`, `$6$`,
  rounds 1000 to 999999999, 5000 by default), each hash as libc's
  crypt() makes it, so `crypt(password, hash) = hash` checks a password
  hashed anywhere. A statement timeout stops a long hash. Not here: the
  DES-based `des` and `xdes`, and the PGP functions.
- uuid-ossp: `uuid_generate_v1`, `uuid_generate_v1mc` (time-ordered, with
  a random multicast node), `uuid_generate_v3`, `uuid_generate_v4`,
  `uuid_generate_v5` and the namespaces `uuid_nil`, `uuid_ns_dns`,
  `uuid_ns_url`, `uuid_ns_oid` and `uuid_ns_x500`. `DEFAULT
  uuid_generate_v1mc()` gives each row its own, as `gen_random_uuid()`
  does.

PostgreSQL's network address types `inet`, `cidr`, `macaddr` and
`macaddr8` are columns of their text (Devise's `current_sign_in_ip inet`
loads as it is). A cast to one, `inet '...'` or `inet(text)` reads the
text as PostgreSQL's input does (cidr's classful networks, `10.1/16`,
IPv6 with `::` and a trailing IPv4 address, the MAC forms `08-00-2b...`
and `0800.2b01.0203`) and writes it as PostgreSQL's output does
(`192.168.1.5` for a /32, `2001:db8::1/64`), refusing what PostgreSQL
refuses (22P02). `host`, `masklen`, `family`, `network`, `broadcast`,
`netmask`, `hostmask`, `set_masklen`, `abbrev`, `inet_same_family` and
`inet_merge` take such text, and between two texts `<<`, `<<=`, `>>`,
`>>=` and `&&` test containment as PostgreSQL's do (between integers
`<<` and `>>` stay shifts). Columns of the types, as `uuid` and `json`
ones, check and write what is stored in them, and a quoted string
compared with one reads as the type ([uuid, json and network address
columns](sql.md#uuid-json-and-network-address-columns)). Addresses
sort as their text, where PostgreSQL sorts by family, network and
mask, and `inet || text` takes the address as written, without the
`/32` PostgreSQL's `text(inet)` adds there.

The built-in [range types](sql.md#range-types) give PostgreSQL's text,
order, operators and functions. A `tstzrange` keeps its bounds in the
time zone of the session that wrote them, where PostgreSQL shows them in
the reading session's; numbers have no infinite values here, so neither
do their ranges' bounds (dates and timestamps do:
`daterange('2020-01-01', 'infinity')`); `CREATE TYPE ... AS RANGE` is
not there yet. `min` and `max` of ranges work, where PostgreSQL 17 has
none, and a multirange's `+`, `*` and `-` take a range beside it, where
PostgreSQL's take only multiranges (42883). [Exclusion
constraints](sql.md#exclusion-constraints) take columns with `=`, `<>`,
`&&` and `-|-`, not expressions, a `WHERE` clause or `DEFERRABLE`, and
are checked with a pass over the table where PostgreSQL searches the
constraint's index.

More of PostgreSQL's built-in functions give what PostgreSQL's give,
their errors and SQLSTATEs too (`src/builtins.c`):

- `to_regclass`, `to_regtype`, `to_regnamespace`, `to_regrole`,
  `to_regproc` and `to_regprocedure`: the oid of what the name names, as
  `'name'::regclass` reads it (unquoted parts in lower case), or NULL
  when nothing has it, as migrations ask `to_regclass('users') IS NULL`.
- `clock_timestamp()`, the time at the call, and `timeofday()`, its text
  (`Mon Dec 28 23:34:10.042333 2026 UTC`).
- `convert_from(bytes, encoding)` and `convert_to(text, encoding)`
  between text and UTF8, LATIN1, WIN1252 or SQL_ASCII bytes (22021 for
  bytes that are no such text, 22P05 for a character the encoding lacks);
  `get_byte`, `set_byte`, `get_bit` and `set_bit` (bit n of byte n / 8,
  from the least significant), `bit_count` of bytes, `sha224`, `sha384`
  and `sha512`, `crc32c`, `uuid_send`, `int2send`, `int4send` and
  `int8send`.
- `uuidv7()`, as PostgreSQL 18 makes it (Unix milliseconds, twelve bits
  of their fraction, each later than the one before), `uuidv4()`,
  `uuid_extract_version` and `uuid_extract_timestamp` (versions 1 and
  7). A cast to `uuid` checks its input as PostgreSQL's does (braces,
  hyphens after any four digits; 22P02 otherwise) and writes it in lower
  case with its hyphens; a string stored into a uuid column without a
  cast is kept as written.
- `unistr` (`\XXXX`, `\+XXXXXX`, `\uXXXX`, `\UXXXXXXXX`, surrogate
  pairs), `to_bin` and `to_oct` (an INTEGER's 32 bits, a BIGINT's 64),
  `pg_size_bytes('1.5 MB')`, `date_subtract(t, interval)` and `text ^@
  prefix`.
- `pg_input_is_valid(text, type)`, whether the text is a value of the
  type, and `pg_input_error_info(text, type)` in FROM, the error it
  would raise (`message`, `detail`, `hint`, `sql_error_code`; NULLs for
  a valid value), without failing. The text is read as `CAST (text AS
  type)` reads it, except that a character type's length is checked as
  an assignment checks it (`'abcdef'` is no `varchar(3)`, `'abc  '`
  is), so a value they accept casts without an error; the message and
  SQLSTATE are those the cast raises. The type's name is read alone
  first: anything else in its text fails (42601), as does an unknown
  type (42704, also for `CAST (x AS nosuch)`). Each statement keeps the
  cast prepared for the last type it named, so a column checked
  against one type costs a computed expression a row.
- PostgreSQL 16's and 17's `random(min, max)` (a uniform draw of the
  arguments' type, a NUMERIC's at the larger scale; 22023 when min > max),
  `array_shuffle`, `array_sample(a, n)`, `width_bucket(operand,
  thresholds)` (how many of the sorted thresholds the operand reaches;
  22004 for a NULL one), `date_trunc(field, timestamptz, zone)` (truncated
  where the zone keeps its clocks), `jsonb_set_lax` (its four treatments of
  a NULL value) and `json_scalar`; and `setseed`, after which RANDOM(),
  `random(min, max)` and the UUIDs repeat their numbers (22023 for a
  seed outside [-1, 1]).
- `pg_column_size`: the bytes PostgreSQL gives the value, fixed widths,
  varlenas with a 4-byte header computed and a 1-byte one for a short
  column in its row, NUMERIC's base-10000 digits, and jsonb's and arrays'
  layouts with their alignment. A SMALLINT counts 4 bytes and a uuid its
  text here, as dsadb keeps them. `pg_size_pretty` writes bytes, kB, MB,
  GB, TB and PB with PostgreSQL's limits and rounding, a NUMERIC's too.
- `COLLATION FOR (expression)`: the name of its collation as an
  identifier (`"default"`, `"C"` for code point order, `"nocase"`,
  `"unicode"`), NULL for an untyped string or NULL, and 42804 for a type
  without collations, as PostgreSQL's.

A function written with its schema may have a built-in function's name
(`CREATE FUNCTION public.uuidv7() ...`, as a dump of an older PostgreSQL
has it): a call without the schema reaches the built-in one, as
PostgreSQL's `pg_catalog` comes first, and `public.uuidv7()` the
schema's.

## PL/pgSQL

```sql
CREATE FUNCTION grade(score int) RETURNS text AS $$
DECLARE
  best int;
BEGIN
  SELECT max(points) INTO best FROM results;
  IF NOT FOUND OR best IS NULL THEN
    RAISE EXCEPTION 'no results yet' USING ERRCODE = 'no_data_found';
  END IF;
  RETURN CASE WHEN score >= best THEN 'top' ELSE 'other' END;
EXCEPTION WHEN division_by_zero THEN
  RETURN 'n/a: ' || SQLERRM;
END $$ LANGUAGE plpgsql;

CREATE PROCEDURE add_points(k int, n int) LANGUAGE plpgsql AS $$
BEGIN
  UPDATE results SET points = points + n WHERE id = k;
  IF NOT FOUND THEN INSERT INTO results VALUES (k, n); END IF;
END $$;

DO $$ BEGIN FOR i IN 1..3 LOOP CALL add_points(i, 10); END LOOP; END $$;
```

`CREATE [OR REPLACE] FUNCTION` and `PROCEDURE ... LANGUAGE plpgsql` and
`DO` blocks run PL/pgSQL, translated into the SQL/PSM routines run
(`src/plpgsql.c`): variables (with defaults and `ALIAS FOR $n`),
`t%ROWTYPE` and `t.c%TYPE` (the table as it is when the routine is
made: `r.c` a field, `r.*` and `r` the row), records (see below), `:=`
and `=`, `IF ...
ELSIF`, `CASE`, `LOOP`, `WHILE`, `FOR i IN [REVERSE] a .. b [BY s]`,
`FOR r IN query` (a record, or a list of variables),
`FOREACH x IN ARRAY a`, labels with `EXIT` and `CONTINUE [WHEN]`,
`SELECT ... INTO [STRICT]` (the first row, NULLs for none; STRICT
raises P0002 and P0003), `FOUND` after a query, `PERFORM`, a change of
rows or `FETCH`, `RAISE` at its levels (only EXCEPTION does anything)
with `%` arguments, a condition name, `SQLSTATE` or `USING MESSAGE,
ERRCODE`, `RAISE;` again in a handler, `ASSERT`, `EXCEPTION WHEN
condition [OR ...] THEN` handlers with `SQLERRM` and `SQLSTATE`, bound
cursors with `OPEN`, `FETCH ... INTO` and `CLOSE`, `EXECUTE string
[INTO [STRICT] targets] [USING values]` (USING's values are the
string's `$1`, `$2` ...), `RETURNING ... INTO [STRICT]` after a change,
`GET [STACKED] DIAGNOSTICS`, `$1` for an unnamed parameter, `RETURNS
void` (NULL) and a procedure's `RETURN;`. `FOR r IN INSERT ...
RETURNING ...` (or UPDATE, DELETE, MERGE) makes the change whole, then
loops over its rows. A function may change data unless it is STABLE or
IMMUTABLE (see [functions that change data](#functions-that-change-data));
procedures and DO blocks may. A
handler does not undo what its block changed before the error, which
PostgreSQL's does. Parameters may have defaults (`b int DEFAULT 10` or
`b int = 10`), and calls may name their arguments (`f(b => 1, a => 2)`,
or `:=`), as for any routine. Set-returning functions, `RETURNS TABLE
(...)` and `RETURNS SETOF type` (a table's or view's row, or one column
named after the function), return rows with `RETURN NEXT [value]`, `RETURN
QUERY query` and `RETURN QUERY EXECUTE string [USING values]`, and are
read in FROM or, of one column, in a select list (see [table
functions](sql.md#table-functions)); `RETURN NEXT r` of a record or
`%ROWTYPE` returns its fields. OUT parameters (`f(a int, OUT x int, OUT
y text)`, in PL/pgSQL or SQL) make a function of the others that returns
one row of the OUT variables' values, which the end of a PL/pgSQL body
or a `RETURN;` gives and an SQL body's first row is, `RETURNS SETOF
record` the rows `RETURN NEXT` gives; with one OUT parameter the
function returns its value. A scalar function in FROM (`SELECT * FROM
f(1)`, `FROM t, f(t.a) AS v`) is a row of its value, the column named
after the alias or the function, its arguments reading the FROM items
before it as LATERAL does.

A `record` variable takes the row of any query: `SELECT ... INTO r` of a
join, of some columns or of aggregates, `FETCH c INTO r`, `EXECUTE ...
INTO r` and `RETURNING ... INTO r`, its fields named as the query names
its columns (`r.count` after `SELECT count(*) INTO r`), NULLs when there
is no row. A record that `SELECT * INTO` or `RETURNING * INTO` fill
from one table takes that table's row type. A record alone is its row
(`r::text`, `to_jsonb(r)`, `r IS NULL`), and so is a FOR loop's row.
`RETURN` casts its value to the function's type, as an assignment does
(`RETURN r.id` of an integer in a function that returns text).

An assignment (`:=`, `SELECT ... INTO`, a default, `FETCH`) converts a
value of another type as PostgreSQL's PL/pgSQL does, where SQL/PSM's
store assignment refuses it: `t := 5` into a text variable, `n := '8'`
into an integer one, a record into a text variable as its text.
`SELECT ... INTO` fills its targets in order: a target past the
query's columns is NULL, and a column past the targets is not used. A
variable of a composite type takes a row field by field the same way,
from `:=`, a default or `SELECT ... INTO`. As in PostgreSQL, a record
read
before it is assigned fails with 55000, a field it has not with 42703
(here as the function is made, as dsadb compiles the body then), and a
record in a list of targets with 42601. A record keeps the columns of
the row the statements that read it were compiled for: one that takes a
row of other columns after a statement read it is refused (0A000),
where PostgreSQL plans the statements again. Not done yet: INOUT
parameters of a function, a function's row in a select list (`SELECT
pair(1)`), assigning a record's field (`r.x := 1`), a composite
variable that was never assigned reads as a row of NULLs rather than
NULL, and cursor arguments and `OPEN ... FOR`.

### Functions that change data

```sql
CREATE FUNCTION take(k int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  UPDATE stock SET qty = qty - 1 WHERE id = k;
  INSERT INTO moves (item) VALUES (k);
  RETURN (SELECT qty FROM stock WHERE id = k);
END $$;

CREATE FUNCTION note(m text) RETURNS int LANGUAGE sql AS $$
  INSERT INTO moves (item, memo) VALUES (0, m) RETURNING id $$;

SELECT take(id), qty FROM stock WHERE qty > 0;   -- qty as it was before
SELECT note('restocked');
```

As in PostgreSQL, a VOLATILE function (the default, in PL/pgSQL or
LANGUAGE sql) may change data and run any statement; one declared
STABLE or IMMUTABLE fails as its change runs, with PostgreSQL's 0A000
(`UPDATE is not allowed in a non-volatile function`), and `pg_proc`
says `v`, `s` or `i`. A function in SQL's own form may change data when
it says MODIFIES SQL DATA (2F002 otherwise).

A query that calls such a function reads the tables of its FROM clauses
as they were when it started, as PostgreSQL's snapshot has them: each
table is read through a copy of its rows (a filter on the key is pushed
into the copy, so `WHERE id = 5` reads one row), so the function may
change the very table the query reads, and the query's other columns
show the rows as they were. The query runs whole before its first row
is returned, in a transaction of its own (or as one statement of the
open one), so the functions' changes commit or roll back with it. Its
subqueries read the tables as they are when they run.

A LANGUAGE sql body may be several statements; the last one's first row
is the value (all its rows for SETOF), a change's by its RETURNING, and
RETURNS void runs them all and returns NULL. A trigger's function may
call one that changes data.

A function called while INSERT, UPDATE or DELETE runs (`INSERT INTO t
VALUES (f())`, INSERT ... SELECT f(x) FROM u, UPDATE's SET, its WHERE)
changes data too, as PostgreSQL's does, and so does a BEFORE trigger's
function (below): its changes go with the statement, which runs in a
transaction of its own when none is open, and an INSERT's query reads
its tables as they were when it started. While a statement's rows
change, its table is held: an INSERT's table takes other changes of its
rows meanwhile (its own rows are stored after them), but not TRUNCATE
(55006); an UPDATE's, DELETE's, MERGE's or upsert's table takes none
(27000), where PostgreSQL's changes other rows of it. Such a function
changes no schema (0A000), nor does a function a statement changing the
schema calls change data (CREATE TABLE ... AS SELECT f(), 0A000). Not
yet: MERGE's actions call no function that changes data (0A000), as
MERGE reads its target as the actions run.

### Trigger functions

```sql
CREATE FUNCTION touch() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  IF NEW.price < 0 THEN RETURN NULL; END IF;  -- the row is left out
  NEW.updated := now();
  NEW.source := TG_ARGV[0];
  RETURN NEW;
END $$;

CREATE TRIGGER items_touch BEFORE INSERT OR UPDATE ON items
  FOR EACH ROW EXECUTE FUNCTION touch('items');
```

`RETURNS trigger` makes a trigger function, and `CREATE TRIGGER ...
EXECUTE {FUNCTION | PROCEDURE} name (arguments)` runs it for each row
or once for the statement, after `WHEN` holds. For each trigger the
function becomes an SQL/PSM procedure over its table (`src/trigger.c`),
made as a statement first fires it and kept as the trigger is
([triggers](sql.md#triggers)): `NEW.c` and `OLD.c` are
parameters (NULL where the event has no such row), `NEW.*`, the whole
row (`NEW IS DISTINCT FROM OLD`), `to_jsonb(NEW)`, `to_json(NEW)` and
`row_to_json(NEW)`, `TG_OP`, `TG_NAME`, `TG_WHEN`, `TG_LEVEL`,
`TG_TABLE_NAME`, `TG_RELNAME`, `TG_TABLE_SCHEMA`, `TG_NARGS`, and
`TG_ARGV[i]` (from 0, NULL past the end) or `TG_ARGV` itself, the
arguments as text. A BEFORE row trigger's `RETURN NEW` stores NEW as
the function left it, `RETURN OLD` keeps an updated row as it was, and
`RETURN NULL` leaves the row out of the INSERT, UPDATE, DELETE, upsert
or MERGE, with no later trigger for it; a function that ends without
`RETURN` fails with 2F005. Transition tables (`REFERENCING NEW TABLE
AS t`) are tables its queries read, and `pg_trigger_depth()` counts the
trigger bodies running. Calling the function directly fails with
0A000, as PostgreSQL's does. A BEFORE trigger's function changes data
as PostgreSQL's does: other tables, each row's changes before the row
(the triggers of later rows see them), the parent of a row it inserts,
a counter, an audit table; they go with a failed statement, and the
statement's AFTER triggers and views do not see them again. Its own
table waits as a function's does above, and it changes no schema
(`CREATE TABLE` in it fails with 0A000; an AFTER trigger may). An
upsert fires a row's BEFORE INSERT triggers, then its BEFORE UPDATE
triggers when it conflicts, before the next row's, as PostgreSQL does;
INSERT ... SELECT and MERGE read their source whole first, as the
triggers may change it. A trigger in SQL's own form (`BEGIN ATOMIC`
steps) keeps SQL's rule: a BEFORE trigger changes no data. Triggers fire
in the order they were created rather than by name. A function replaced with `OR
REPLACE` serves the statements that start after it.

## Set-returning functions in the select list

```sql
SELECT id, UNNEST(tags) AS tag FROM posts;
SELECT GENERATE_SERIES(1, 10);
SELECT day, GENERATE_SERIES(1, quantity) AS unit FROM orders WHERE day = ?;
SELECT GENERATE_SERIES(MIN(day), MAX(day), '1 day') AS d FROM orders;   -- each day
SELECT customer, UNNEST(ARRAY_AGG(item)) FROM orders GROUP BY customer;
```

UNNEST, GENERATE_SERIES, STRING_TO_TABLE, REGEXP_SPLIT_TO_TABLE,
REGEXP_MATCHES, GENERATE_SUBSCRIPTS and the JSONB set-returning functions
in the select list repeat each row of the FROM items once for each of
their values, as a LATERAL FROM item does. Several calls run in step, as
PostgreSQL 10 and later run them: a row for each row of the longest, NULLs
where one has ended (`SELECT unnest(ARRAY[1,2]), unnest(ARRAY['a','b','c'])`
gives three rows). A call may sit inside a larger item (`unnest(a) * 2`,
`upper(unnest(tags))`). `jsonb_each` and `jsonb_each_text` (and their
json spellings) give a record of key and value, read whole (`(k,1)`), by
field (`(jsonb_each(j)).key`) or as `(jsonb_each(j)).*`. The calls are read
after the select list, so its later items take no parameters when a call
does (0A000), nor do the FROM items then; an aggregate of a call fails as
in PostgreSQL. A lone `generate_series` with no FROM items is the series
itself, read only as far as LIMIT asks, as PostgreSQL's ProjectSet reads
it (`SELECT generate_series(1, 1000000000) LIMIT 3` makes three rows); a
call may be followed by IS, IN, LIKE and the other words that go on with
an expression (`unnest(a) IS NULL`). A zero step is PostgreSQL's 22023,
`step size cannot equal zero`.

In a grouped or windowed query (GROUP BY, HAVING, an aggregate or a
window function in the select list) the calls expand after grouping and
windows, as PostgreSQL's do: `SELECT a, generate_series(1, a) FROM t
GROUP BY a` gives each group's rows, `unnest(array_agg(v))` an
aggregate's elements. The query is read as the grouped query of the other
items and the calls' arguments (an item's columns, aggregates,
parameters and subqueries, its literals left in place) and a select list
over its rows that makes the calls; ORDER BY may name an output, give
its position, or be an expression of the grouped query
(`ORDER BY count(*) DESC`). Parameters keep their places. Not taken
there, failing as before: DISTINCT ON, TOP, `*`, a window function in a
call's item, and a call inside another's arguments.

`generate_series` reads the FROM items before it (`FROM t,
generate_series(t.starts, t.ends, '1 day')`): its type is that of its
bounds once theirs are known, dates and timestamps too, a BIGINT bound
or step making a BIGINT series, a NUMERIC one a NUMERIC series and a
text step an interval, as in PostgreSQL.

STRING_TO_TABLE, REGEXP_SPLIT_TO_TABLE, REGEXP_MATCHES and
GENERATE_SUBSCRIPTS(array, dimension [, reverse]) are FROM items too,
reading the items before them as LATERAL does; an alias without column
names names their one column, as in PostgreSQL.

PostgreSQL's `information_schema._pg_expandarray(a)`, which the JDBC
driver's `getPrimaryKeys`, `getIndexInfo` and `getBestRowIdentifier` use,
gives each element of an array and its place: `(f(a)).x` and `(f(a)).n`
read them, and `f(a) AS k` is the record that a query around it reads as
`(q.k).x` and `(q.k).n` (an array `ARRAY[x, n]` here, so for an array of
numbers, as the catalog's are). Its calls in one select list name the same
array and run in step, as in PostgreSQL. The catalog's `int2vector` and
`oidvector` columns (`indkey`, `indoption`, `indclass`, `indcollation`,
`tgattr`, `proargtypes`, `stxkeys`) are text as PostgreSQL prints them,
`2 1`, and expand as the integers they list; `indkey[i]` is the i-th
from 0 as an integer, NULL past the end, through derived tables and
views too, as getIndexInfo's `I_INDOPTION[ORDINAL_POSITION - 1] & 1`
reads it (its ASC_OR_DESC: `A`, as an index here keeps its keys
ascending whatever ASC or DESC said; NULL for a hash index). A `name`'s
subscript stays its character from 0 (pg_dump's `typname[0] = '_'`).

For indexes with one stored expression, `pg_index.indkey` has a zero
in the expression's place. `pg_get_indexdef(oid, position, false)`
returns the expression text there. The corresponding index attribute
is called `expr`. A partial UNIQUE index reports its condition in
`indpred`, separate from the key columns. `pg_get_expr` reads the
stored SQL text for both `indexprs` and `indpred`. An ordinary
non-unique index with WHERE still indexes the whole table.

## UPDATE ... FROM and DELETE ... USING

```sql
UPDATE accounts SET balance = balance + p.amount FROM payments p WHERE p.account_id = accounts.id AND p.day = ?;
DELETE FROM sessions s USING users u WHERE u.id = s.user_id AND u.disabled;
UPDATE accounts a JOIN payments p ON p.account_id = a.id SET a.balance = a.balance + p.amount;
DELETE s FROM sessions s LEFT JOIN users u ON u.id = s.user_id WHERE u.id IS NULL;
```

PostgreSQL's joined UPDATE and DELETE, and MySQL's UPDATE and DELETE of
joined tables: a target row changes when some row of the other items
joins it under WHERE, an UPDATE taking the values of the first such row.
MySQL's `DELETE t FROM items` and `DELETE FROM t USING items` (items
naming t, with any joins) delete the rows of t that the joined rows hold,
as `DELETE FROM t WHERE ROW_ID() IN (SELECT ROW_ID(t) FROM items ...)`;
one target table.
Triggers, RETURNING, views, transactions and the change count are an
ordinary UPDATE's or DELETE's. A SET target may name its table or alias
(`SET a.balance = ...`), in UPDATE, MERGE and ON CONFLICT. Underneath,
`SET (c, ...) = (SELECT e, ... FROM items WHERE w FETCH FIRST 1 ROW ONLY)
WHERE EXISTS (SELECT ... FROM items WHERE w)`, whose parameters bind once.

## DISTINCT ON

```sql
SELECT DISTINCT ON (customer_id) customer_id, id, total FROM orders ORDER BY customer_id, placed_at DESC;
```

PostgreSQL's DISTINCT ON keeps the first row of each group of rows whose
expressions are equal (NULLs equal), first by the query's ORDER BY;
without ORDER BY, any row of each group. The expressions and the ORDER BY
may name output columns or positions, and the ORDER BY need not begin
with the expressions (PostgreSQL requires it). Underneath it is
`QUALIFY ROW_NUMBER() OVER (PARTITION BY ... ORDER BY ...) = 1`.

## Strings read as other types

```sql
SELECT * FROM orders WHERE created >= '2024-01-01' AND total > '99.50' AND paid = 'yes';
UPDATE orders SET shipped = '2024-03-01 10:00:00' WHERE id IN ('7', '8');
```

A quoted string with no type of its own takes the type of what it meets,
as PostgreSQL's unknown-typed literals do: compared with a number,
BOOLEAN, datetime or interval column or expression (=, <, IN, BETWEEN,
and COALESCE, NULLIF, GREATEST, LEAST), in arithmetic with a number
(also MOD, `&`, `|`, `#`, `<<` and `>>` with an integer), as a CASE
result beside such results, in a VALUES column or a UNION, INTERSECT or
EXCEPT item beside the other rows' or input's type (text when every one
is such a string), or assigned to such a column in INSERT, UPDATE,
upserts and DEFAULT. Beside a SMALLINT it is a SMALLINT. Beside
`x = ANY (...)` or `x <> ALL (...)`, a string in PostgreSQL's array text
(`'{1,2}'`) is an array of x's type, so `id = ANY ('{1,2}')` probes the
key for each element; a parameter there wants that array. So it is
beside an array in `@>`, `<@` and `&&`. A
string that does not read as that type is an error (22P02 for numbers),
not a false comparison.

Dates and times read PostgreSQL's special words too, in any case:
`epoch` (1970-01-01 00:00:00 UTC), `allballs` (a TIME's midnight), and
`now`, `today`, `tomorrow` and `yesterday`, from the clock in the
session's time zone when the value is read, so `DEFAULT 'now'` is the
time of each insert. `infinity` and `-infinity` are the values after
and before all others ([details](sql.md#dates-times-and-timestamps));
EXTRACT of a field such as YEAR or EPOCH of one is NULL, where
PostgreSQL's is -Infinity or Infinity, and a difference of timestamps
with one is 22008, where PostgreSQL 17's is an infinite interval.

Arrays take PostgreSQL's `a @> b` (every element of b is in a), `a <@ b`
(the other way) and `a && b` (an element in common), and their functions
arraycontains, arraycontained and arrayoverlap. They treat the arrays
as sets: duplicates count once, an empty array is in every other, and a
NULL element equals nothing, so `ARRAY[NULL] <@ ARRAY[1, NULL]` is
false. A NULL array gives NULL. Beside documents, `@>` and `<@` are
JSONB's.

```sql
SELECT id FROM posts WHERE tags @> ARRAY['sql'];            -- tagged sql
SELECT id FROM posts WHERE tags && '{c,go}';                -- tagged c or go
SELECT ARRAY[1, 1] <@ ARRAY[1], ARRAY[1, 2] && ARRAY[3];    -- true, false
SELECT tags[2:], tags[:1], array_positions(tags, 'sql') FROM posts;
SELECT array_sort(ARRAY[3, NULL, 1], true), array_fill(0, ARRAY[3]);
UPDATE posts SET tags = tags || 'new' WHERE id = 1;          -- {...,new}
```

`a[lo:hi]` is PostgreSQL's slice: the elements from lo to hi, either
bound left out for the array's end (`a[2:]`, `a[:3]`), the positions
outside the array left out, so `a[5:9]` of a shorter array is `{}`; a
NULL bound gives NULL. array_dims (`[1:3]`) and array_ndims give NULL
for an empty array, as arrays here have one dimension from 1;
array_positions finds every position not distinct from the value (NULL
finds the NULLs); array_fill takes one dimension, starting at 1;
PostgreSQL 18's array_reverse and array_sort (descending, and
nulls_first, which follows descending) and array_to_json are there too.
`a || x` and `x || a` with an element `x` add it at an end (`ARRAY[1] ||
2.5` is `numeric[]`), a NULL array taken as empty, as array_append and
array_prepend do; a quoted string beside an array reads as one
(`ARRAY[1] || '{2,3}'`). array_append, array_prepend and array_cat take
a NULL array as empty, as in PostgreSQL; `a || b` of two arrays gives
NULL when either is (SQL:2023 6.37), where PostgreSQL gives the other.
Not done: slices on the left of `SET`, and arrays of arrays.

## SHOW CREATE TABLE

```sql
SHOW CREATE TABLE orders;   -- 'orders', 'CREATE TABLE "orders" (...);\nCREATE INDEX ...'
SHOW CREATE VIEW big_orders;
```

The table's definition as this engine's SQL, which makes the same table
again: columns (types, collations, defaults, identity and generated
columns, NOT NULL), constraints (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY
with actions), periods and system versioning, then a CREATE INDEX for
each index, separated by `;` and a new line.

## Loading MySQL dumps

```sh
mysqldump shop > shop.sql
dsadb --database shopdb < shop.sql
```

A mysqldump file loads as it is written. Its executable comments
(`/*!40101 ... */`, up to version 5.7.99) are read as SQL; its `SET
SQL_MODE=...` turns on MySQL's string syntax for the session (backslash
escapes, "double-quoted" strings, `_binary '...'`, `0x41`, `b'101'`,
`#` comments) until the dump restores the mode; `SET
FOREIGN_KEY_CHECKS=0` makes the foreign keys of the tables it creates
wait for the tables they reference, which are created later in name
order, and adds them, checking the rows, when the dump turns the checks
back on. MySQL's types (DATETIME, TINYTEXT .. LONGTEXT, LONGBLOB, JSON,
YEAR, BIT(n), SET, INT(11), UNSIGNED, ZEROFILL, CHARACTER SET latin1,
MySQL's collations), quoted defaults (`DEFAULT '0.00'`), ON UPDATE
CURRENT_TIMESTAMP (a trigger named `table_column_on_update`), KEY,
UNIQUE KEY, FULLTEXT KEY, CREATE ALGORITHM=... DEFINER=... VIEW, LOCK
TABLES, ALTER TABLE ... DISABLE KEYS and backquoted names are read too.
PostgreSQL's `SET standard_conforming_strings = off` reads backslash
escapes the same way. The MySQL syntax is rewritten into standard SQL
before it is parsed, so views and routines are stored in standard SQL.

## Loading PostgreSQL dumps

```sh
pg_dump shop > shop.sql
dsadb --database shopdb < shop.sql
```

A plain-format pg_dump file loads as it is written: psql's
meta-commands (`\restrict`, `\connect`, ...) are skipped, `COPY ...
FROM stdin` reads the rows that follow it up to `\.` (text format, `\N`,
escapes, `{a,"b c"}` arrays), and the session settings and
`pg_catalog.set_config` change nothing. Serial columns come as
sequence defaults, `DEFAULT nextval('t_id_seq'::regclass)` or the
standard `DEFAULT NEXT VALUE FOR t_id_seq`, with `ALTER SEQUENCE ...
OWNED BY t.id` (dropping the column or table drops the sequence);
identity columns as `ALTER COLUMN ... ADD GENERATED ... AS IDENTITY
(SEQUENCE NAME ...)`, whose sequence name reaches the identity through
`setval` and `nextval`. Defaults written as expressions (`'x'::character
varying`, `(0)::numeric`, `'{}'::text[]`, `now()`) are computed once when
constant; `IN` lists deparsed as `x = ANY (ARRAY[...])` work, as `= ANY`
and `<> ALL` over any array do. `ALTER ... OWNER TO` is accepted for
every object: objects belong to their schema's owner here, and `ALTER
SCHEMA s OWNER TO r` changes that owner. `ALTER TABLE ONLY` is
`ALTER TABLE`, and `CREATE INDEX ... ON ONLY t` indexes `t`.

A schema dump's extension objects load as this engine's own: `COMMENT
ON EXTENSION` is accepted (so are comments on constraints and
policies, which are not kept), `public.uuid_generate_v4()` and
`public.gen_random_uuid()` call the built-in functions (a function of
the schema with that name still comes first), an operator class may be
qualified (`public.gin_trgm_ops`), and `citext` (or `public.citext`) is
text under the NOCASE collation: its comparisons, keys and indexes
ignore case. `COMMENT ON TYPE` and `GRANT ... ON TYPE` name an enum
type or a domain, and `'t'::regtype` finds them. Schema privileges and
`ALTER DEFAULT PRIVILEGES` load too ([roles and
privileges](sql.md#roles-and-privileges)).
[PL/pgSQL](#plpgsql) functions and triggers load. Not loaded:
PostgreSQL's types with no counterpart here (`jsonb` loads as
[JSONB](sql-json.md#jsonb), `json` as text). Intervals load as
PostgreSQL's when the restore runs under `interval_model = postgresql`
(a server's).

## Dumping with PostgreSQL's pg_dump

```sh
pg_dump -h 127.0.0.1 -p 5432 -U dsadb dsadb > shop.sql     # against dsadb --serve
psql -h 127.0.0.1 -p 5432 -U dsadb -d dsadb -f shop.sql    # into another dsadb server
```

PostgreSQL 16's pg_dump reads the server's catalog as it reads
PostgreSQL's and writes the tables, views, sequences (with `setval`),
identity columns (as `ADD GENERATED ... AS IDENTITY (SEQUENCE NAME
...)`), SQL functions (`RETURN ...` or their compound bodies),
constraints, indexes, comments and every row, which psql loads back into
a dsadb server; the copy dumps the same again. For that the catalog has
`tableoid`, `acldefault`, `pg_get_function_sqlbody`, `pg_options_to_table`,
`pg_depend` rows for identity and owned sequences, a sequence read as a
one-row relation (`SELECT last_value, is_called FROM s`), `PREPARE name
(types) AS ... $1` with `EXECUTE name (values)`, `array_remove` and
`array_replace`, a `name`'s characters by subscript, and the catalogs of
what dsadb has none of (operators, casts, text search, foreign data
wrappers, default privileges, large objects), empty. Grants are dsadb's
own, so the dump writes none. `dsadb --dump` writes everything dsadb
keeps, its own features included.

## What PostgreSQL's drivers and tools ask for

With Java and JPype installed, `make test-jdbc JDBC_JAR=/path/to/postgresql.jar`
runs a schema migration twice and checks the metadata over loopback
in simple and extended query modes. It starts a disposable server.

- `~~` and `~~*` are LIKE and ILIKE. Their negations are `!~~` and
  `!~~*`. The same operators work inside `OPERATOR(pg_catalog.~~)`
  and its variants, as used for JDBC metadata patterns. `x [NOT] LIKE
  ANY (patterns)` and `ALL`, ILIKE too, test x against each element of
  an array or each row of a query, NULLs as `= ANY` treats them.
- `pg_settings`, `SHOW` and `current_setting` report `max_index_keys`
  as the build's column limit.
  For a foreign key, `pg_constraint.conindid` identifies the referenced
  unique or primary index. The entries in `conkey` and `confkey` pair
  up in the order of the REFERENCES clause.
- `text ~ pattern`, `~*` (any case), `!~` and `!~*`: PostgreSQL's
  regular expression matches (`LIKE_REGEX`'s engine).
- `pg_catalog.pg_settings`, `pg_cursors`, `pg_database`, `pg_namespace`,
  `pg_tables`, `pg_views` and `pg_stat_user_tables` (also
  `pg_stat_all_tables`): the views drivers and tools read, read-only.
  `pg_stat_user_tables` counts, per table since the database opened,
  reads by scan (`seq_scan`, `seq_tup_read`) and by index (`idx_scan`),
  the rows committed by INSERT, UPDATE and DELETE (`n_tup_ins`,
  `n_tup_upd`, `n_tup_del`; a rollback's are not counted), and the live
  and dead rows.
- `version()` answers `PostgreSQL 16.0 (DSA DB commit)`, the version
  `server_version` reports first, as tools parse it (SQLAlchemy reads the
  numbers after `PostgreSQL`), and `current_schema()` is CURRENT_SCHEMA,
  as SQLAlchemy asks for it when it connects.
- `SHOW` and `current_setting` answer PostgreSQL's reports:
  `server_version`, `server_version_num`, `TimeZone` (the session's,
  also `SHOW TIME ZONE`), `DateStyle`, `standard_conforming_strings`,
  `client_encoding`, `transaction_isolation`, `max_identifier_length`
  and the like. `current_database()`, `pg_backend_pid()`,
  `pg_table_is_visible()` and `pg_get_userbyid()` exist, and so does the
  rest of the catalog psql's `\d` reads (see
  [Passwords](server.md#passwords-scram-sha-256-psqls-d-and-pg_stat_statements)).
- `SET statement_timeout = ms` (or `'5s'`, `'2min'`: times take
  PostgreSQL's units, and `SHOW` gives them back so): a statement that
  runs longer (in processor time) is cancelled with SQLSTATE 57014 and
  the next one runs.
- Over the server, a plain `COMMIT` or `ROLLBACK` (`END`, `ABORT`)
  outside a transaction block completes with PostgreSQL's warning
  (25P01, "there is no transaction in progress"); with `AND CHAIN` it is
  an error, as in PostgreSQL. The library itself refuses both.
- Result columns are typed on the wire as PostgreSQL types them: `int2`
  for SMALLINT and the expressions that keep it
  ([SMALLINT](sql.md#smallint)), `int8` for COUNT, SUM of integers,
  ROW_NUMBER, RANK and DENSE_RANK (INTEGER inside the engine), `varchar`
  and `bpchar` with their declared lengths, and `numeric` with its
  precision and scale (none when unconstrained); binary results use the
  same widths, so drivers such as asyncpg and the JDBC driver read the
  types they expect; SUM of BIGINT and the statistical aggregates of
  exact values are `numeric`, as PostgreSQL's. Not yet: `bigint` for
  arithmetic on counts.
- Over the server, NULLs sort above every value, last ascending and first
  descending, as in PostgreSQL (`default_null_order`; the library sorts
  them below, as SQLite does). Unnamed result columns take PostgreSQL's
  names (`?column?`, `count`, `coalesce`, `case`, a cast's column or
  type, a typed literal's type: `date`, `timestamptz`, `text`), which
  ORDER BY, GROUP BY and DISTINCT ON can use, and a derived table may
  repeat a name.
- Over the server, `timestamptz` reads as PostgreSQL's
  (`timestamptz_model = postgresql`): an instant shown, cast to text
  (`+01` for a whole hour), EXTRACTed, truncated, formatted and moved by
  days and months in the session's zone, through its daylight saving; and
  `AT TIME ZONE` is PostgreSQL's (`at_time_zone`), so `now() AT TIME ZONE
  'UTC'` is a `timestamp`. The library keeps SQL's reading: a value's own
  displacement. Typed literals take any of PostgreSQL's common types
  (`TEXT 'x'`, `JSONB '{}'`, `BOOLEAN 'true'`, `NUMERIC '1.5'`), and
  `date_part` is `double precision`.
- Over the server: `LISTEN channel`, `UNLISTEN channel | *` and `NOTIFY
  channel [, 'payload']` or `pg_notify(channel, payload)`, in SQL,
  functions, procedures, triggers and `DO` blocks alike: sent when their
  statement ends outside a transaction block and at its COMMIT inside
  one, in commit order; never after ROLLBACK, a rolled back savepoint or
  a statement that failed; a transaction's same channel and payload once,
  as PostgreSQL does. A channel has 1 to 63 bytes, a payload fewer than
  8000 (22023). An application of the library takes them itself
  (`db_notify_consumer`, `db_notification_take`); server-side cursors
  (psycopg's named cursors): a `DECLARE` opens its cursor as
  PostgreSQL's does, a cursor's columns are described like a portal's,
  and its query takes `$n` parameters.
- Over the server, booleans read as text as PostgreSQL writes them
  (`boolean_text = postgresql`): `true` and `false` from a cast or `||`,
  `t` and `f` from `concat` and `format`; the library writes SQL's `TRUE`
  and `FALSE`.
- Over the server, `INTERVAL` is PostgreSQL's interval
  (`interval_model = postgresql`): months, days and microseconds, read,
  printed, compared (a month as 30 days), computed and sent on the wire,
  text and binary, as PostgreSQL 16 does, with `justify_*`,
  `make_interval`, `age`, `to_char`, `date_trunc`, `date_bin`, RANGE
  window offsets and `generate_series` by an interval
  ([PostgreSQL's interval](sql.md#postgresqls-interval)).
  An interval's time can reach 2562047788 hours as there; a datetime
  stays within the years 1 to 9999. `abs(interval)` and a unary `+` work
  here where PostgreSQL has neither. The library keeps SQL's two interval
  classes unless the setting says otherwise.
- Prepared statements as PostgreSQL keeps them. The protocol's prepared
  statements (a driver's Parse) share PREPARE's names: `DEALLOCATE name`
  drops one (psycopg does when its cache of prepared statements is full)
  and `DEALLOCATE ALL` drops them all, the unnamed one and the one
  running staying. `$n` in `PREPARE`'s statement and in a routine's body
  are theirs, not the protocol's parameters, whichever protocol sends
  them. `pg_prepared_statements` lists both kinds: name, statement,
  prepare time, the parameters' and the columns' types (NULL for a
  `PREPARE`'s, whose text is prepared when `EXECUTE` gives it values, and
  for a statement without columns), `from_sql`, and the runs of the one
  plan a statement keeps as `generic_plans`.
- `DISCARD ALL` (what a connection pooler sends between clients), outside
  a transaction block: closes the cursors, resets the settings and the
  session authorization, deallocates the prepared statements (the
  protocol's too), lets go of the session's advisory locks, listens on no
  channel and drops the temporary tables. `DISCARD TEMP` drops the
  temporary tables; `DISCARD PLANS` and `DISCARD SEQUENCES` have nothing
  to forget here (statements prepare again when the catalog changes under
  them, and `currval` is the database's, not a session's).

## Cassandra's drivers

With `--cql-port`, the server speaks Cassandra's native protocol (v4).
Cassandra's drivers connect with their default settings: they find one
node in `system.local`, read the schema from `system_schema`, prepare
statements, page through results, and send batches, passwords
(`PlainTextAuthProvider`) and TLS. DataStax's Python driver (3.30) and
`cqlsh` (6.2) are tested against it: every type bound by name, paging
states, conditional writes, asynchronous calls, errors, `DESCRIBE` and the
shell's own commands. See [Cassandra's native protocol](cql.md#cassandras-native-protocol).

## MDX clients

MDX is the language of Analysis Services, Mondrian, icCube and the BI
tools that query them. dsadb reads it over PostgreSQL's protocol, the
shell, the Python module and the C library: a tool that sends MDX text
and reads a table gets the cell set flattened as OLE DB for OLAP
flattens it (row headers by level, one column per column tuple). MDX
text is recognized in an SQL session, or every `SELECT` is MDX after
`SET language = mdx`. `DRILLTHROUGH` (with `MAXROWS` and `RETURN`) gives
the fact rows under a cell, as Excel's "show details" asks. XMLA, and
the schema rowsets it carries, are not served; `dsadb_cubes` lists the
cubes. See [MDX](mdx.md).
