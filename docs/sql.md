# SQL

The SQL dsadb runs: most of SQL:2023's relational language. PostgreSQL's and MySQL's dialects are in [compatibility.md](compatibility.md).

**On this page:** [SQL at a glance](#sql-at-a-glance) · [Character and numeric columns](#character-and-numeric-columns) · [Defaults, averages and scalar functions](#defaults-averages-and-scalar-functions) · [Dates, times and timestamps](#dates-times-and-timestamps) · [Bitwise SQL](#bitwise-sql) · [Generating rows and dates](#generating-rows-and-dates) · [Selecting, grouping and sorting projected columns](#selecting-grouping-and-sorting-projected-columns) · [Querying for matches and missing matches](#querying-for-matches-and-missing-matches) · [Grouping by a primary key](#grouping-by-a-primary-key) · [Create a table from a query](#create-a-table-from-a-query) · [Named queries and derived tables](#named-queries-and-derived-tables) · [Subqueries in expressions](#subqueries-in-expressions) · [Combine query results](#combine-query-results) · [Window functions](#window-functions) · [Comma-separated FROM lists](#comma-separated-from-lists) · [Recursive queries](#recursive-queries) · [Approximate numbers](#approximate-numbers) · [CHECK constraints](#check-constraints) · [RETURNING](#returning) · [Correlated subqueries](#correlated-subqueries) · [Generated primary keys and ANY_VALUE](#generated-primary-keys-and-any_value) · [Grouping sets](#grouping-sets) · [Views](#views) · [Storage policies](#storage-policies) · [Changing columns](#changing-columns) · [UNIQUE constraints](#unique-constraints) · [MERGE](#merge) · [SQL:2023 literals](#sql2023-literals) · [Regression and correlation](#regression-and-correlation) · [Ordered aggregates](#ordered-aggregates) · [approx_count_distinct: HyperLogLog from DSA](#approx_count_distinct-hyperloglog-from-dsa) · [LATERAL](#lateral) · [Sequences and identity columns](#sequences-and-identity-columns) · [Generated columns](#generated-columns) · [SIMILAR TO and more string functions](#similar-to-and-more-string-functions) · [Foreign keys](#foreign-keys) · [Changing constraints](#changing-constraints) · [Row membership, column aliases and transaction modes](#row-membership-column-aliases-and-transaction-modes) · [Deferred constraints](#deferred-constraints) · [Regular expressions](#regular-expressions) · [SEARCH and CYCLE in recursive queries](#search-and-cycle-in-recursive-queries) · [Sampling, percentages and CORRESPONDING](#sampling-percentages-and-corresponding) · [Unicode case mapping and trims](#unicode-case-mapping-and-trims) · [Intervals](#intervals) · [SQL-invoked functions](#sql-invoked-functions) · [Triggers](#triggers) · [OVERLAPS and UNIQUE predicates](#overlaps-and-unique-predicates) · [Row pattern recognition (MATCH_RECOGNIZE)](#row-pattern-recognition-match_recognize) · [Domains](#domains) · [The MATCH predicate](#the-match-predicate) · [Assertions](#assertions) · [Unicode normalization](#unicode-normalization) · [LIKE, chained transactions and session values](#like-chained-transactions-and-session-values) · [Data change delta tables](#data-change-delta-tables) · [Primary keys of any type, and upserts on any key](#primary-keys-of-any-type-and-upserts-on-any-key) · [Application-time periods and WITHOUT OVERLAPS](#application-time-periods-and-without-overlaps) · [UPDATE and DELETE FOR PORTION OF, and correlation names](#update-and-delete-for-portion-of-and-correlation-names) · [System-versioned tables](#system-versioned-tables) · [Ledger tables](#ledger-tables) · [Write times and TTLs](#write-times-and-ttls) · [DROP ... RESTRICT and CASCADE, DEFAULT in MERGE](#drop--restrict-and-cascade-default-in-merge) · [Extended CASE, row values, hypothetical set functions and more syntax](#extended-case-row-values-hypothetical-set-functions-and-more-syntax) · [SQLSTATE codes and hash grouping within the sort budget](#sqlstate-codes-and-hash-grouping-within-the-sort-budget) · [Temporary tables, column type changes, and faster paged probes](#temporary-tables-column-type-changes-and-faster-paged-probes) · [Binary strings and dynamic SQL](#binary-strings-and-dynamic-sql) · [Time zones](#time-zones) · [Cursors](#cursors) · [Session statements](#session-statements) · [Schemas](#schemas) · [Arrays and multisets](#arrays-and-multisets) · [Roles and privileges](#roles-and-privileges) · [Procedures and SQL/PSM](#procedures-and-sqlpsm) · [Functions with SQL/PSM bodies](#functions-with-sqlpsm-bodies) · [Conformance metadata](#conformance-metadata) · [Named arguments, schema and dynamic statements in procedures](#named-arguments-schema-and-dynamic-statements-in-procedures) · [Result sets from procedures](#result-sets-from-procedures) · [Modules](#modules) · [Subqueries in CHECK](#subqueries-in-check) · [Overloaded routines](#overloaded-routines) · [Table functions](#table-functions) · [COMMENT ON](#comment-on) · [Materialized views](#materialized-views) · [Incremental materialized views](#incremental-materialized-views) · [UUIDs](#uuids) · [Collations](#collations) · [Enumerated types](#enumerated-types) · [Vectors](#vectors) · [Full-text search](#full-text-search) · [Row-level security](#row-level-security) · [Foreign tables](#foreign-tables) · [Spatial functions](#spatial-functions) · [Partitioned tables](#partitioned-tables) · [Named time zones](#named-time-zones)

## SQL at a glance

| Area | Implemented subset |
| --- | --- |
| Schema | `INTERVAL YEAR TO MONTH`/`INTERVAL DAY TO SECOND` with qualifiers, `CREATE SEQUENCE`/`ALTER SEQUENCE`/`DROP SEQUENCE`, identity columns, `FOREIGN KEY`/`REFERENCES` with referential actions, `ALTER TABLE ... ADD/DROP CONSTRAINT`, `CREATE [UNIQUE] INDEX`/`DROP INDEX`, `CREATE TABLE`, `CREATE TABLE AS` from SELECT, TABLE or VALUES with optional `WITH [NO] DATA`, up to 64 columns, `INTEGER`/`INT`, `SMALLINT`, `BIGINT`, `DECIMAL`/`NUMERIC`, `TEXT`, `VARCHAR`, `CHAR`, `BOOLEAN`, `NOT NULL`, a `PRIMARY KEY` of any columns declared inline or as a table constraint, `PERIOD FOR` application-time periods, `WITHOUT OVERLAPS` keys, `WITH SYSTEM VERSIONING` with `ROW START`/`ROW END` columns, `IF NOT EXISTS` |
| Writes | `INSERT INTO table [(col, ...)] VALUES (...)`, multiple rows, `INSERT … SELECT`, `DEFAULT VALUES`, `ON CONFLICT` with `DO NOTHING` or `DO UPDATE SET … [WHERE …]`, anonymous `?` bindings |
| Mutations | `UPDATE table [FOR PORTION OF period FROM x TO y] [[AS] name] SET col=expr [, ...] [WHERE predicate]`, `DELETE FROM table [FOR PORTION OF period FROM x TO y] [[AS] name] [WHERE predicate]`, `MERGE INTO … USING … ON … WHEN [NOT] MATCHED …`, `RETURNING` |
| Transactions | `START TRANSACTION`, `BEGIN`, `SET TRANSACTION` (isolation level, `READ ONLY`/`READ WRITE`), `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `ROLLBACK TO`, `RELEASE` |
| Live storage | Durable autocommit, explicit grouped commit, DSA WAL recovery, automatic and explicit `CHECKPOINT` |
| Reads | WITH and WITH RECURSIVE, derived tables in FROM and JOIN, `FOR SYSTEM_TIME` versions of system-versioned tables, expression projections, `*`, `alias.*`, qualified names, table and column aliases, `WHERE`, `SELECT DISTINCT`, literal or bound `LIMIT`/`OFFSET`, `LIMIT ALL`, `OFFSET … ROWS FETCH FIRST/NEXT … ROWS ONLY/WITH TIES` |
| Joins | Chained `[INNER] JOIN ... ON`, left, right and full outer joins with `ON`, `CROSS JOIN`, comma-separated FROM lists, `LATERAL` derived tables, and self-joins |
| Aggregation | `GROUP BY` expressions, aliases or ordinals, `HAVING`, `COUNT(*)`, `COUNT(expr)`, `APPROX_COUNT_DISTINCT`, `SUM`, `AVG`, `MIN`, `MAX`, `EVERY`/`BOOL_AND`, `BOOL_OR`, `VAR_POP`/`VAR_SAMP`/`STDDEV_POP`/`STDDEV_SAMP`, `CORR`, `COVAR_POP`/`COVAR_SAMP`, the `REGR_` functions, `LISTAGG`/`STRING_AGG`, `PERCENTILE_CONT`/`PERCENTILE_DISC`/`MEDIAN`/`MODE`, including `DISTINCT` arguments, `FILTER (WHERE ...)` and arithmetic on aggregate results |
| Ordering | Multi-key `ORDER BY` with expressions, output names or one-based ordinals, `ASC`/`DESC`, `NULLS FIRST`/`NULLS LAST` |
| Windows | Ranking, offset, value and aggregate window functions, `PARTITION BY`, `ROWS`/`RANGE`/`GROUPS` frames with `EXCLUDE`, named `WINDOW` definitions, `QUALIFY` |
| Expressions | Parentheses, unary `+`/`-`, `+ - * /`, `= <> != < <= > >=`, `AND OR NOT`, `IS [NOT] NULL` |
| Predicates | period predicates (`OVERLAPS`, `EQUALS`, `CONTAINS`, `[IMMEDIATELY] PRECEDES`, `[IMMEDIATELY] SUCCEEDS`), `[NOT] BETWEEN`, `[NOT] IN` with a nonempty expression list, `[NOT] LIKE` with optional `ESCAPE`, `[NOT] SIMILAR TO`, `[NOT] LIKE_REGEX` with `FLAG` |
| Conditional expressions | Searched and simple `CASE`, `COALESCE`, `NULLIF`, `GREATEST`, `LEAST` |
| Scalar functions | `ABS`, `SIGN`, `MOD`, remainder operator `%`, `TRIM`, `LTRIM`, `RTRIM`, `OCTET_LENGTH`, `CHAR_LENGTH`/`CHARACTER_LENGTH`, `SUBSTRING`, `POSITION`, `OCCURRENCES_REGEX`, `POSITION_REGEX`, `SUBSTRING_REGEX`, `TRANSLATE_REGEX` and the `REGEXP_` forms |
| Literals | Integers with `0x`/`0o`/`0b` prefixes and `_` separators, decimals, `1e3` approximate numbers, `TRUE`, `FALSE`, `NULL`, single-quoted text with doubled quotes and newline continuation, `U&'…'` with `UESCAPE`, `N'…'`, `DATE`/`TIME`/`TIMESTAMP` literals |
| Names | ASCII unquoted identifiers folded to lowercase; double-quoted identifiers preserved; 1–63 bytes |
| Plans | `EXPLAIN SELECT ...`, `EXPLAIN INSERT`, `UPDATE`, `DELETE` and `MERGE` (the change and the rows it reads, nothing written), `EXPLAIN (COSTS)` ([engines and estimates](engines.md#explain-costs)) and `db_explain()` |
| Input | Whitespace, `--` comments, nonnested `/* ... */` comments; one statement per prepare |

`INTEGER` has fixed signed 32-bit semantics on both 32-bit and 64-bit `long`
hosts. Overflow and division by zero return `DB_RANGE`; division truncates
toward zero. `BOOLEAN` is distinct from `INTEGER`: there are no implicit casts.
Text compares by code point under the default collation (`UCS_BASIC`),
length-aware, including embedded NULs supplied through bindings; the
other collations are under [Collations](#collations). SQL input itself
is a NUL-terminated string.

SQL three-valued logic is implemented. A WHERE predicate retains only TRUE.
CASE evaluates its first matching result and COALESCE stops at its first
non-NULL input. Type checking covers every branch. Other scalar operators
evaluate their operands eagerly. GREATEST and LEAST ignore NULL operands
and return NULL if all are NULL. LIKE uses binary, case-sensitive matching.
An underscore matches one byte and a percent matches any byte sequence.
ESCAPE takes a single byte. The trim functions remove ASCII spaces. Only an explicit ORDER BY guarantees ordering.
Include a unique tie-breaker when paginating. A key without `NULLS FIRST` or
`NULLS LAST` places NULLs as `default_null_order` says: the library sorts
them below every value, first ascending and last descending, as SQLite,
MySQL and SQL Server do (`nulls_first_on_asc_last_on_desc`); a server sorts
them above every value, last ascending and first descending, as PostgreSQL
and Oracle do (`nulls_last_on_asc_first_on_desc`); `nulls_first` and
`nulls_last` ignore the direction. The setting takes DuckDB's names and
governs ORDER BY, window orderings and ordered aggregates. LIMIT and OFFSET apply
after grouping, HAVING, DISTINCT and ordering. FETCH accepts nonnegative
integer counts and defaults to one row. Parameters for LIMIT, OFFSET and
FETCH are checked on each execution and must be nonnegative INTEGERs. WITH TIES requires ORDER BY and
extends the page through the last row sharing all the boundary ordering keys.
`IS [NOT] DISTINCT FROM` compares NULLs as values. Boolean expressions also
support `IS [NOT] TRUE`, `IS [NOT] FALSE` and `IS [NOT] UNKNOWN`.

Primary-key filters and join equality keys may appear inside AND conditions.
The planner prefers the right primary key when a join also offers a hashable
column equality. Remaining WHERE and ON conditions still filter candidates.
A hash join using `IS NOT DISTINCT FROM` can match multiple NULL-key rows.

An ON predicate matches only TRUE. LEFT JOIN supplies NULLs for every column
of an unmatched right input, before WHERE runs. RIGHT and FULL joins record
ON matches using one bit per physical right row slot and pass each unmatched
right row through the rest of the join chain. WHERE runs after null extension. Table aliases replace the
original qualifier. Ambiguous column references raise a prepare error.
A query supports up to 64 table references and 64 result columns.

GROUP BY accepts scalar expressions, one-based select-list positions and
output aliases. For a bare name, an input column takes precedence over an
output alias. A projected, sorted or HAVING expression can use a complete
grouping expression or build on it. For example, grouping by `amount/10`
allows `(amount/10)*10` in the output. A grouping expression may hold a
subquery (`GROUP BY (SELECT max(v) FROM s WHERE s.k = t.id)`): the same
subquery elsewhere, written alike but for its spaces, is that key. Each
aggregate can have its own
`FILTER (WHERE predicate)`. Only TRUE rows contribute, and the engine
evaluates the argument and applies DISTINCT after the filter. COUNT(*) counts
rows. Aggregates with an argument skip NULL. Empty global input gives
one row with COUNT zero and the other aggregates NULL. Empty grouped input produces
zero rows. SUM uses checked addition in the argument type and reports DB_RANGE on a running-total overflow. MIN and MAX also accept binary text and booleans.
With SELECT DISTINCT, ORDER BY keys must identify projected expressions.
Correlated subqueries and window functions have sections of their own below.

INSERT SELECT copies each batch into statement-owned rows before publishing any
of them. A table can read its own original rows as the source. The copied rows
must fit the database memory budget. A failure discards the complete statement.
DO NOTHING skips duplicate primary keys within the batch and against the target,
while type and NOT NULL errors still abort the statement. DEFAULT VALUES applies every column default. Columns without a declared default receive NULL subject to their constraints.


## Character and numeric columns

| Declaration | Assignment and retrieval |
| --- | --- |
| `TEXT` | Counted bytes, including NUL. |
| `VARCHAR(n)`, `CHARACTER VARYING(n)`, `CHAR VARYING(n)` | Valid UTF-8 with up to n Unicode scalar values. Omit the bound for unbounded VARCHAR. Excess characters cause a constraint error. |
| `CHAR(n)`, `CHARACTER(n)` | Exactly n Unicode scalar values. Short values acquire trailing ASCII spaces. Excess characters must all be ASCII spaces to fit. The default width is one. |
| `BIGINT` | Signed 64-bit integer, including either endpoint. |
| `DECIMAL(p,s)` | Exact decimal with 1–38 digits and scale 0–p. |
| `DOUBLE PRECISION`, `FLOAT`, `REAL` | Finite IEEE 754 binary64. |
| `SMALLINT` | Signed integers from −32768 to 32767, stored in two bytes in snapshots and WAL. A type of its own in expressions ([below](#smallint)). |

Character widths range from 1 through 2147483647, subject to the connection's
memory budget. Text columns all use the public `DB_TEXT` vector type.
`CHAR_LENGTH` counts Unicode scalar values, including embedded NUL and CHAR
padding. `OCTET_LENGTH` counts bytes. Comparisons, grouping, DISTINCT and
hash joins ignore trailing ASCII spaces in each CHAR operand. Literal,
VARCHAR and TEXT operands retain their trailing spaces. Thus a CHAR(3) value
containing `'A  '` compares equal to the literal `'A'`. Selecting a CHAR
column returns its padded value. The C API exposes SMALLINT through
`DB_INTEGER`, including for primary keys and parameter binding.

### SMALLINT

SMALLINT is a type of its own, as in PostgreSQL. Its values are INTEGERs
inside the engine, but the type stays with them:

- `+`, `-`, `*`, `/`, `%`, unary `-` and `+`, `ABS`, `MOD`, `&`, `|`,
  `#`, `~`, `<<` and `>>` of SMALLINTs give a SMALLINT. A quoted literal
  or NULL beside a SMALLINT is one too. A SMALLINT beside an INTEGER
  literal or column gives an INTEGER (`a + 1`), and beside BIGINT,
  DECIMAL or DOUBLE PRECISION gives that type.
- A result past SMALLINT's range fails with 22003 (`smallint out of
  range`), as PostgreSQL's `int2` operators do: `32767::smallint +
  1::smallint` fails, `32767::smallint + 1` is 32768. `<<` keeps the
  low sixteen bits, so `1::smallint << 15` is −32768.
- `CASE`, `COALESCE`, `NULLIF`, `GREATEST`, `LEAST`, `ARRAY[...]`,
  `UNION` and the like, and `VALUES` rows, are SMALLINT when all their
  values are. `MIN`, `MAX`, `BIT_AND`, `BIT_OR`, `BIT_XOR`, `MODE`,
  `PERCENTILE_DISC`, `ANY_VALUE`, `ARRAY_AGG`, `LAG`, `LEAD`,
  `FIRST_VALUE`, `LAST_VALUE` and `NTH_VALUE` of a SMALLINT keep it.
  `SUM` gives BIGINT and `AVG` DECIMAL.
- `pg_typeof` names it `smallint` (`smallint[]` for an array), a table
  made by `CREATE TABLE AS` and a view's column take it, and the server
  describes such a result column as `int2`.

### uuid, json and network address columns

PostgreSQL's `uuid`, `json`, `inet`, `cidr`, `macaddr` and `macaddr8`
are columns of their own types, whose values are text inside the
engine, in the form PostgreSQL's output writes:

- INSERT, UPDATE, COPY, defaults and parameters read each value as the
  type's input does and store its normal form: a uuid in lower case
  with its hyphens (`{A0EEBC99-...}` and `a0eebc999c0b...` are read
  too), an address as PostgreSQL writes it (`10.0.0.1` for a /32,
  `10.0.0.0/8` for the cidr `10/8`, `08:00:2b:01:02:03` for
  `0800.2b01.0203`). A json value is kept as written, once it reads as
  a document. A value that is none fails with 22P02 (`invalid input
  syntax for type uuid: "..."`, `invalid cidr value: "..."` for bits
  past a cidr's mask), as PostgreSQL's input does.
- A quoted string compared with such a value (`=`, `<`, `IN`,
  `BETWEEN`, `COALESCE`, ...) reads as the type, so `u =
  'A0EEBC99-9C0B-...'` finds the row, through keys and indexes too.
- `pg_typeof`, `format_type`, `information_schema.columns` (`data_type`
  and `udt_name`) and `\d` name the types; casts, arrays (`uuid[]`),
  `gen_random_uuid()`, `network()`, `broadcast()`, function parameters,
  PL/pgSQL variables, views and `CREATE TABLE AS` keep them. An `inet`
  cast to text keeps its mask (`1.2.3.4/32`), as PostgreSQL's
  `text(inet)`.
- The server describes them with PostgreSQL's types (`uuid`, `json`,
  `inet`, `cidr`, `macaddr`, `macaddr8` and their arrays), so drivers
  read UUID, document and address objects, and it sends and reads
  their binary forms.

### Range types

```sql
CREATE TABLE bookings (room integer, during tstzrange, seats int4range);
INSERT INTO bookings VALUES (1, '[2020-01-01 10:00,2020-01-01 12:00)', '(4,9]');
SELECT seats FROM bookings;                          -- [5,10)
SELECT room FROM bookings WHERE during @> now() AND seats @> 6;
SELECT int4range(1, 5, '[]') * '[3,12)', lower(seats), upper_inc(seats);
```

PostgreSQL's built-in ranges `int4range`, `int8range`, `numrange`,
`daterange`, `tsrange` and `tstzrange` are column types, casts
(`'[1,5)'::int4range`) and constructors (`int4range(lower, upper[,
'[)'])`, NULL for an unbounded side). A range is stored as the text
PostgreSQL's output writes: `empty`, or its bounds in brackets, an
unbounded side empty (`(,5)`), timestamps quoted; the discrete ranges
(`int4range`, `int8range`, `daterange`) are canonical, `[lower,upper)`,
so `'(1,5]'` reads as `[2,6)`. Input takes PostgreSQL's forms (spaces,
quoted bounds, `empty` in any case) and fails as PostgreSQL's does:
22P02 for a malformed range, 22000 when the lower bound is above the
upper one, the subtype's errors for a bound that is none of its values.

Ranges compare, sort, group and are unique as ranges (empty first, then
by lower and upper bound), so `'[1.50,2)'::numrange = '[1.5,2)'` is
true and a UNIQUE numrange column refuses both. The operators are
PostgreSQL's: `@>` and `<@` of a range or of an element, `&&`, `<<`,
`>>`, `&<`, `&>`, `-|-`, `+` (union, 22000 if not contiguous), `*`
(intersection) and `-` (difference); the functions `lower` and `upper`
(of the subtype), `isempty`, `lower_inc`, `upper_inc`, `lower_inf`,
`upper_inf` and `range_merge`. pg_typeof, the catalogs, `pg_range` and
the server name the types, and the server sends and reads PostgreSQL's
binary forms, so drivers read range objects.

```sql
CREATE TABLE free (room integer, open int4multirange);
INSERT INTO free VALUES (1, '{[10,15), [12,19), empty, [30,40]}');
SELECT open FROM free;                       -- {[10,19),[30,41)}
SELECT room, range_agg(during) FROM bookings GROUP BY room;
SELECT x FROM unnest('{[1,3), [5,7)}'::int4multirange) x;
```

Each range type has its multirange, PostgreSQL 14's: `int4multirange`,
`int8multirange`, `nummultirange`, `datemultirange`, `tsmultirange` and
`tstzmultirange`, a set of ranges written `{[1,3),[5,7)}`. Input takes
PostgreSQL's forms (spaces, `empty` members) and keeps the canonical
text, the ranges sorted, those that overlap or meet merged and empty
ones left out; a malformed one is 22P02, a NULL member of a
constructor 22004. Multiranges compare range by range (the empty one
first), and are columns, casts (a range to its multirange too),
constructors (`int4multirange(range, ...)`, `multirange(range)`) and
results of `range_agg(range or multirange)`; `range_intersect_agg`
gives what all its ranges (or multiranges) share. The operators and
functions above take them, mixed with ranges and elements where
PostgreSQL's do, `range_merge(multirange)` gives the span, and
`unnest(multirange)` its ranges. The catalogs, pg_typeof, the server's
type oids and PostgreSQL's binary forms name and carry them, and an
EXCLUDE constraint takes `&&` and `-|-` on them.

`SUBSTRING(text FROM start FOR count)` uses one-based character positions.
Omit FOR to take the suffix or omit FROM to take the prefix. Positions before
one consume part of the requested count. A negative count reports DB_RANGE.
The comma form `SUBSTRING(text,start[,count])` uses the same rules.
`POSITION(needle IN text)` returns the one-based character position of the
first occurrence, zero for a miss and one for the empty needle. Both
functions validate UTF-8 and propagate NULL.

## Defaults, averages and scalar functions

- Declare a literal column default, for example `price DECIMAL(12,2) DEFAULT 1.25`.
  Omitted insert columns and explicit `DEFAULT` in VALUES, UPDATE and conflict
  assignments use the declared value. `DEFAULT VALUES` fills every column.
  Numeric, text, boolean and NULL literals are supported. Defaults are
  converted to their column type at table creation and persisted in snapshots
  and WAL. An explicit NULL is subject to the column's nullability.
- A default may also be any other expression, as in PostgreSQL:
  `expires TIMESTAMPTZ DEFAULT now() + INTERVAL '30 days'`,
  `created_at TIMESTAMPTZ DEFAULT timezone('utc', now())`,
  `code INTEGER DEFAULT nextval('s') * 10`, `token TEXT DEFAULT
  md5(random()::text)`, `owner TEXT DEFAULT current_user`. An expression
  whose value is fixed is computed once, at CREATE; any other is kept as
  written and computed for each row that takes it, when an INSERT omits
  the column, a VALUES or SET has `DEFAULT`, an upsert's or MERGE's row
  does, and cast to the column's type where an INSERT would not assign its
  type (`now()` for a DATE column). It reads no column, subquery,
  aggregate or window (PostgreSQL's 0A000, 42803 and 42P20), and its type
  must convert to the column's (42804). ADD COLUMN gives existing rows its
  value computed once; PostgreSQL computes a volatile one for each row. A
  domain's default stays a fixed value.
- `COUNT` returns BIGINT, as do `SUM` of INTEGER (and SMALLINT) values and
  `COUNT_IF`, as PostgreSQL's `count` and `sum` of `int4`: a sum past the
  INTEGER range goes on, and a count past it too. `SUM` of BIGINT is a
  DECIMAL, as PostgreSQL's `numeric`, and goes on past BIGINT's range;
  of DECIMAL it is DECIMAL and of DOUBLE DOUBLE. Counts and sums are
  folded as INTEGERs while they fit, so the usual aggregates cost what
  they did.
- `AVG(expr)` returns DECIMAL and accepts `DISTINCT` and `FILTER (WHERE …)`.
  NULL inputs are skipped. Empty input yields NULL. Each group uses a widened
  exact sum. Division rounds halfway away from zero at the greater of six
  fractional places and the largest input scale, reducing scale to fit 38
  digits. DISTINCT uses the shortest exact scale of each distinct value.
- `ROUND(n[,places])` rounds halfway away from zero. `TRUNC(n[,places])`
  discards fractional digits toward zero. Negative places round to tens,
  hundreds and higher powers of ten. With places an exact number comes
  back as PostgreSQL's numeric does, a DECIMAL of that many places
  (`ROUND(25, 1)` is 25.0, `ROUND(2.5, 3)` is 2.500), none for negative
  places; a DOUBLE stays one. Without places both keep the input's type,
  as SQL's FLOOR and CEILING do (PostgreSQL gives an integer's as a DOUBLE
  PRECISION). ROUND of a DOUBLE without places takes a tie to the even
  integer, as PostgreSQL's does (2.5 to 2). `FLOOR` and `CEILING` round
  toward negative and positive infinity. `div(a, b)` is PostgreSQL's
  integer quotient, a DECIMAL.
- `LEFT` and `RIGHT` count UTF-8 scalar values. A negative count drops
  that many characters from the opposite end. `STARTS_WITH` and `ENDS_WITH`
  compare counted bytes. `BIT_LENGTH` returns the byte length times eight.
  `TRIM(LEADING 'x' FROM s)` accepts one UTF-8 trim character, plus the
  directions TRAILING and BOTH.
- `USING` and `NATURAL` accept mixed INTEGER, BIGINT and DECIMAL keys.
  Their shared output column uses the wider numeric type. Table-qualified
  references preserve the type of the original input column.

Joins take composite hash keys, JOIN USING and NATURAL JOIN.
Run `nix run . -- --join-stats < examples/join-keys.sql` to reconcile two
tables by batch and item and inspect the join counters.

COUNT(DISTINCT) and SUM(DISTINCT) spill to temporary runs, and completed
groups stream into result batches. To exercise temporary runs and inspect
the group, aggregate and output sort counters on NixOS:

```sh
nix run . -- --sort-memory 1 --sort-stats < examples/group-memory.sql
```

The numeric branch adds signed 64-bit BIGINT, including indexed primary keys, and
exact DECIMAL(p,s) with up to 38 digits. NUMERIC is an alias. DECIMAL(p)
uses scale zero. A bare DECIMAL or NUMERIC is unconstrained, as
PostgreSQL's `numeric` (and Oracle's NUMBER) is: each value keeps its own
scale within 38 digits, so 1.5 stays 1.5 and 1.50 stays 1.50 (they still
compare and group as equal), and `CAST(x AS NUMERIC)` keeps the value as
it is; a DOUBLE PRECISION value turns into fifteen significant digits.
Larger integer
literals select BIGINT, integer literals past BIGINT's range select
DECIMAL (up to 38 digits), and a decimal point selects DECIMAL. Numeric CAST
accepts numeric values and base-ten text. Ordinary INTEGER arithmetic
retains its checked 32-bit behavior.

For example, `SELECT CAST(0.10 + 0.20 AS DECIMAL(8,2));` returns `0.30`.
Assignment to DECIMAL rounds halfway away from zero before checking
precision; assignment and casts to INTEGER, SMALLINT and BIGINT round the
same way (`CAST(2.5 AS INT)` is 3), as SQL:2023 permits. Decimal
division and `AVG` choose PostgreSQL's scale: enough places for 16
significant digits and never fewer than either operand has, the last
place rounded half away from zero (`1 / 3.0` is
`0.33333333333333333333`, `AVG` of 1, 2 and 2 is `1.6666666666666667`).
Other arithmetic preserves exact results or reports DB_RANGE when the
result exceeds the supported precision. BIGINT division truncates toward
zero. Wide numeric C vectors use exact base-ten strings in `texts`.
Bind them with `db_bind_bigint` and `db_bind_decimal`.


## Dates, times and timestamps

The calendar uses Gregorian years 0001 through 9999. Declare `DATE`,
`TIME(p)` or `TIMESTAMP(p)`. Fractional precision defaults to 6 and
ranges from 0 to 6. Values use wall-clock time without a time zone. Clock
expressions use UTC. On NixOS, run the event-duration report with

    nix run . -- --sort-memory 1 < examples/event-report.sql

- Write typed literals such as `DATE '2024-02-29'`, `TIME '10:15:00.25'`
  and `TIMESTAMP '2024-02-29 10:15:00.25'`. Input accepts up to six
  fractional digits and a space or uppercase T between date and time.
  CAST also accepts text. Assignment and casts round to declared precision,
  with half a quantum rounding forward. TIME wraps at midnight. A TIMESTAMP
  advances to the following day. Results omit trailing fractional zeros.
- `CURRENT_DATE`, `CURRENT_TIME` and `CURRENT_TIMESTAMP` share one instant
  per execution. A column can declare its matching clock as a default.
  Omitted insert columns and explicit DEFAULT then use the write's instant.
- Add an INTEGER day count to a DATE, subtract days, or subtract two dates
  to obtain an INTEGER day count. Adding a DATE and a TIME makes a TIMESTAMP.
  DATE compares with TIMESTAMP at midnight, including in hash joins and
  named joins. A DATE can also be stored in a TIMESTAMP column, and a
  TIMESTAMP in a DATE or TIME column, as PostgreSQL's assignment casts
  store it: its date or its time of day, in the session's zone when it
  has one (`INSERT INTO t (day) VALUES (now())` stores today), NULL for
  the time of an infinite one. A TIMESTAMP WITH TIME ZONE goes into a
  TIME WITH TIME ZONE column too.
- `EXTRACT(field FROM value)` supports YEAR, QUARTER, MONTH, DAY, DOY, WEEK,
  ISOYEAR, ISODOW, DOW, DECADE, CENTURY, MILLENNIUM, HOUR, MINUTE, SECOND,
  MILLISECONDS, MICROSECOND, EPOCH, JULIAN and the TIMEZONE fields, named
  as PostgreSQL names them (`years`, `hrs`, `mins`, `secs`, `ms`, `us`,
  `j`, in any case, as a name or a string). WEEK and ISOYEAR follow ISO
  week dates. ISODOW counts Monday as 1. Every field is a DECIMAL, as
  PostgreSQL's EXTRACT gives it (`EXTRACT(MONTH FROM d) / 2` keeps its
  half); SECOND has six fractional places, JULIAN the day's fraction as
  PostgreSQL divides it, the others none. MICROSECOND includes the whole
  seconds within the minute. A field the value's type has not (HOUR of a
  date, DAY of a time, DOW of an interval) is PostgreSQL's 0A000; one of
  no name, 22023. `date_part` reads a date as its midnight's timestamp,
  as PostgreSQL's does (its HOUR is 0). `YEAR(d)`, `MONTH(d)` and the
  like stay INTEGERs.
- `MAKE_DATE(year,month,day)`, `MAKE_TIME(hour,minute,second[,microsecond])`
  and `MAKE_TIMESTAMP(date,time)` construct typed values. MAKE_TIME takes
  INTEGER components, or PostgreSQL's seconds with a fraction; so do
  PostgreSQL's `MAKE_TIMESTAMP(year,month,day,hour,minute,second)` and
  `MAKE_TIMESTAMPTZ(... [,zone])`, which reads the time in the zone, or
  the session's (22008 for a day or time out of range). CAST extracts the
  date or time from a timestamp.
- `DATE_TRUNC('unit', value)` preserves the input type and clears smaller
  fields, but for a DATE: PostgreSQL truncates the TIMESTAMP WITH TIME ZONE
  of its midnight in the session's zone, and so does this. Its units are
  PostgreSQL's, in its spellings (`years`, `mon`, `hrs`, `ms`): to the
  microsecond up to the decade (from a year ending in 0), century and
  millennium (from a year ending in 1: 1901, 2001). A unit it has not for
  the type is 0A000, one of no name 22023, as in PostgreSQL.
  `TIMESTAMPADD(unit, count, value)` shifts a DATE or TIMESTAMP
  by an INTEGER count. A sub-day unit promotes a DATE to TIMESTAMP.
  Year, quarter and month shifts clamp the day to the destination month's
  last day. `TIMESTAMPDIFF(unit, start, end)` returns signed whole units
  as BIGINT. Calendar differences count completed, month-end-clamped
  anniversaries. Fixed-duration differences truncate toward zero.
  Supported units are YEAR, QUARTER, MONTH, WEEK, DAY, HOUR, MINUTE,
  SECOND, MILLISECOND and MICROSECOND. Week truncation begins on Monday.
- `DATE_BIN(stride, source, origin)` is PostgreSQL's: the start of the
  stride-wide bin that holds the source, bins counted from the origin in
  both directions. The stride is a day-to-second interval or its text
  (`'15 minutes'`); months and years are refused, as in PostgreSQL. A
  `TIMESTAMP WITH TIME ZONE` is binned as an instant and shown in its own
  zone; a DATE source gives a TIMESTAMP. `TIME_BUCKET(width, source[,
  origin])` is TimescaleDB's: the origin defaults to Monday 2000-01-03
  (2000-01-01 for widths of months and years, which it allows), a DATE
  gives a DATE, and on integers `TIME_BUCKET(width, x[, offset])` is
  `floor((x - offset) / width) * width + offset`.
- PostgreSQL's `infinity` and `-infinity` (in any case, `+infinity` too)
  are a DATE, TIMESTAMP or TIMESTAMP WITH TIME ZONE after and before
  every other value, also in a typed literal (`DATE 'infinity'`). Casts
  among the three keep them, as do adding or subtracting days or an
  interval, `DATE_TRUNC`, `DATE_BIN`, `TIME_BUCKET` and `AT TIME ZONE`;
  `isfinite(x)` is false for them. A TIME of one, its `TO_CHAR` and a
  field such as its MONTH are NULL; a TIME is never infinite (22007);
  the difference of two dates with one is 22008 (`cannot subtract
  infinite dates`), and so is that of timestamps. PostgreSQL's EXTRACT
  of YEAR, EPOCH, JULIAN and the other fields that grow with the value
  gives -Infinity or Infinity, and PostgreSQL 17's difference of
  timestamps an infinite interval: here they are NULL and 22008, as a
  DECIMAL and an INTERVAL have no infinite values yet. A range bound of
  `infinity` has no successor (`[2020-01-01,infinity]` stays closed). A
  GENERATE_SERIES to an infinite bound is 22008 at the end of the years,
  as PostgreSQL's is at its own (294276), and one from an infinite start
  repeats that start while it is within the bound. Indexes, snapshots,
  the log, COPY, dumps, Arrow (as DuckDB keeps them: the greatest int32
  or int64 and its negation) and the server's binary format
  (PostgreSQL's: the int32's or int64's ends) keep them.
- `BETWEEN SYMMETRIC` accepts its inclusive bounds in either order.
  `BETWEEN ASYMMETRIC` spells out the usual ordered-bounds behavior.
- Other engines' date functions answer as those engines do: SQLite's
  `date`, `time`, `datetime`, `julianday`, `unixepoch` and `strftime`
  with its modifiers, MySQL's `INTERVAL n unit`, `WEEK` and `YEARWEEK`,
  Oracle's `TRUNC` of a datetime and `SYSDATE`, and SQL Server's
  `DATEPART`, `DATENAME`, `CONVERT` with its date styles and `FORMAT`
  ([details](compatibility.md#other-engines-date-and-time-functions)).
- C callers bind ISO strings with `db_bind_date`, `db_bind_time` and
  `db_bind_timestamp`. Results carry their temporal type tag and expose
  NUL-terminated ISO strings in the vector's counted `texts` array.

## Bitwise SQL

Use `BITAND(a,b)`, `BITOR(a,b)`, `BITXOR(a,b)`, `BITNOT(a)` and
`BIT_COUNT(a)` with INTEGER or BIGINT. A BIGINT operand widens a binary
operation to 64 bits. INTEGER uses 32 bits. BIT_COUNT returns an INTEGER
and counts the bits of a negative value in its declared width.

PostgreSQL's operators do the same: `a & b`, `a | b`, `a # b` (exclusive
or), `~ a`, and the shifts `a << n` and `a >> n`. A shift is as wide as
what it shifts, takes `n` modulo that width in bits (`1 << 33` is 2), and
`>>` keeps the sign (`-8 >> 1` is -4); overflow wraps (`2147483647 << 1`
is -2). These operators, `~` included, bind more loosely than `+` and
`*` (`1 + 2 & 3` is 3, `~ 1 + 1` is `~ 2`), as in PostgreSQL.

PostgreSQL's other numeric operators are read too: `a ^ b` is POWER,
from left to right (`2 ^ 3 ^ 2` is 64), binding tighter than `*` and
looser than a sign (`-2 ^ 2` is 4); of integers it gives a DOUBLE
PRECISION (`2 ^ -1` is 0.5), of a DECIMAL that meets no DOUBLE a
DECIMAL (`2.5 ^ 2` is 6.2500000000000000). `|/ x` is the
square root, `||/ x` the cube root and `@ x` the absolute value, binding
as `~` does (`|/ 16 + 9` is 5).

`BIT_AND`, `BIT_OR` and `BIT_XOR` are aggregate extensions. They ignore
NULLs, return NULL on empty input, and support DISTINCT and FILTER through
the memory and spill paths. `ANY` and `SOME` are boolean aggregate spellings
for `BOOL_OR`.

## Generating rows and dates

`GENERATE_SERIES(start, stop[, step])` and `GENERATE_DATES(start, stop[, days])`
stream a single INTEGER or DATE column named `value` as the first FROM source.
The stop is inclusive. A negative step walks backwards, NULL produces an empty
series, and zero is PostgreSQL's 22023. Bounds can contain arguments bound with
the C API. Add `WITH ORDINALITY` for a one-based BIGINT column. An alias can
rename either column. A BIGINT bound or step makes a BIGINT series, and a
NUMERIC one a NUMERIC series, as in PostgreSQL: the start as it is, then
each value the last plus the step, with the larger of their scales
(`generate_series(1.0, 2.0, 0.25)` gives 1.0, 1.25, 1.50, 1.75, 2.00).

```sql
SELECT day, n
FROM generate_dates(DATE '2024-02-28', DATE '2024-03-01')
WITH ORDINALITY AS calendar(day, n);

SELECT * FROM ROWS FROM (generate_series(1, 3), unnest(ARRAY['a', 'b']))
WITH ORDINALITY AS t(n, s, o);                      -- 1 a 1, 2 b 2, 3 NULL 3
```

As in PostgreSQL, `ROWS FROM (f(...) [AS (columns)], ...) [WITH
ORDINALITY]` puts functions side by side: a row for each row of the
longest, NULL where a function has no more, in the functions' order. A
function may name a record's columns (`json_to_recordset(...) AS (a int,
b text)`), and the arguments read the FROM items before it, as a
function's do. It is the FULL JOIN of the functions on their rows'
numbers. `string_to_table`, `regexp_split_to_table`, `regexp_matches` and
`generate_subscripts` take `WITH ORDINALITY` too.

Standalone VALUES accepts LIMIT, OFFSET and FETCH FIRST/NEXT. Copy rows
between compatible tables with `INSERT INTO target TABLE source`, including
ORDER BY and row limits on the source.

Run `nix run .#benchmark-all` to collect native and four-engine comparisons
under `bench/results/`. [Benchmark commands and output](../bench/README.md)

## Selecting, grouping and sorting projected columns

```sql
SELECT * EXCLUDE (internal_id) REPLACE (ROUND(amount, 2) AS amount)
FROM payments;

SELECT region, category, COUNT(*) AS payments, SUM(amount) AS total
FROM payments
GROUP BY ALL
ORDER BY ALL ASC NULLS LAST;
```

Use `RENAME` to label wildcard output columns. A replacement and a rename
can target the same original column in either order. For example:

```sql
SELECT p.* REPLACE (ROUND(amount, 2) AS amount)
           RENAME (amount AS total, id AS payment_id)
FROM payments p ORDER BY total DESC;
```

For one rename, `SELECT * RENAME id AS payment_id FROM payments` also works.

Wildcard exclusions and replacements also work on qualified stars such as
`p.*`. Use `EXCEPT (name, ...)` as an alternative spelling for `EXCLUDE`.
Replacement expressions read the input row and retain the target's output
name and position. Unknown targets are errors.

`GROUP BY ALL` groups by projected expressions that depend on input rows
and contain no aggregate. `GROUP BY ()` requests one global group, including
on empty input. `ORDER BY ALL` sorts left to right across the final output
columns, applying the specified direction and NULL placement to each key.

## Querying for matches and missing matches

```sql
SELECT c.* FROM customers c SEMI JOIN orders o ON o.customer_id = c.id;
SELECT c.* FROM customers c ANTI JOIN orders o ON o.customer_id = c.id;
```

A semi join returns each left input row once if any right row satisfies
the condition. An anti join returns each left input row with zero matches.
Duplicate left rows keep their multiplicity. For nullable keys, use
`IS NOT DISTINCT FROM` in the ON clause if two NULLs should match.

Both joins accept `ON`, `USING` and `NATURAL`, and the spellings
`LEFT SEMI JOIN` and `LEFT ANTI JOIN`. Right-side columns are in scope
while evaluating the join condition. The output contains only the left
columns, including for wildcard expansion and subsequent joins.

## Grouping by a primary key

A stored primary key or ROW_ID in GROUP BY determines the other columns
of that input. Use them directly in SELECT, HAVING and ORDER BY. For example:

```sql
SELECT c.id, c.name, COUNT(o.id) AS orders
FROM customers c LEFT JOIN orders o ON o.customer_id = c.id
GROUP BY c.id
HAVING c.id BETWEEN 100 AND 120 AND COUNT(o.id) > 0
ORDER BY c.name;
```

The planner can use the customer key range before grouping and still
checks the entire HAVING expression. Each table alias needs its own
grouped key to expose its other columns. Dependent columns consume slots
in the internal 64-column grouping tuple.

## Create a table from a query

```sql
CREATE TABLE sales(region, amount) AS VALUES ('north', 10.25), ('south', 4.50);
CREATE TABLE totals AS
  SELECT region, SUM(amount) AS revenue FROM sales GROUP BY region;
CREATE TABLE empty_sales AS TABLE sales WITH NO DATA;
PREPARE top(int) AS
  SELECT region, amount FROM sales ORDER BY amount DESC LIMIT $1;
CREATE TABLE best AS EXECUTE top(1);
```

`AS EXECUTE name (values)` takes a prepared query's rows and names, the
values in place of its parameters, as `EXECUTE` runs it; a statement
other than a query, or values that are not one for each parameter, fail
as in PostgreSQL.

The entire statement commits together. A failed copy leaves no table behind.
You can also roll it back to a savepoint. The C API reports the number of
copied rows through `db_changes`. The destination is independent of its
source. Writes stage rows in memory like `INSERT … SELECT`.

Use unique query labels or supply a complete column name list. All new
columns allow NULL and start without keys or defaults. Direct columns retain
their declared widths and precision. A bare NULL becomes TEXT. A computed
decimal whose scale depends on the rows (a quotient, AVG, a mix of
literals) makes an unconstrained NUMERIC column, as in PostgreSQL: every
row keeps the value it returned. Use an explicit `CAST(... AS
DECIMAL(p,s))` on a SELECT output for a fixed scale. Schema-only copies
still resolve names and binding types.

## Named queries and derived tables

```sql
WITH sales(region, amount) AS (
  VALUES ('north', 10.25), ('south', 4.50), ('north', 5.00)
), totals AS (
  SELECT region, SUM(amount) AS revenue FROM sales GROUP BY region
)
SELECT t.region, t.revenue, goal.target
FROM totals AS t
JOIN (VALUES ('north', 12), ('south', 8)) AS goal(region, target)
  ON t.region = goal.region
ORDER BY t.revenue DESC;
```

Use a nonrecursive `WITH` before SELECT, TABLE or VALUES. This also works
in `CREATE TABLE name AS WITH … SELECT …` and `INSERT INTO name WITH … SELECT …`.
Definitions can use earlier names. Nested queries can shadow them.
Qualify a stored table with `public.` to bypass a name in scope.

Parenthesized queries in FROM and JOIN require a table alias. Column aliases
are optional. Output names must be unique. Parameters keep their left-to-right
SQL order across nested queries. Cast a parameter in a derived output when
its type depends on the binding. Project a stored ROW_ID explicitly inside
the query if you need it outside.

The engine materializes each referenced definition once per execution and
shares it across aliases. Unused definitions are checked without fetching rows.
Intermediate tables must fit the connection memory budget. Put selective
filters and limits inside the query to reduce that cost. EXPLAIN shows nested
plans. Page counters include nested reads. A statement supports 64 child
queries in total and 32 levels of nesting.

A subquery in FROM that only takes plain columns of one table, with an
optional WHERE, as a simple [view](#views) does, is not made whole: the
query reads its table in its place, with the table's keys, indexes and
order. Over two million rows `SELECT sum(x) FROM (SELECT x FROM big) s`
went from 142 ms to 6.6 ms. The subquery may read a simple view or
another such subquery in its place, renamed by a column list or not,
at any depth, and its WHERE may test a computed column of the one it
reads: `FROM (SELECT x FROM (SELECT id AS x, a + 1 AS y FROM t) s WHERE
y > 15) z` reads `t` where `a + 1 > 15`. A view whose query reads such
a subquery is read through its table too. Write `OFFSET 0` in the
subquery to keep it whole, as in PostgreSQL.

## Subqueries in expressions

```sql
SELECT region, amount
FROM sales
WHERE amount > (SELECT AVG(amount) FROM sales)
  AND region IN (SELECT region FROM goals);

DELETE FROM goals WHERE NOT EXISTS (SELECT 1 FROM sales);
```

The DELETE example clears all goals if sales is empty. Each inner query
runs independently and its result is reused within the statement. A scalar
subquery returns NULL for zero rows and raises a constraint error for more
than one. CASE and COALESCE can skip a subquery entirely. EXISTS can stop
after its first qualifying row on a simple scan.

### Evaluation order of AND and OR

`AND` and `OR` read their left operand first and stop when it decides the
result, as PostgreSQL does: `FALSE AND x` and `TRUE OR x` leave `x`
unread, its errors included. A guard therefore protects what follows it:

```sql
SELECT * FROM t WHERE x <> 0 AND 10 / x > 1;          -- no division by zero
SELECT * FROM t WHERE s ~ '^[0-9]+$' AND CAST(s AS INTEGER) > 5;
CREATE TABLE c (x INTEGER CHECK (x = 0 OR 10 / x > 0));
```

The order is the written one: `10 / x > 1 AND x <> 0` divides first.
Every other operator reads all its operands; `CASE` and `COALESCE` read
only the branches they choose. A subquery is the exception: an `AND` or
`OR` with one on one side only reads the other side first. The fast
filters, the INTEGER programs (registers jump past the unread operand)
and the general interpreter all follow this order, and a plan may still
read fewer rows than a full scan would (an index, a pushed-down filter).

Single-column IN, NOT IN and comparison ANY, SOME or ALL accept SELECT,
TABLE and WITH queries. The engine sorts the inner values once and uses
binary search for each comparison. NULLs and empty inputs follow SQL
three-valued logic. These expressions also work in INSERT values, UPDATE
and DELETE. Outer row references and subqueries inside ON CONFLICT actions
are unsupported. Use a semi or anti join for matching rows by key.

## Combine query results

```sql
WITH incoming(k) AS (VALUES (1), (1), (2), (3)),
     processed(k) AS (VALUES (1), (3))
TABLE incoming EXCEPT ALL TABLE processed ORDER BY k;
```

This returns one copy of 1 and one copy of 2. UNION, INTERSECT and EXCEPT
remove duplicates by default. ALL preserves the sum, minimum or positive
difference of the two input counts respectively. NULLs compare equal for
duplicate counting. Inputs need equal widths and compatible column types.

INTERSECT binds more tightly than UNION and EXCEPT. Equal precedences group
from the left. Parenthesize an input to change precedence or give it its own
ordering and limit. Final ORDER BY accepts first-input names or ordinals.
Use an explicit ORDER BY when output order matters.

UNION ALL streams inputs in turn. A final UNION can use the existing
external DISTINCT sorter when the sort budget is positive. Other duplicate
and multiplicity maps use the connection memory budget. EXPLAIN shows
the input plans. Nested queries share the statement clock and parameter order.

## Window functions

```sql
SELECT region, day, amount,
       SUM(amount) OVER (PARTITION BY region ORDER BY day) AS running,
       amount - LAG(amount, 1, 0) OVER (PARTITION BY region ORDER BY day) AS change,
       AVG(amount) OVER w AS moving_avg
FROM sales
WINDOW w AS (PARTITION BY region ORDER BY day RANGE BETWEEN 1 PRECEDING AND CURRENT ROW)
QUALIFY RANK() OVER (ORDER BY amount DESC) <= 5
ORDER BY region, day;
```

Run `nix run . < examples/windows.sql` for running totals, a calendar-day
moving average and the best row per group.

| Function | Result |
| --- | --- |
| `ROW_NUMBER()`, `RANK()`, `DENSE_RANK()` | BIGINT position, rank with gaps, rank without gaps |
| `PERCENT_RANK()`, `CUME_DIST()` | Relative rank and cumulative distribution as DOUBLE |
| `NTILE(n)` | BIGINT bucket number from 1 to n |
| `LAG(x [, offset [, default]])`, `LEAD(...)` | Value from an earlier or later row of the partition |
| `FIRST_VALUE(x)`, `LAST_VALUE(x)`, `NTH_VALUE(x, n)` | Value from the window frame |
| `LOCF(x)` | The last non-NULL value at or before the row (last observation carried forward) |
| `INTERPOLATE(x [, position])` | x, or for a NULL the value on the line between the nearest non-NULL rows before and after it, as DOUBLE; positions are numbers, datetimes or intervals, else the rows' places |
| `COUNT`, `COUNT_IF`, `SUM`, `AVG`, `MIN`, `MAX`, `BOOL_AND`/`EVERY`, `BOOL_OR`, `BIT_AND`, `BIT_OR`, `BIT_XOR` | Aggregate over the window frame, with optional `FILTER (WHERE …)` |
| `STRING_AGG(x, sep)`/`LISTAGG`, `ARRAY_AGG(x)`, `json_agg`/`jsonb_agg(x)`, `json_object_agg`/`jsonb_object_agg(k, v)` | The frame's values in window order, as PostgreSQL has them: STRING_AGG leaves NULLs out, the others keep them; an empty frame gives NULL; no `ORDER BY` or `DISTINCT` of their own (0A000) |

`OVER` accepts `PARTITION BY`, `ORDER BY` with direction and NULL placement,
and a frame: `ROWS`, `RANGE` or `GROUPS`, `BETWEEN` any of `UNBOUNDED
PRECEDING`, `n PRECEDING`, `CURRENT ROW`, `n FOLLOWING` and `UNBOUNDED
FOLLOWING`, plus `EXCLUDE CURRENT ROW`, `GROUP`, `TIES` or `NO OTHERS`.
Without a frame, an ordered window ends at the last peer of the current row
and an unordered window covers the whole partition. Offsets are literals or
parameters. `RANGE` offsets need one numeric or DATE ordering key; a DATE
offset counts days. A NULL key's offset frame is its NULL peer group, and
non-NULL keys never reach NULL rows through an offset.

`WINDOW name AS (...)` defines reusable windows. `OVER name` uses one as is,
and `OVER (name ORDER BY ...)` may add ordering and a frame to a definition
that has neither. `LAG`, `LEAD`, `FIRST_VALUE`, `LAST_VALUE` and `NTH_VALUE`
accept `IGNORE NULLS` or `RESPECT NULLS` after the argument list. `QUALIFY`
filters rows after window evaluation and may use output aliases that are not
input column names. Window calls are allowed in the select list, `ORDER BY`
and `QUALIFY`, can take aggregates as arguments in grouped queries, and may
not be nested or appear in `WHERE`, `GROUP BY` or `HAVING`.

### Gap filling

Time buckets with no rows are filled by joining the groups to every
bucket, then carrying values forward or drawing them between neighbours.
`LOCF` and `INTERPOLATE` are TimescaleDB's, as window functions over the
ordered buckets; they ignore a frame, and their names call a function of
the name when `OVER` does not follow.

```sql
SELECT g.value AS hour, a.avg_v,
       LOCF(a.avg_v) OVER (ORDER BY g.value) AS carried,
       INTERPOLATE(a.avg_v, g.value) OVER (ORDER BY g.value) AS drawn
FROM generate_series(TIMESTAMP '2026-01-01 00:00:00', TIMESTAMP '2026-01-01 23:00:00', INTERVAL '1' HOUR) AS g
LEFT JOIN (SELECT time_bucket('1 hour', at) AS hour, AVG(v) AS avg_v
           FROM readings GROUP BY 1) AS a ON a.hour = g.value
ORDER BY g.value;
```

A bucket before the first value stays NULL for both, and one after the
last value stays NULL for `INTERPOLATE`. `tests/time_series.py` checks
`DATE_BIN` and `TIME_BUCKET` against a model on random datetimes, strides
and origins, and both window functions on random partitions with gaps.

Rows are numbered in a stable order. Peers in the window ordering keep the
order in which the input produced them, so add a unique key for repeatable
`ROW_NUMBER`, `NTILE`, `LAG` or `ROWS` frames. Without a final `ORDER BY`,
rows come out in the order of the last evaluated window.

Each window query buffers one tuple per input row, including the operands
of its window calls, within the connection memory budget. Calls with the
same `PARTITION BY` and `ORDER BY` share one stable DSA merge sort. Frames
that only grow extend a running state; `COUNT` uses prefix sums for any
frame; sliding `MIN` and `MAX` use a DSA monotonic queue; other sliding
aggregates recompute their frame. `EXPLAIN` shows `WINDOW` or `WINDOW SORT`
and `QUALIFY`. Ordering, `DISTINCT`, `LIMIT` and `OFFSET` apply afterwards.
Operands of a window expression outside the window call are evaluated for
every input row, before `CASE` decides whether it needs them.

## Comma-separated FROM lists

`SELECT ... FROM a, b, c WHERE ...` joins the listed relations as `CROSS
JOIN`s from left to right. Explicit joins may follow the list.

Joins nest in parentheses, as SQL and PostgreSQL write them: `a LEFT
JOIN (b JOIN c ON c.bid = b.id) ON b.aid = a.id` joins a with the pairs
of b and c, keeping a's rows that have none. The parenthesized join is
one FROM item, the derived table `SELECT * FROM b JOIN c ON ...`, whose
tables keep their names outside it (`b.aid`, `c.*`) unless it has an
alias, `(b JOIN c ON ...) AS j`, which names its columns instead. A
parenthesized join with USING or NATURAL inside is read through its
alias (0A000 otherwise).

## Recursive queries

```sql
WITH RECURSIVE chain(id, path, depth) AS (
  SELECT id, name, 0 FROM staff WHERE boss IS NULL
  UNION ALL
  SELECT s.id, c.path || ' > ' || s.name, c.depth + 1
  FROM staff s, chain c WHERE s.boss = c.id
)
SELECT path, depth FROM chain ORDER BY path;
```

Run `nix run . < examples/recursive.sql` for a reporting chain, graph
reachability through a cycle and a bounded series.

`WITH RECURSIVE` lets a definition read itself. The first union arm runs
once and fixes the column names and types; every later arm reads the rows
that the previous round added (the working table) and the engine repeats
until a round adds nothing. `UNION ALL` keeps every row. `UNION` also
drops any row equal to an earlier one, so walks over cyclic graphs
terminate. Several recursive arms may follow the first, all joined with the
same kind of `UNION`. A definition that never refers to itself behaves like
an ordinary `WITH` query, so `RECURSIVE` may precede a mixed list.

Use `CAST` in the first arm when a later arm would widen a column or when the
first arm produces NULL or a parameter. A `LIMIT` inside the definition
stops the recursion after that many rows and `OFFSET` drops a prefix of the
result; skipped rows still feed the next round. `ORDER BY` inside a
recursive definition is rejected.

A query that reads the definition alone and wants only some of its rows
(a `LIMIT` or `FETCH FIRST`, or `EXISTS`, without `ORDER BY`, grouping
or `DISTINCT`), when nothing else reads it, takes its rows a round at a
time and stops the recursion once it has them, as PostgreSQL does, so
`WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t)
SELECT * FROM t LIMIT 10` returns ten rows. Any other reader gets the
whole result, materialized first: put the bound inside the definition or
in a `WHERE` condition there. Runaway recursion ends with `DB_LIMIT` at
the connection memory budget, and a progress handler can cancel it.

The recursive arms may join, filter, use subqueries and refer to the
working table more than once, also from a derived table or a `WITH`
query of their own. `EXPLAIN` labels the definition
`RECURSIVE SET QUERY`.

## Approximate numbers

```sql
CREATE TABLE readings(id INTEGER PRIMARY KEY, sensor TEXT, value DOUBLE PRECISION);
SELECT sensor, AVG(value), STDDEV(value), MAX(value) - MIN(value) AS spread
FROM readings GROUP BY sensor;
SELECT SQRT(2), LN(10), ATAN2(1, 1), POWER(2, 0.5), 6.02214076e23 / 1e20;
```

`DOUBLE PRECISION`, `DOUBLE`, `FLOAT`, `FLOAT(p)` with p from 1 to 53,
`FLOAT8`, `FLOAT4` and `REAL` declare an IEEE 754 binary64 column. A
numeric literal with an exponent, such as `1e3` or `2.5E-4`, is a DOUBLE;
`1.5` remains an exact DECIMAL. Arithmetic with a DOUBLE operand returns a
DOUBLE and comparisons with INTEGER, BIGINT and DECIMAL convert the exact
operand. Values are always finite: an overflow, a division by zero, NaN or
infinity raises `DB_RANGE`, as a product, quotient, power or exponential
too small for anything but zero does (`1e-300 * 1e-300` fails, as in
PostgreSQL), and negative zero becomes zero.

Every access path keeps that comparison's answer. An integer primary key
looked up by a DOUBLE (`WHERE id = 3e0`, a float bound by Python's driver,
an `IN` list, `UPDATE` and `DELETE` by key) probes the one integer the
value equals, or none for a fraction; from 2^53 on, where neighbouring
integers round to one binary64 value (`9007199254740993 = 9007199254740992e0`
holds), it reads every candidate. A join of an exact column with a DOUBLE
one hashes both sides as DOUBLEs, and a DOUBLE probing an integer primary
key probes each integer that rounds to it, on resident and paged tables
alike. `tests/mixed_keys.py` checks these paths against a model.

| Function | Result |
| --- | --- |
| `SQRT`, `CBRT`, `EXP`, `LN`, `LOG10`, `LOG(x)`, `LOG(base, x)` | Roots, exponential and logarithms: a DECIMAL of a DECIMAL (but `CBRT`), as PostgreSQL's numeric ones |
| `SIN`, `COS`, `TAN`, `COT`, `ASIN`, `ACOS`, `ATAN`, `ATAN2(y, x)` | Trigonometry in radians |
| `DEGREES`, `RADIANS`, `PI()` | Angle conversion |
| `POWER(x, y)` | A DECIMAL where a DECIMAL meets no DOUBLE, else a DOUBLE |
| `STDDEV`/`STDDEV_SAMP`, `STDDEV_POP`, `VARIANCE`/`VAR_SAMP`, `VAR_POP` | Aggregates over any numeric input, with DISTINCT and FILTER: a DECIMAL of exact input, a DOUBLE of DOUBLEs |

`SUM`, `MIN`, `MAX` and `AVG` of a DOUBLE return a DOUBLE. `ROUND`, `TRUNC`,
`FLOOR`, `CEIL`, `ABS`, `SIGN` and `MOD` accept DOUBLE. `SIGN` of a DECIMAL
is a DECIMAL and of other numbers a DOUBLE, as in PostgreSQL. `PERCENT_RANK` and
`CUME_DIST` return DOUBLE. CAST between DOUBLE and the exact types
rounds half away from zero and checks the target range. `CAST(x AS TEXT)`
and result vectors use the shortest decimal that converts back to the same
binary value, independent of the C locale, laid out as PostgreSQL writes a
float8: with an exponent below 10^-4 and from 10^15 up (`1.234e-05`,
`1e+15`), plainly between. Bind with `db_bind_double`.

A DECIMAL power is PostgreSQL's numeric one: an integral exponent that
fits 32 bits by repeated squaring, any other as exp(y ln x), rounded half
away from zero to at least 16 significant digits, never fewer places than
either operand has (`POWER(2.5, -2)` is 0.1600000000000000, `POWER(2,
3.5)` is 11.313708498984760, `POWER(1.000001, 100000)` is
1.1051708628171399). `SQRT`, `EXP`, `LN`, `LOG10` and `LOG(x)` of a
DECIMAL, and `LOG(base, x)` of exact numbers, are PostgreSQL's numeric
ones too, each at the scale PostgreSQL picks for it (`SQRT(2.0)` is
1.414213562373095, `LN(2.0)` 0.6931471805599453, `LOG(2, 64)`
6.0000000000000000); of other numbers they stay DOUBLE PRECISION, as `|/`
always is. They run on base-10000 limbs carried a few digits past what the
result shows, so they cost what PostgreSQL's do or less, and an exact power
sitting on the midpoint of its last place (`POWER(812.25, 3.5)`) is told
apart from a near one by exact integer powers. Zero to a negative power,
a negative number to a fractional one and the square root of a negative
number fail (2201F), as a logarithm of zero or less does (2201E); a result
past the 38 digits a DECIMAL holds keeps fewer places, and past them in
its integer part it fails (22003).
The statistical aggregates of DOUBLEs use Welford's algorithm. Of exact
values (SMALLINT, INTEGER, BIGINT, DECIMAL) they are exact, as PostgreSQL's
numeric ones: the count n, the sum and the sum of squares give
(n Σx² - (Σx)²) / (n (n - 1)), or / n² for the population, at the scale
PostgreSQL's division picks (16 significant digits at least, and the
inputs' own scale twice), rounded half away from zero; the standard
deviation is its square root at that scale, so results match PostgreSQL's
to the last digit. While the values have one scale and 18 digits at most,
the sums are kept in machine words. A result past the 38 digits a DECIMAL
holds is rounded to fewer places; past them in its integer part it fails
(22003). Storage writes the eight IEEE 754 bytes in little-endian order.

## CHECK constraints

```sql
CREATE TABLE stock(
  id INTEGER PRIMARY KEY,
  sku TEXT NOT NULL CHECK (CHAR_LENGTH(sku) BETWEEN 3 AND 12),
  qty INTEGER CONSTRAINT qty_nonnegative CHECK (qty >= 0),
  low INTEGER, high INTEGER,
  CHECK (low IS NULL OR high IS NULL OR low <= high)
);
SELECT * FROM information_schema.check_constraints;
```

Column and table CHECK constraints may be named with `CONSTRAINT name`;
others are named as PostgreSQL names them: by the one column the
expression reads, wherever the constraint is written (`stock_sku_check`),
`stock_check` when it reads none or several, then a counter. A row
violates a constraint only when the expression is
FALSE: NULL passes. INSERT checks every proposed row, including rows that
`ON CONFLICT` then skips or turns into an update; UPDATE and `DO UPDATE`
check the new row. The error is `DB_CONSTRAINT` (23514) in
PostgreSQL's words, `new row for relation "t" violates check constraint
"name"`, with the failing row in its detail (see [integrity
errors](#integrity-errors)). The expression must be BOOLEAN and may use
the table's unqualified columns, literals and deterministic functions, but
no subqueries, parameters, aggregates, window functions, clock functions or
`ROW_ID()`. The source text is stored in snapshots and the WAL and is
compiled again by each statement that writes the table. Renaming a column
that a CHECK mentions is refused; renaming the table keeps its constraints.
`information_schema.table_constraints` lists them with type `CHECK`. A
column may also be declared `NULL` explicitly.

Run `nix run . < examples/constraints.sql` for both features together.

## RETURNING

```sql
INSERT INTO orders(id, item, qty) VALUES (7, 'tea', 2), (8, 'cup', 1)
RETURNING id, ROW_ID() AS row, upper(item) AS label;
UPDATE orders SET qty = qty + 1 WHERE item = 'tea' RETURNING *;
DELETE FROM orders WHERE qty > 5 RETURNING id, item;
INSERT INTO orders(id, item, qty) VALUES (7, 'tea', 1)
ON CONFLICT (id) DO UPDATE SET qty = orders.qty + excluded.qty RETURNING id, qty;
```

`INSERT`, `UPDATE`, `DELETE` and upserts accept a `RETURNING` list with
`*`, `table.*`, star modifiers, expressions, aliases, `ROW_ID()`,
parameters and uncorrelated subqueries. INSERT and UPDATE return the new
rows, DELETE returns the removed rows, and an upsert returns each inserted
or updated row (`DO NOTHING` returns none). The list is evaluated before the
change is published, so an error in it aborts the whole statement, and
subqueries read the tables as they were before the statement. After
`db_execute` the statement has result columns like a query: fetch the rows
with `db_next`. `db_changes` still reports the count. Aggregates and window
functions are rejected in RETURNING.

## Correlated subqueries

```sql
SELECT c.name,
       (SELECT COUNT(*) FROM orders o WHERE o.customer = c.id) AS orders,
       (SELECT item FROM orders o WHERE o.customer = c.id ORDER BY total DESC LIMIT 1) AS top
FROM customers c
WHERE EXISTS (SELECT 1 FROM orders o WHERE o.customer = c.id AND o.total > c.credit);
UPDATE customers SET credit = (SELECT SUM(total) FROM orders WHERE orders.customer = customers.id)
WHERE id IN (SELECT customer FROM orders WHERE total > 100);
```

Scalar subqueries, `EXISTS`, `IN`, `ANY`/`SOME` and `ALL` may refer to
columns of the enclosing query, at any depth: a name the subquery cannot
bind is looked up in the next enclosing query, and so on outward. They work
in select lists, WHERE, HAVING, ORDER BY, grouped queries (through grouping
columns), joins, UPDATE and DELETE conditions, SET expressions and
RETURNING. The subquery runs again only when its outer values change. When
its WHERE compares a column of its first table with an outer value, the
first run builds a transient sorted index of that column (stable DSA merge
sort) and later runs binary-search it instead of scanning, like SQLite's
automatic indexes; EXPLAIN shows `SEARCH USING AUTOMATIC INDEX`. The index
is dropped when the enclosing statement finishes.

Primary-key lookups also accept computed keys that are constant for one
execution, such as `id = ? + 1` or `u.k = t.id * 3` inside a subquery.

Limits: a derived table in FROM and the arms of a set operation cannot read
outer columns (there is no LATERAL yet), and a subquery whose result column
is only an outer reference, such as `(SELECT t.a)`, needs a CAST because the
type is not known when the subquery is compiled.

Run `nix run . < examples/correlated.sql` for a customer report.

## Generated primary keys and ANY_VALUE

```sql
CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT NOT NULL);
INSERT INTO notes(body) VALUES ('first'), ('second') RETURNING id;   -- 1, 2
INSERT INTO notes DEFAULT VALUES;                                    -- body is NOT NULL: error
SELECT category, ANY_VALUE(title) FROM posts GROUP BY category;
```

An INSERT that omits an INTEGER or BIGINT primary key without a DEFAULT
(including `DEFAULT VALUES` and `INSERT ... SELECT`) numbers the new rows
after the largest key the table has ever stored, starting at 1. Like a
sequence, the mark only grows: deleting the largest row or rolling back
does not hand its key out again in the same session, and a reopened
database continues after the largest stored key. Running out of INTEGER
or BIGINT range raises `DB_RANGE`. `ANY_VALUE(x)` (SQL:2023) returns one of
the group's non-NULL values; this engine returns the smallest.

## Grouping sets

```sql
SELECT region, product, SUM(amount) AS total, GROUPING(region, product) AS level
FROM sales GROUP BY ROLLUP (region, product) ORDER BY level, region, product;
SELECT region, channel, COUNT(*) FROM sales GROUP BY CUBE (region, channel);
SELECT region, SUM(amount) FROM sales GROUP BY GROUPING SETS ((region), ());
SELECT region FROM sales GROUP BY DISTINCT region, ROLLUP (region);    -- SQL:2023 T434
```

`ROLLUP`, `CUBE`, `GROUPING SETS`, `()` and parenthesized composite
elements can be mixed in one GROUP BY, whose sets are the cross product of
its elements; `GROUP BY DISTINCT` removes repeated sets. Grouping elements
may be any expressions, and a select-list expression that matches one is
NULL in rows of sets that leave it out. `GROUPING(a, ...)` returns a bit mask
with 1 for each argument left out of the row's set, the last argument
being the lowest bit. A set that leaves out every expression aggregates all
rows into one row, even for empty input, just like a query without GROUP
BY. Each set runs as an arm of a UNION ALL parsed from the same text, so
HAVING applies per set and ORDER BY, LIMIT and OFFSET apply to the whole
result; parameters are bound once. Up to 64 sets and 31 grouping
expressions are allowed. Window functions and SELECT DISTINCT cannot be
combined with grouping sets, and an operand of a set operation that uses
them must be parenthesized.

## Views

```sql
CREATE VIEW payroll (dept, headcount, total) AS
  SELECT dept, COUNT(*), SUM(salary) FROM emp GROUP BY dept;
CREATE VIEW IF NOT EXISTS big_depts AS SELECT dept FROM payroll WHERE headcount > 10;
SELECT e.name, p.total FROM emp e JOIN payroll p ON p.dept = e.dept;
SELECT table_name, view_definition FROM information_schema.views;
DROP VIEW big_depts;
```

A view stores its query text, plus the column names and types it had when
created. Wherever a view is read (FROM, joins, `TABLE v`, subqueries and
other views) the query is parsed as a derived table of the reading
statement, so it sees current data, and names in it resolve in the catalog
rather than in the reader's WITH clause. A view cannot contain parameters.
TRUNCATE and RENAME COLUMN on a view are refused, while `ALTER TABLE v
RENAME TO w` works. If a base table is dropped or its column types change,
reading the view reports the problem. Views and tables share one
namespace; `DROP TABLE` refuses a view and `DROP VIEW` refuses a table.
Views are journaled like tables, so they roll back with transactions, and
they persist in snapshots and the WAL. `information_schema.tables` reports
`VIEW` as their type. The view's query is evaluated whenever it is read.
The reading query's `col = value`, `col IN (values)` and bounds on a
column the view takes unchanged from its table go into the view's query,
which then reads only those rows by the table's key or an ordered index
([keys pushed into views](performance.md#keys-pushed-into-views-subqueries-and-history));
anything else reads the view whole.

A view of plain columns of one table (any of them, renamed or repeated,
with an optional alias and WHERE), or of such a view, is read through
its base table in a SELECT's FROM, as PostgreSQL pulls a simple view up
into its query: the view's names read its columns, its condition joins
the WHERE (or the ON of the join that reads the view, so that a LEFT
JOIN still keeps the rows it leaves unmatched), and the table's keys,
indexes and order serve the query, so `SELECT * FROM v ORDER BY id
LIMIT 3` reads three rows, `SELECT count(*) FROM v` counts as fast as
over the table, and `JOIN v ON v.id = o.uid` probes its key. Over two
million rows here, `SELECT count(*) FROM v` went from 302 ms to 5.5 ms,
that ORDER BY with LIMIT from 324 ms to microseconds, and a count over
a join of 400,000 orders with such a view from 60 ms to 34 ms. A
subquery in FROM of the same shape is read the same way
([derived tables](#named-queries-and-derived-tables)). `EXPLAIN`
shows the table's access without `MATERIALIZE`. The user still needs
SELECT on the view's columns it reads, and the view's owner on the
table's. A view with a computed column, a join, grouping, DISTINCT or a
subquery, one with a condition on the preserved side of a RIGHT or FULL
JOIN, NATURAL and USING joins, row-level security, and an incremental
materialized view's query read the view whole, as before.

### Updatable views and WITH CHECK OPTION

```sql
CREATE VIEW dev (id, name, dept, pay, yearly) AS
  SELECT id, name, dept, salary, salary * 12 FROM emp WHERE dept = 'dev'
  WITH CHECK OPTION;
INSERT INTO dev (id, name, dept, pay) VALUES (7, 'ann', 'dev', 10);
INSERT INTO dev (id, name, dept, pay) VALUES (8, 'bo', 'ops', 10);  -- fails the check
UPDATE dev SET pay = pay + 1 WHERE yearly < 200 RETURNING *;
DELETE FROM dev WHERE name = 'ann';
SELECT table_name, check_option, is_updatable FROM information_schema.views;
```

INSERT, UPDATE and DELETE work through a view whose query is `SELECT [ALL]`
of columns or expressions `FROM` one table or updatable view, with an
optional alias and WHERE, and no DISTINCT, grouping, aggregate, window
function, subquery, join, set operation, ORDER BY or FETCH (SQL:2023's
simply updatable views). The change goes to the base table: names in the
statement are the view's columns, each standing for the expression it
shows; the view's conditions, at every level of nesting, join the WHERE of
UPDATE and DELETE; INSERT without a column list fills the view's columns;
base columns the view does not show take their defaults. A column that
shows an expression is read-only ("column x of view v is not updatable"),
and a view of another shape is refused as "view v is not updatable". The
base table's constraints, defaults, identity and generated columns and
triggers apply as usual; ON CONFLICT and MERGE through a view and ROW_ID
of a view row are not supported. INSTEAD OF triggers (see Triggers) make
any view take changes.

`WITH [CASCADED | LOCAL] CHECK OPTION` makes every inserted or updated row
satisfy the view's condition (CASCADED is the default): a row for which it
is FALSE or unknown fails with "new row violates WITH CHECK OPTION of view
v", naming the innermost view whose condition fails. CASCADED also checks
the conditions of every view below; LOCAL checks its own condition and
the check options of the views below. A view without the option still
applies the options of the views it is built on. The option is kept after
the query text, so `view_definition` omits it and `check_option` reports
`CASCADED`, `LOCAL` or `NONE`; `is_updatable` and `is_insertable_into`
say whether the view takes changes. A statement prepared through a view
fails with `DB_STATE` after that view or one below it is replaced.

## Storage policies

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, kind INTEGER, ms INTEGER) WITH (storage = column);
ALTER TABLE events SET (storage = row);
ALTER TABLE events RESET (storage);
```

`auto` (the default), `row` or `column`: whether aggregates over the
table read a column copy of it, and how hard the engine keeps that copy
current. [Storage policies](performance.md#storage-policies) has the
details and `dsadb_storage` shows each table's policy.

A table's key layout is the wide-column view of its primary key: which
first columns form the partition key, and which of the rest (its
clustering columns) descend. [CQL](cql.md) reads it, and dumps keep it:

```sql
CREATE TABLE readings (sensor INTEGER, day DATE, at TIMESTAMP, v DOUBLE PRECISION, PRIMARY KEY (sensor, day, at))
  WITH (partition_key = '(sensor, day)', clustering_order = '(at DESC)');
```

The lists name the primary key's columns in order, the clustering ones
with an optional `ASC` or `DESC`; both are set when the table is created.
Without them the partition key is the first key column and clustering
columns ascend.

## Changing columns

```sql
ALTER TABLE orders ADD COLUMN note VARCHAR(40) DEFAULT 'none';
ALTER TABLE orders ADD IF NOT EXISTS created DATE NOT NULL DEFAULT CURRENT_DATE;
ALTER TABLE orders DROP COLUMN IF EXISTS legacy_code;
ALTER TABLE orders ALTER COLUMN status SET DEFAULT 'new';
ALTER TABLE orders ALTER status DROP DEFAULT;
ALTER TABLE orders ALTER COLUMN customer SET NOT NULL;
ALTER TABLE orders ALTER COLUMN customer DROP NOT NULL;
```

`ADD COLUMN` appends a column of any type with optional DEFAULT and NOT
NULL; existing rows get the default (a clock default is evaluated once),
and NOT NULL without a DEFAULT is refused if the table has rows (23502).
The column takes PostgreSQL's column constraints too, CHECK, UNIQUE,
PRIMARY KEY and REFERENCES, named or not: each is added after the
column, as `ADD CONSTRAINT` would add it for the table, so a constraint
the existing rows fail refuses the whole statement. A sequence default
(`DEFAULT nextval('s')`), SERIAL and `GENERATED {ALWAYS | BY DEFAULT} AS
IDENTITY [(options)]` number the existing rows in their order, as
PostgreSQL does: the column is added, gets its default or becomes an
identity column, then an `UPDATE ... SET c = DEFAULT` fills the rows.
That fill is a change of the table's rows, so a later ADD, DROP or SET
DATA TYPE of the table's columns in the same transaction is refused
(below); a table with triggers, which the fill would fire, takes an
identity column or a SERIAL only empty. A SERIAL gets its own sequence,
as in CREATE TABLE; a table has one identity column. `DROP COLUMN`
refuses the primary key, the last column and columns a CHECK constraint
mentions. `SET NOT NULL` checks the existing rows. Each change is atomic
and journaled: it rolls back with its transaction or savepoint, is
written to the WAL and replays on open. A transaction may change a
table's columns any number of times, as migrations do, before it changes
the table's rows: after an INSERT, UPDATE or DELETE of the table it
refuses a change of the rows' layout, ADD COLUMN, DROP COLUMN or SET
DATA TYPE (55000), but takes SET and DROP DEFAULT and NOT NULL, so a
migration may fill a column and then make it NOT NULL. A table the
transaction created takes column changes, renames and constraint changes
too, and an existing table DROP COLUMN only before the transaction adds
a constraint or index to it. Statements prepared before a column change
report `DB_STATE` and must be prepared again; views over the table
report a mismatch if a column they read is gone.

One ALTER TABLE takes several actions, separated by commas (`ALTER TABLE
t ADD COLUMN a int, ALTER COLUMN b SET NOT NULL, DROP CONSTRAINT c`):
each runs as its own ALTER TABLE, in order, and all or none take effect.
`ALTER TABLE IF EXISTS t ...` does nothing for a table that does not
exist. PostgreSQL's storage and planner hints that pg_dump writes are
read and left aside, the column or index checked: `ALTER COLUMN c SET
STORAGE`, `SET COMPRESSION`, `SET STATISTICS n`, `SET (option = value)`
and `RESET (option)`, and `CLUSTER ON index`, `SET WITHOUT CLUSTER`,
`SET LOGGED` and `SET UNLOGGED` of the table (every table is logged
here).

## UNIQUE constraints

```sql
CREATE TABLE users(
  id INTEGER PRIMARY KEY,
  email TEXT UNIQUE,
  region TEXT, handle TEXT,
  badge INTEGER UNIQUE NULLS NOT DISTINCT,           -- SQL:2023 F292
  CONSTRAINT handle_per_region UNIQUE (region, handle)
);
INSERT INTO users VALUES (1, 'a@x', 'eu', 'ann', NULL) ON CONFLICT DO NOTHING;
UPDATE users SET email = CASE id WHEN 1 THEN 'b@x' WHEN 2 THEN 'a@x' END WHERE id IN (1, 2);
```

Column and table UNIQUE constraints, optionally named, accept up to 64
columns each and 16 per table; unnamed ones are named like PostgreSQL
(`users_email_key`). By default NULLs are distinct, so keys containing NULL
never conflict; `NULLS NOT DISTINCT` treats NULLs as equal. Uniqueness is
checked when a statement finishes, so one UPDATE may swap values. A
violation fails with `DB_CONSTRAINT` and names the constraint, and `ON
CONFLICT DO NOTHING` skips rows that would violate any UNIQUE constraint as
well as the primary key; with a target (`ON CONFLICT (a)`, `ON CONSTRAINT
name`) it skips only that key's conflicts, and another key's fail, as in
PostgreSQL. Each constraint is a DSA Swiss map from the key to
the row position, maintained through inserts, updates, deletes, upserts,
undo, TRUNCATE, VACUUM and column changes, rebuilt when a database opens,
and listed in `information_schema.table_constraints` and
`key_column_usage`. Dropping a column drops the UNIQUE constraints that
hold it (see [Changing columns](#changing-columns)).

As in PostgreSQL, a table's UNIQUE or PRIMARY KEY constraint, and a
UNIQUE index, may name covering columns, `UNIQUE (a) INCLUDE (b, c)`:
they stay outside the key, which alone is unique, and the default name
joins them too (`t_a_b_c_key`, a repeated name numbered as `b1`).
`pg_get_constraintdef`, `pg_index` (`indnatts`, `indkey`),
`pg_get_indexdef` and dumps show them. As every column of a row is at
hand, they make no read faster here; a plain index's INCLUDE columns are
checked and not kept.

### Exclusion constraints

```sql
CREATE TABLE bookings (room integer, during tstzrange,
  EXCLUDE USING gist (room WITH =, during WITH &&));
INSERT INTO bookings VALUES (1, '[2020-01-01 10:00,2020-01-01 12:00)');
INSERT INTO bookings VALUES (1, '[2020-01-01 11:00,2020-01-01 13:00)');
-- 23P01: conflicting key value violates exclusion constraint
--        "bookings_room_during_excl"
ALTER TABLE seats ADD CONSTRAINT one_owner EXCLUDE (owner WITH =);
```

PostgreSQL's `EXCLUDE [USING method] (column WITH operator, ...)
[INCLUDE (columns)]`, in CREATE TABLE or ALTER TABLE ADD, refuses a row
when every operator holds between it and another row: `=` and `<>` of
any column, `&&` (overlaps) and `-|-` (is adjacent to) of range
columns. NULL and an empty range conflict with nothing. The check runs
when a statement finishes: the rows whose `=` columns agree are chained,
one pass over the table meets the rows the statement wrote, and each
pair is tested. A conflict fails with PostgreSQL's 23P01, and adding the
constraint to rows that conflict fails the same way. The method (`gist`,
or `btree` when none is named) and operator classes are kept and shown,
and change nothing here. Unnamed constraints are named as PostgreSQL's
(`bookings_room_during_excl`); `pg_constraint` shows contype `x`,
`conexclop` and `pg_get_constraintdef`, `pg_index` the constraint's
index (`indisexclusion`), and `information_schema` leaves them out, as
PostgreSQL's does. The log, snapshots and dumps keep them.

`INSERT ... ON CONFLICT DO NOTHING` with no target, or with `ON
CONSTRAINT` naming the constraint, skips the rows it refuses, a row
conflicting with the table's rows or with a row the statement keeps
before it; `DO UPDATE` takes no exclusion constraint (42809), as in
PostgreSQL. Expressions, operators other than these four, `WHERE` and
`DEFERRABLE` are refused (0A000).

## MERGE

```sql
MERGE INTO stock AS t
USING (SELECT sku, qty FROM delivery WHERE qty IS NOT NULL) AS d
   ON t.sku = d.sku
WHEN MATCHED AND t.qty + d.qty <= 0 THEN DELETE
WHEN MATCHED THEN UPDATE SET qty = t.qty + d.qty
WHEN NOT MATCHED AND d.qty > 0 THEN INSERT (sku, qty) VALUES (d.sku, d.qty)
WHEN NOT MATCHED THEN DO NOTHING;
```

`MERGE INTO target [[AS] alias] USING source ON condition` takes up to 16
`WHEN [NOT] MATCHED [BY SOURCE | BY TARGET] [AND condition] THEN`
clauses. A matched row can be
updated, deleted or left alone (`DO NOTHING`); an unmatched source row can
be inserted, with or without a column list, or left alone. The first
clause whose condition is TRUE applies. The source may be a table, view,
derived table or join, and parameters bind in text order.

```sql
MERGE INTO stock s USING delivery d ON s.item = d.item
WHEN MATCHED THEN UPDATE SET qty = s.qty + d.qty
WHEN NOT MATCHED BY TARGET THEN INSERT (item, qty) VALUES (d.item, d.qty)
WHEN NOT MATCHED BY SOURCE AND qty = 0 THEN DELETE
WHEN NOT MATCHED BY SOURCE THEN UPDATE SET seen = false;
```

As in PostgreSQL 17 and SQL Server, `WHEN NOT MATCHED BY SOURCE` clauses
take the target rows that no source row matches: such a row can be
updated, deleted or left alone. Their conditions and SET values read the
target's row alone, so a bare name is the target's column even when the
source has one too, and a source column is refused (42703 for a bare
name, 42P01 for a qualified one, as in PostgreSQL). `WHEN NOT MATCHED BY
TARGET` is `WHEN NOT MATCHED`.

MERGE is one `source LEFT JOIN target` query (a `FULL JOIN` when a
clause is BY SOURCE: the rows it adds for unmatched target rows are
those clauses' rows), so the planner's hash and primary-key joins apply.
Every action is staged first: a target row that two source rows would
change fails with `DB_CONSTRAINT` (a cardinality violation), as do
primary-key, UNIQUE, NOT NULL and CHECK violations, and the table is
left unchanged. Deletes apply before updates and inserts, so the
statement may reuse a deleted key; constraints hold at the end of the
statement. Omitted columns take their defaults, and an omitted integer
primary key is generated. `db_changes()` counts inserted, updated and
deleted rows. Merging 100,000 source rows into a 100,000-row table takes
about 0.1 s here.

```sql
MERGE INTO wines w USING wine_stock_changes s ON s.winename = w.winename
WHEN NOT MATCHED AND s.stock_delta > 0 THEN
  INSERT VALUES (s.winename, s.stock_delta)
WHEN MATCHED AND w.stock + s.stock_delta > 0 THEN
  UPDATE SET stock = w.stock + s.stock_delta
WHEN MATCHED THEN DELETE
RETURNING merge_action(), w.*;
```

As in PostgreSQL 17, `RETURNING` gives a row for each row a clause
changed: the target's row as the INSERT or UPDATE left it, or as the
DELETE found it, the source's row (NULL in the rows of BY SOURCE
clauses), and `merge_action()` its action (`INSERT`, `UPDATE` or
`DELETE`; it is refused anywhere else). `RETURNING *` lists the source's
columns, then the target's; `s.*` is a source item's, and a bare name
both have is the target's. A MERGE with RETURNING may be a WITH query
(`WITH m AS (MERGE ... RETURNING ...) SELECT ... FROM m`).

## SQL:2023 literals

```sql
SELECT 0xFF, 0o755, 0b1010, 1_000_000, 0x7FFF_FFFF_FFFF_FFFF, 1_000.000_5;
SELECT 'multi-line '
       'string', U&'caf\00e9 \+01F600', U&'x!0041' UESCAPE '!', N'national';
```

Hexadecimal, octal and binary integers (T661) and underscores between
digits (T662) are numeric literals; a letter or underscore directly after
a numeric literal is a syntax error rather than an implicit alias, so
`SELECT 123abc` fails. String literals separated by white space that
includes a newline are one literal. `U&'…'` (F393) accepts `\XXXX` and
`\+XXXXXX` escapes and an optional `UESCAPE` character. Casting or
assigning an exact value with a fraction to INTEGER, SMALLINT or BIGINT
rounds half away from zero, as DECIMAL already did.

A string read as an exact number takes these forms too, as PostgreSQL
16's input does: `CAST('0x1F' AS INTEGER)` is 31, `'-0o17'::bigint` is
-15, `'0b101'` beside an INTEGER is 5 and `'1_000'::numeric` is 1000,
in casts, quoted literals, parameters' text and COPY. A DECIMAL's text
also takes an exponent, with underscores in it as well
(`'1_0e1_0'::numeric`). An underscore must stand between digits (or just
after the prefix); a DOUBLE's text takes neither form, as PostgreSQL's.
A string past an integer type's range fails with PostgreSQL's words,
`value "0x80000000" is out of range for type integer` (22003).

`CREATE OR REPLACE VIEW` replaces a view's query and columns in one
statement, journaled as a drop and a create; a view cannot be replaced by
a definition that reads it, directly or through other views.

## Regression and correlation

```sql
SELECT region,
       CORR(revenue, ad_spend), REGR_SLOPE(revenue, ad_spend), REGR_INTERCEPT(revenue, ad_spend),
       REGR_R2(revenue, ad_spend), REGR_COUNT(revenue, ad_spend), COVAR_SAMP(revenue, ad_spend)
FROM campaigns GROUP BY region;
SELECT day, CORR(price, volume) OVER (ORDER BY day ROWS BETWEEN 29 PRECEDING AND CURRENT ROW)
FROM ticks;
```

The SQL:2023 binary set functions (feature T621) take the dependent value
first: `CORR`, `COVAR_POP`, `COVAR_SAMP`, `REGR_SLOPE`, `REGR_INTERCEPT`,
`REGR_COUNT`, `REGR_R2`, `REGR_AVGX`, `REGR_AVGY`, `REGR_SXX`, `REGR_SYY`
and `REGR_SXY`. Only rows where both arguments are non-NULL contribute.
They accept any numeric inputs, return DOUBLE PRECISION (`REGR_COUNT`
returns INTEGER and is 0 for no rows), and return NULL when the result is
undefined: no rows, one row for `COVAR_SAMP`, or zero spread for the
ratios. A two-variable Welford update keeps them stable. They work with
`FILTER`, `GROUP BY`, grouping sets and as window functions; they take no
`DISTINCT`.

## Ordered aggregates

```sql
SELECT dept,
       LISTAGG(name, ', ') WITHIN GROUP (ORDER BY hired, name),
       STRING_AGG(DISTINCT city, '/' ORDER BY city),
       PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY salary),
       PERCENTILE_DISC(0.9) WITHIN GROUP (ORDER BY salary DESC),
       MODE() WITHIN GROUP (ORDER BY grade), MEDIAN(age)
FROM staff GROUP BY dept;
```

`LISTAGG` (T625, with `DISTINCT` and the `ON OVERFLOW` clause) and
`STRING_AGG` concatenate non-NULL strings in the given order, with the
separator taken from each row; `PERCENTILE_CONT` interpolates,
`PERCENTILE_DISC` returns the first value whose cumulative distribution
reaches the fraction, `MODE` returns the most frequent value (the first in
sort order on a tie) and `MEDIAN(x)` is `PERCENTILE_CONT(0.5)`. Each group's
inputs are sorted, spilling to disk under the sort memory limit. A
percentile fraction must not read the group's rows. These functions take
`FILTER`; `LISTAGG` and `STRING_AGG` without an `ORDER BY` of their own
are also window functions (see [Window functions](#window-functions)),
the others are not.

## approx_count_distinct: HyperLogLog from DSA

```sql
SELECT country, approx_count_distinct(user_id) FROM visits GROUP BY country;
SET hll_precision = 14;    -- 4 to 16; 16 KiB per group, about 0.8% error
```

COUNT(DISTINCT x) keeps every distinct value (in a hash set, or a sort
past `sort_memory`); `approx_count_distinct(x)` keeps a HyperLogLog sketch
from DSA instead: 2^`hll_precision` one-byte registers per group (12, the
default: 4 KiB), whatever the number of values, its estimate within about
1.04 / sqrt(2^p) of the count (1.6% at 12; at small counts it counts
almost exactly, by linear counting). The registers sit in the group's
state beside its slot, as AVG's sums do, so hash grouping that spills
keeps them as it keeps those. NULLs count nothing, DISTINCT changes
nothing, FILTER and GROUP BY (with ROLLUP, CUBE, GROUPING SETS and HAVING)
work as for COUNT; it is not a window function. Equal values count once
whatever their type (1 and 1.0, as COUNT(DISTINCT) compares them). As
DuckDB, Snowflake, BigQuery and Spark have it; a statement keeps the
precision it was prepared with. Over a million distinct BIGINTs (best of
five, embedded): 67 ms against COUNT(DISTINCT)'s 1,049 ms (SQLite's
1,201 ms), estimating 1,031,398; in 16 groups, 83 ms against 621 ms
(SQLite's 542 ms), each group within 1.2%.

## LATERAL

```sql
-- The two largest orders of each customer, and customers with none.
SELECT c.name, t.id, t.amount
FROM customers AS c
LEFT JOIN LATERAL (SELECT o.id, o.amount FROM orders AS o WHERE o.customer = c.id
                   ORDER BY o.amount DESC LIMIT 2) AS t ON TRUE;
SELECT c.id, g.value FROM customers AS c, LATERAL (SELECT value FROM generate_series(1, c.visits)) AS g;
```

A derived table marked `LATERAL` (feature T491) may read columns of the
FROM items before it, after a comma or in `[INNER|LEFT|CROSS] JOIN`. It runs
again only when those values change, and its correlated equalities use the
same transient sorted index as correlated subqueries, so the top-3 query
above over 2,000 customers and 20,000 orders takes about 25 ms. A lateral
item cannot follow RIGHT, FULL or NATURAL JOIN or read later FROM items.

Subqueries in expressions can return values computed from outer
references, such as `(SELECT t.a + 1)`: their result types are settled when
the enclosing query is typed, with no CAST required.

## Sequences and identity columns

```sql
CREATE SEQUENCE invoice_no AS INTEGER START WITH 1000 INCREMENT BY 1 NO CYCLE;
SELECT NEXT VALUE FOR invoice_no, nextval('invoice_no'), currval('invoice_no');
SELECT setval('invoice_no', 5000);              -- the next value is 5001
ALTER SEQUENCE invoice_no RESTART WITH 1 INCREMENT BY 10;

CREATE TABLE orders(
  id BIGINT GENERATED ALWAYS AS IDENTITY (START WITH 100) PRIMARY KEY,
  note TEXT);
INSERT INTO orders (note) VALUES ('a'), ('b');          -- ids 100, 101
INSERT INTO orders VALUES (DEFAULT, 'c');
INSERT INTO orders OVERRIDING SYSTEM VALUE VALUES (7, 'imported');
ALTER TABLE orders ALTER COLUMN id SET GENERATED BY DEFAULT RESTART WITH 500;
TRUNCATE orders RESTART IDENTITY;
```

Sequence generators (SQL:2023 T176) are SMALLINT, INTEGER or BIGINT (the
default) with START, INCREMENT, MINVALUE/MAXVALUE (or NO ...) and CYCLE.
`NEXT VALUE FOR` and PostgreSQL's `nextval`, `currval` and `setval` read
and advance them; a sequence that passes its bound without CYCLE fails
with `DB_RANGE`. CREATE, ALTER and DROP SEQUENCE are transactional, but
values handed out are not returned by ROLLBACK. Sequences are listed in
`information_schema.sequences`; they cannot be read as tables or used in
CHECK constraints, and a prepared statement whose sequence is dropped
reports `DB_STATE`. A column's sequence default reads back as
PostgreSQL's catalogs show it, `nextval('t_id_seq'::regclass)` (in
`information_schema.columns.column_default` and `pg_get_expr` of
`pg_attrdef`), which tools such as Django's inspectdb look for; SHOW
CREATE TABLE and dumps write the standard `NEXT VALUE FOR`.

An identity column (T174) is an integer column with its own generator:
`GENERATED ALWAYS AS IDENTITY` accepts only `DEFAULT` unless an INSERT
says `OVERRIDING SYSTEM VALUE`, `GENERATED BY DEFAULT` takes explicit
values, and `OVERRIDING USER VALUE` replaces supplied values. INSERT,
INSERT ... SELECT, DEFAULT VALUES, upserts and MERGE fill omitted
identity values; `UPDATE ... SET id = DEFAULT` draws a new one. `ALTER
COLUMN ... RESTART [WITH n]`, `SET GENERATED ...` and `SET <sequence
option>` change it, and `TRUNCATE ... RESTART IDENTITY` restarts it with
the transaction. `ALTER COLUMN ... DROP IDENTITY [IF EXISTS]` makes it
an ordinary column again, NOT NULL and its values kept (55000 for a
column that is not an identity, unless IF EXISTS).

Live databases log a reservation 32 values ahead of the values handed
out, so after a crash numbering resumes past every value already used; a
clean close records the exact position, so reopening leaves no gap.

## Generated columns

```sql
CREATE TABLE line(
  id INTEGER PRIMARY KEY, price DECIMAL(8,2), qty INTEGER,
  total DECIMAL(12,2) GENERATED ALWAYS AS (price * qty) STORED,
  sku TEXT GENERATED ALWAYS AS ('L-' || CAST(id AS TEXT)) CHECK (sku <> 'L-0'));
INSERT INTO line (id, price, qty) VALUES (1, 2.50, 4);     -- total 10.00, sku 'L-1'
UPDATE line SET qty = 6;                                    -- total 15.00
```

A stored generated column (SQL:2023 T175) is computed from the other
columns of its row by every INSERT, UPDATE, upsert and MERGE, before CHECK
constraints run. Its expression follows the CHECK rules (no subqueries,
parameters, aggregates, clock, sequences or ROW_ID) and cannot read
generated columns. Writes may give it only `DEFAULT`. The expression
source is stored with the table; columns it reads cannot be renamed or
change their type, or be dropped but with CASCADE, which drops the
generated column too, as PostgreSQL's does; the generated column itself
cannot be the primary key or take a DEFAULT.

As in PostgreSQL, an UPDATE, upsert or MERGE that assigns none of the
columns an expression reads keeps the column's value rather than
computing it again (`UPDATE line SET note = 'x'` leaves `total` alone).
It is computed anyway when the column itself is assigned (`SET total =
DEFAULT`), when a BEFORE trigger may change the row, and for expressions
that could read more than their columns: dates, times and intervals,
whose texts and zones follow session settings, and functions such as
`to_char`, `to_tsvector`, `current_setting` or `AT TIME ZONE`. An upsert
computes the generated columns of the row it proposes before its
conflict, as PostgreSQL does, so their errors are raised; those that
cannot fail (hashes, case, lengths, strings joined, comparisons) and
that nothing reads before (CHECKs, triggers, `excluded.` names, the
conflict's key) are computed only for the rows it inserts.

## SIMILAR TO and more string functions

```sql
SELECT code FROM parts WHERE code SIMILAR TO '[A-Z]{2}-[0-9]{3,4}(-X)?';
SELECT name SIMILAR TO '(Mc|Mac)%' , note NOT SIMILAR TO '%!%%' ESCAPE '!' FROM people;
SELECT INITCAP('hello wORLD'), TRANSLATE('2025-03-14', '-', '/'), ASCII('A'), CHR(233),
       WIDTH_BUCKET(price, 0, 100, 10), LOCALTIMESTAMP;
```

`SIMILAR TO` (SQL:2023 T141) matches the whole string against an SQL
regular expression: `%`, `_`, `|`, `*`, `+`, `?`, `{m}`, `{m,}`, `{m,n}`,
parentheses and bracket classes with ranges, `^` negation and
`[:ALPHA:]`, `[:DIGIT:]`, `[:ALNUM:]`, `[:UPPER:]`, `[:LOWER:]`,
`[:SPACE:]`; `ESCAPE` makes the next character literal. Like `LIKE`, it
matches bytes. Patterns compile to a Thompson automaton simulated with a
set of active states, so nested repetitions such as `(a|aa)*b` stay linear
in the input. `INITCAP`, `TRANSLATE` (by UTF-8 character), `ASCII`, `CHR`,
`WIDTH_BUCKET` and `LOCALTIME`/`LOCALTIMESTAMP` (the statement clock, as
the engine has no time zones) round out the string and numeric functions.

## Foreign keys

```sql
CREATE TABLE customer(id INTEGER PRIMARY KEY, email TEXT UNIQUE);
CREATE TABLE orders(
  id INTEGER PRIMARY KEY,
  customer_id INTEGER REFERENCES customer ON DELETE CASCADE ON UPDATE CASCADE,
  contact TEXT REFERENCES customer(email) ON DELETE SET NULL,
  parent_id INTEGER REFERENCES orders(id));            -- self-reference
CREATE TABLE line(order_id INTEGER, n INTEGER, UNIQUE (order_id, n));
CREATE TABLE shipment(id INTEGER PRIMARY KEY, order_id INTEGER, n INTEGER,
  CONSTRAINT shipped_line FOREIGN KEY (order_id, n) REFERENCES line (order_id, n) MATCH FULL);
DELETE FROM customer WHERE id = 7;   -- removes 7's orders, and their children in turn
SELECT * FROM information_schema.referential_constraints;
```

A `REFERENCES` column constraint or a `FOREIGN KEY (...)` table
constraint (SQL:2023 E141-04, F191, T191 to T193) names a parent table
and its primary key or the columns of one of its UNIQUE constraints. A
child row whose key has no NULL must match a parent row; `MATCH FULL`
also rejects partly NULL keys. `ON DELETE` and `ON UPDATE` take `NO
ACTION` (the default), `RESTRICT`, `CASCADE`, `SET NULL` or `SET
DEFAULT`. Checks are per statement: the statement first makes its own
changes, then the actions run generation by generation (so cascades
reach grandchildren and self-referencing trees), and finally every new
or changed child row must have its parent and no parent key in use by a
`NO ACTION` constraint may have gone. Rows that actions change still meet
their CHECK constraints, NOT NULL, UNIQUE and recomputed generated
columns. Any failure undoes the whole statement, with its actions.

Referenced tables cannot be dropped or truncated while another table
references them. Dropping a referencing column drops its foreign key;
a referenced column, and a referenced key, can be dropped only with
CASCADE, which drops the foreign keys of other tables that need it
(2BP01 otherwise, as in PostgreSQL).
Parent and child column types must compare: exact numbers with exact
numbers, DATE with TIMESTAMP, otherwise the same type. A referential
action cannot change a generated column. Constraints are stored with the
child table, appear in `information_schema.table_constraints`,
`key_column_usage` (with `position_in_unique_constraint`) and
`referential_constraints`, and are checked by `db_integrity_check`.
Finding child rows scans the child table once per constraint and
generation, with the removed parent keys in a hash map; parent lookups
use the primary-key or UNIQUE maps.

## Changing constraints

```sql
ALTER TABLE orders ADD CONSTRAINT positive_total CHECK (total >= 0);
ALTER TABLE customer ADD UNIQUE NULLS NOT DISTINCT (phone);
ALTER TABLE orders ADD FOREIGN KEY (agent_id) REFERENCES agent ON DELETE SET NULL;
ALTER TABLE orders DROP CONSTRAINT IF EXISTS positive_total;
```

`ALTER TABLE ... ADD [CONSTRAINT name]` takes a CHECK, UNIQUE or FOREIGN
KEY constraint with the same syntax and default names as CREATE TABLE,
and first checks every row the table holds: a CHECK that some row fails,
a repeated UNIQUE key or a row without its parent refuses the statement.
`DROP CONSTRAINT [IF EXISTS] name [RESTRICT | CASCADE]` removes one; a
UNIQUE constraint or primary key that a foreign key references is
refused (2BP01) but with CASCADE, which drops those foreign keys. Both
are transactional and logged, so later references, cycles between tables
and constraints on existing data are possible. Prepared statements that
write the table are prepared again after a CHECK or UNIQUE change. A
table created in the open transaction takes constraint changes too: its
CREATE TABLE log record carries its key, identity and columns as of
COMMIT, and each constraint added after it a record of its own. `ALTER
TABLE ... RENAME CONSTRAINT old TO new` renames a CHECK, UNIQUE, FOREIGN
KEY or primary key constraint in place, a referenced key too (42704 for
an unknown name, 42710 for a name taken); `ALTER INDEX name RENAME TO
new` of a key's or UNIQUE constraint's index renames the constraint, and
of a UNIQUE index renames it, as PostgreSQL's do (Rails' `rename_table`
renames `t_pkey` so), and MySQL's `ALTER TABLE ... RENAME INDEX` does
the same. PostgreSQL's `NOT VALID` after a CHECK or FOREIGN KEY is
accepted, the rows being checked at once, and `VALIDATE CONSTRAINT name`
then has nothing to do.

## Row membership, column aliases and transaction modes

```sql
SELECT * FROM orders WHERE (customer_id, sku) IN (SELECT customer_id, sku FROM returns);
SELECT * FROM orders WHERE (customer_id, sku) NOT IN (SELECT customer_id, sku FROM returns);
SELECT c, d FROM pairs AS p(c, d) JOIN totals t(c2, n) ON p.c = t.c2;
SELECT EXTRACT(DOW FROM d), EXTRACT(EPOCH FROM ts), EXTRACT(MILLISECONDS FROM ts),
       EXTRACT(CENTURY FROM d), CAST(code AS VARCHAR(3)), CAST(flag AS CHAR(5));
START TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY;
SET TRANSACTION READ WRITE;
```

A row-valued `IN` (or `NOT IN`) subquery compares whole rows under
three-valued logic: TRUE for an equal row, UNKNOWN when no row is equal but
one could be (a NULL on either side, every other column equal), else FALSE.
The subquery's rows are hashed once per evaluation, so the common case
without NULLs costs one lookup. A table, view or WITH query in FROM takes a
list of column names after its alias, as derived tables do. EXTRACT adds
DOW (Sunday 0), DECADE, CENTURY, MILLENNIUM, MILLISECONDS (exact, with the
microseconds) and EPOCH (exact DECIMAL seconds since 1970-01-01, a date's
without places). CAST to
`VARCHAR(n)` keeps the first n characters and `CHAR(n)` also pads, as SQL
specifies for casts; CAST to VARCHAR without a length is unbounded.
`START TRANSACTION`/`BEGIN` and `SET TRANSACTION` accept isolation levels
(read committed, repeatable read and serializable run as PostgreSQL's
do, see [transactions.md](transactions.md)), `READ ONLY` (writes and DDL are refused
until COMMIT or ROLLBACK), `READ WRITE` and `[NOT] DEFERRABLE`, apart by
commas or spaces; SET TRANSACTION must come before the transaction's
first change, and its isolation level before its first query, as must
`SET TRANSACTION SNAPSHOT 'name'`, which reads as of an exported snapshot
([transactions.md](transactions.md)).

## Deferred constraints

```sql
CREATE TABLE employee(id INTEGER PRIMARY KEY, team_id INTEGER);
CREATE TABLE team(id INTEGER PRIMARY KEY,
  lead_id INTEGER REFERENCES employee DEFERRABLE INITIALLY DEFERRED);
ALTER TABLE employee ADD FOREIGN KEY (team_id) REFERENCES team DEFERRABLE;
BEGIN;
INSERT INTO team VALUES (1, 10);        -- employee 10 does not exist yet
INSERT INTO employee VALUES (10, 1);
COMMIT;                                 -- checked here
BEGIN;
SET CONSTRAINTS ALL DEFERRED;           -- or a list of names; IMMEDIATE checks at once
...
```

A foreign key declared `DEFERRABLE` (SQL:2023 F271) can wait for COMMIT:
`INITIALLY DEFERRED` ones always do inside an explicit transaction, and
`SET CONSTRAINTS {ALL | name, ...} {DEFERRED | IMMEDIATE}` switches them
for the rest of the transaction. While deferred, the checks that a child
row has its parent and that no NO ACTION parent key still in use has gone
run at COMMIT over every change of the transaction; a violation refuses
the COMMIT and rolls the transaction back. Making a constraint IMMEDIATE
first checks what is pending. Referential actions (CASCADE, SET NULL, SET
DEFAULT) and RESTRICT never wait, and in autocommit every check runs at the
statement's end. `table_constraints` shows `is_deferrable` and
`initially_deferred`.

```sql
CREATE TABLE slot (pos INTEGER PRIMARY KEY DEFERRABLE, item TEXT,
  CONSTRAINT one_item UNIQUE (item) DEFERRABLE INITIALLY DEFERRED);
UPDATE slot SET pos = CASE pos WHEN 1 THEN 2 WHEN 2 THEN 1 END
  WHERE pos IN (1, 2);                  -- checked as the statement ends
BEGIN;
INSERT INTO slot VALUES (9, 'lamp');    -- 'lamp' may be there already
DELETE FROM slot WHERE item = 'lamp' AND pos <> 9;
COMMIT;                                 -- one_item checked here
ALTER TABLE team ALTER CONSTRAINT team_lead_id_fkey NOT DEFERRABLE;
```

UNIQUE and PRIMARY KEY constraints can be `DEFERRABLE [INITIALLY
DEFERRED]` too, as in PostgreSQL. Rows may then share a key while their
statement runs, and until COMMIT while the key is deferred. A deferrable
key that is not deferred is checked as each statement ends, so a
statement can move keys through each other's values. The key's map holds
one row of each key; the others wait beside it in a chain of that key,
and lookups by the key find them too. When the row in the map goes, the
next row of the chain takes its place. A row still waiting when the check
runs is a violation (23505). A deferrable INTEGER key is kept like any
other key, so tables with one are written by the resident writer. No
foreign key can reference a deferrable key (55000), and no `ON CONFLICT`
can use one as its arbiter (55000), as in PostgreSQL. TRUNCATE, ALTER
TABLE and DROP TABLE refuse a table whose rows are waiting (55006).
`pg_constraint` (`condeferrable`, `condeferred`), `pg_index`
(`indimmediate`), `pg_get_constraintdef`, `table_constraints`, SHOW
CREATE TABLE and dumps show the deferral.

`ALTER TABLE t ALTER CONSTRAINT name [NOT] DEFERRABLE [INITIALLY
{DEFERRED | IMMEDIATE}]` changes a foreign key's deferral, as PostgreSQL
17 does. The key is dropped and added again in one transaction, so its
rows are checked again. A constraint of another kind is refused (42809).

## Regular expressions

```sql
SELECT name FROM people WHERE name LIKE_REGEX '^[A-Z]' FLAG 'i';
SELECT OCCURRENCES_REGEX('a' IN 'banana'),                         -- 3
       POSITION_REGEX(AFTER 'an' IN 'banana' OCCURRENCE 2),        -- 6
       SUBSTRING_REGEX('(\w+)@(\w+)' IN 'mail bob@example' GROUP 2), -- example
       TRANSLATE_REGEX('(\w+) (\w+)' IN 'hello world' WITH '$2 $1'); -- world hello
SELECT REGEXP_REPLACE(phone, '[^0-9]', '', 'g') FROM contacts;
SELECT name FROM people WHERE name ~* '^\mmc[[:alpha:]]+';
```

`LIKE_REGEX`, `OCCURRENCES_REGEX`, `POSITION_REGEX`, `SUBSTRING_REGEX` and
`TRANSLATE_REGEX` (SQL:2023 F841–F847) take XQuery regular expressions:
`.`, classes with ranges, negation and subtraction (`[a-z-[aeiou]]`),
`\d \s \w \i \c` and their complements, Unicode categories `\p{Lu}` and
`\P{N}`, groups and `(?:…)`, alternation, greedy and reluctant quantifiers
(`*? +? ?? {m,n}?`), anchors `^ $` and back-references `\1`. `FLAG` takes
`s` (dot matches newlines), `m` (anchors at lines), `i` (case-insensitive,
with Unicode simple case mappings), `x` (ignore whitespace outside classes)
and `q` (literal pattern). The functions accept `FROM start`, `USING
CHARACTERS | OCTETS`, `OCCURRENCE n` (or `ALL` for TRANSLATE_REGEX, the
default), `GROUP g`, `START | AFTER` and `WITH replacement`, where `$N`
names a group and `\$` and `\\` are literal. Patterns may be computed per
row.

PostgreSQL's operators `~`, `~*`, `!~` and `!~*` and the functions
`REGEXP_LIKE`, `REGEXP_COUNT`, `REGEXP_INSTR`, `REGEXP_SUBSTR` and
`REGEXP_REPLACE` (with the positional arguments PostgreSQL and Oracle
give them) read PostgreSQL's dialect instead: `.` and negated classes
match a newline, POSIX classes in brackets (`[[:alpha:]]`, `[[:digit:]]`,
`[[:alnum:]]`, `[[:space:]]`, `[[:punct:]]`, `[[:upper:]]`,
`[[:lower:]]`, `[[:xdigit:]]`, ...), `\w` as `[[:alnum:]_]`, word
boundaries `\m \M \y \Y`, `\A` and `\Z`, escapes `\x41 \u0041 \e \f \v`,
a `]` first in brackets or alone as itself, embedded options `(?i)` and
`***=` for a literal pattern. Their options are PostgreSQL's: `i`, `c`,
`n` (newline-sensitive), `p`, `w`, `s`, `x`, `q`, and for REGEXP_REPLACE
`g`. REGEXP_REPLACE replaces the first match unless `g` or an occurrence
of 0 says every one; a fourth argument that is a string is its options,
a number its start; its replacement names groups `\1` to `\9` and the
whole match `\&`. Without a replacement (Oracle's form) every match is
removed. Lookahead `(?=…)` `(?!…)` and lookbehind `(?<=…)` `(?<!…)` work
there too (their parentheses do not capture).

`regexp_match(text, pattern [, options])` gives the first match's groups
as `text[]` (the whole match without groups, NULL without a match);
`regexp_matches(...)`, in the select list, a row per match with `'g'`
(else the first); `regexp_split_to_array` and `regexp_split_to_table`
the pieces between matches; `SUBSTRING(text FROM pattern)` (and
`substring(text, pattern)` with a string pattern) the first group's match,
else the match, and `SUBSTRING(text FROM pattern FOR escape)` the SIMILAR
form, all as in PostgreSQL.

Matching runs on Unicode code points (the subject must be UTF-8) with
the priorities of a backtracking matcher: the leftmost match, preferring
earlier alternatives and greedy or reluctant repetitions as written.
Without back-references a Pike VM runs in time linear in the subject;
with them a backtracking executor stops with `DB_LIMIT` after 20 million
steps. After an empty match the next one starts at the same place only if
it is not empty, as in Python 3.7 and later. A loop iteration that
matches nothing ends the loop. Searches from `FROM start` see the subject
from that position, so `^` matches there; positions are still counted
from the start of the whole subject. Invalid patterns, flags or
replacements raise `DB_SYNTAX`; bad positions, occurrences or groups
`DB_RANGE`. Unicode block escapes (`\p{IsBasicLatin}`) are not supported.
Up to 16 compiled patterns are cached per database.

## SEARCH and CYCLE in recursive queries

```sql
WITH RECURSIVE reach(node, depth) AS (
  SELECT 1, 0
  UNION ALL
  SELECT e.dst, r.depth + 1 FROM reach AS r JOIN edges AS e ON e.src = r.node)
  SEARCH DEPTH FIRST BY node SET visit
  CYCLE node SET looped USING trail
SELECT node, depth, looped FROM reach ORDER BY visit;
```

`SEARCH DEPTH FIRST` or `SEARCH BREADTH FIRST BY cols SET name` (SQL:2023
T131) adds a column whose order is the depth-first or breadth-first order
of the walk. `CYCLE cols SET mark [TO value DEFAULT value] USING path`
marks a row whose CYCLE values already appear on its path and does not
expand it, so a walk over a cyclic graph ends. Without TO and DEFAULT the
mark is a BOOLEAN (T133); otherwise the values are text, boolean or
integer literals. The sequence and path are opaque TEXT keys for ordering
and comparison: each element is the hexadecimal of an order-preserving
encoding of the BY or CYCLE values (NULL first), followed by `/`. The arms
must be SELECTs that each name the recursive query once in FROM.

## Sampling, percentages and CORRESPONDING

```sql
SELECT AVG(amount) FROM orders TABLESAMPLE BERNOULLI (5) REPEATABLE (42);
SELECT * FROM orders TABLESAMPLE SYSTEM (1);
SELECT * FROM scores ORDER BY points DESC FETCH FIRST 10 PERCENT ROWS WITH TIES;
SELECT * FROM staff UNION CORRESPONDING SELECT * FROM contractors;
SELECT * FROM a EXCEPT CORRESPONDING BY (id, email) SELECT * FROM b;
```

`TABLESAMPLE BERNOULLI (p)` keeps each row of a base table with
probability p percent, `SYSTEM (p)` each block of 64 row IDs (SQL:2023
T613). Decisions hash the row ID with the `REPEATABLE (seed)` value, so a
repeatable sample stays the same while rows are added or removed around
it; without REPEATABLE every execution draws a new seed. Sampling the
inner side of a LEFT JOIN happens before null extension; RIGHT and FULL
joins of a sampled table are refused. `FETCH FIRST p PERCENT ROWS ONLY |
WITH TIES` (F866) returns ceil(p × n / 100) rows of the n ordered rows,
computed exactly, after OFFSET; it requires ORDER BY, and p may be a
parameter. `UNION`, `INTERSECT` and `EXCEPT` take `CORRESPONDING [BY
(columns)]` (F301, F302): operands are matched by column name, in the
left operand's order.

## Unicode case mapping and trims

`UPPER`, `LOWER` and `INITCAP` map every Unicode letter with the simple
case mappings of Unicode 15.1 (one character to one character: `ß` stays
`ß`, `İ` lowers to `i`); text that is not valid UTF-8 keeps the ASCII
rules. `LTRIM(text, characters)`, `RTRIM(text, characters)` and
`BTRIM(text [, characters])` (SQL:2023 T056) remove any of the given
characters from the start, the end or both; with one argument they remove
spaces. `TRIM(LEADING|TRAILING|BOTH c FROM text)` still takes a single
character, as the standard requires.

## Intervals

```sql
CREATE TABLE trips(id INTEGER, took INTERVAL HOUR TO MINUTE, term INTERVAL YEAR TO MONTH);
INSERT INTO trips VALUES (1, INTERVAL '2:30' HOUR TO MINUTE, INTERVAL '1-6' YEAR TO MONTH);
SELECT DATE '2026-01-31' + INTERVAL '1' MONTH;             -- 2026-02-28
SELECT TIMESTAMP '2026-01-02 06:00:00' - TIMESTAMP '2026-01-01 00:00:00';  -- 1 06:00:00
SELECT AVG(took), SUM(took) FROM trips WHERE took > INTERVAL '90' MINUTE;
SELECT INTERVAL '1 day 2 hours', CAST('3 weeks' AS INTERVAL), EXTRACT(HOUR FROM took) FROM trips;
SELECT SUM(v) OVER (ORDER BY at RANGE BETWEEN INTERVAL '1' HOUR PRECEDING AND CURRENT ROW) FROM events;
```

`INTERVAL YEAR TO MONTH` and `INTERVAL DAY TO SECOND` (SQL:2023 F052)
are two types: a year-month interval counts months, a day-time interval
counts seconds to the microsecond, and the two never mix. Columns, CASTs
and literals take any qualifier — `YEAR`, `YEAR TO MONTH`, `MONTH`, `DAY`,
`DAY TO HOUR|MINUTE|SECOND`, `HOUR`, `HOUR TO MINUTE|SECOND`, `MINUTE`,
`MINUTE TO SECOND`, `SECOND`, with `(p)` leading and `(s)` fractional
seconds precisions — which decides how text is read and what an
assignment keeps: trailing fields are truncated and seconds rounded to
the precision. A bare `INTERVAL` is DAY TO SECOND. Literals use the
qualifier's format (`'2-6' YEAR TO MONTH`, `'3 12:30:45.5' DAY TO SECOND`)
or quantities with units (`'1 year 2 months'`, `'1.5 hours'`,
`'3 days 04:05:06'`). Values print as `[-]Y-M` or `[-][D ]HH:MM:SS[.f]`.

Intervals add and subtract, negate, multiply and divide by numbers
(months truncate toward zero, seconds round to microseconds), compare,
group, sort, index and aggregate with SUM, AVG, MIN and MAX. Adding a
year-month interval to a DATE or TIMESTAMP keeps the day within the month
(January 31 plus one month is February 28); a DATE plus a day-time
interval is a TIMESTAMP, and a TIME wraps around midnight. TIMESTAMP and
TIME differences are DAY TO SECOND intervals, while DATE - DATE still
counts days. EXTRACT reads YEAR and MONTH or DAY, HOUR, MINUTE, SECOND
and EPOCH, each with the interval's sign, and RANGE window frames over
datetime keys take interval offsets. Months stay below 10^9 and seconds
below 10^14.

### PostgreSQL's interval

```sql
SET interval_model = postgresql;                 -- a server's default
SELECT INTERVAL '1 month 15 days 02:00';          -- 1 mon 15 days 02:00:00
SELECT INTERVAL '1 month' = INTERVAL '30 days';   -- true
SELECT TIMESTAMP '2024-01-31' + INTERVAL '1 month 1 day';   -- 2024-03-01 00:00:00
SELECT INTERVAL '1 mon 2 days 03:04:05' * 1.7, now() - created FROM orders;
SELECT justify_interval(INTERVAL '1 mon -1 hour'), age(TIMESTAMP '2001-04-10', TIMESTAMP '1957-06-13'),
       make_interval(days => 10, hours => 2), EXTRACT(EPOCH FROM INTERVAL '1 month');
CREATE TABLE shifts (id INT, took INTERVAL, cut INTERVAL HOUR TO MINUTE, fine INTERVAL(2));
```

Under `interval_model = postgresql` every `INTERVAL` (a type, a CAST, a
literal) is PostgreSQL's interval: months, days and microseconds kept
apart, each with its own sign, as PostgreSQL keeps them. Its text is
PostgreSQL's in both directions: quantities with units in any order
(`'1 year 2 mons'`, `'1.5 years'`, `'3 days 04:05:06'`, `'@ 2 hours
ago'`), SQL's `Y-M` and `D H:M:S` with a sign per field, ISO 8601's
`P1Y2M3DT4H5M6S` and its alternative forms, a field at most once; it
prints as `1 year 2 mons 3 days 04:05:06.5`. A qualifier keeps its fields
(`'1 year 2 months 3 days'::interval month` is `1 year 2 mons`) and gives
a bare number its unit (`INTERVAL '24' HOUR` is `24:00:00`); `INTERVAL(p)`
and `SECOND(p)` round the seconds to p places.

Comparisons, grouping, DISTINCT, joins, indexes and sorting take a month
as 30 days and a day as 24 hours, so `'1 mon'`, `'30 days'` and `'720
hours'` are one value (MIN and MAX return the last of equal ones, as
PostgreSQL's). Arithmetic is PostgreSQL's: intervals add field by field;
numbers multiply and divide them with fractions cascading down (a month
to 30 days, a day to 24 hours); a datetime moves by months (the day kept
within the month), then days on the calendar, then the time, a
timestamptz in the session's zone across daylight saving; DATE plus an
interval is a TIMESTAMP; a timestamp minus a timestamp is days and a time
below 24 hours. An untyped string beside a datetime or an interval takes
PostgreSQL's reading (`time '10:00' + '1 hour'`, `timestamp '2024-01-02'
- '2024-01-01'`). EXTRACT reads every field (an epoch takes a year as
365.25 days), SUM and AVG add field by field, and `justify_hours`,
`justify_days`, `justify_interval`, `make_interval` (by position or by
name) and `age` (with one datetime: from today's midnight) are
PostgreSQL's. So are `to_char(interval, format)` (hours past 24 kept),
`date_trunc('unit', interval)` (a quarter keeps its first month, a
decade, century or millennium its first year; `week` is refused, as
there), `date_bin` and `time_bucket` widths (months alone bucket by
months in `time_bucket`; `date_bin` refuses them), RANGE window offsets
over datetime and interval keys, and `generate_series` of dates by an
interval, which counts in timestamptz as PostgreSQL's does. The binary
wire form is PostgreSQL's too. Months and days stay within 32 bits and
microseconds within 64, as in PostgreSQL.

A column keeps its type whatever the model says later. `pg_catalog.interval`
names PostgreSQL's interval under either model, and `SHOW CREATE TABLE`
and dumps write it so outside the model, so a dump restores under either.
A statement prepared under one model is prepared again after `SET
interval_model`.

## SQL-invoked functions

```sql
CREATE FUNCTION net(price DECIMAL(10,2), rate DECIMAL(4,3)) RETURNS DECIMAL(10,2)
  DETERMINISTIC RETURN price * (1 - rate);
CREATE FUNCTION customer_name(k INTEGER) RETURNS VARCHAR(40) READS SQL DATA
  RETURN (SELECT name FROM customers WHERE id = k);
CREATE OR REPLACE FUNCTION label(k INTEGER) RETURNS TEXT RETURNS NULL ON NULL INPUT
  RETURN customer_name(k) || ' #' || CAST(k AS TEXT);
SELECT label(customer_id), SUM(net(price, 0.2)) FROM orders GROUP BY label(customer_id);
SELECT * FROM information_schema.routines;
DROP FUNCTION label;
```

`CREATE [OR REPLACE] FUNCTION name ([IN] param type, ...) RETURNS type
[characteristics] RETURN expression` (SQL:2023 T321) defines a function
whose body is one expression over its parameters (see Functions with
SQL/PSM bodies for the others): CASE, subqueries that
read tables, calls of other functions and any built-in. The
characteristics `LANGUAGE SQL`, `[NOT] DETERMINISTIC`, `CONTAINS SQL`,
`READS SQL DATA`, `MODIFIES SQL DATA`, `NO SQL`, PostgreSQL's `VOLATILE`,
`STABLE` and `IMMUTABLE`, `SPECIFIC name`, `PARAMETER STYLE SQL` and
`{RETURNS NULL | CALLED} ON NULL INPUT` may come in any order. Arguments
are assigned to the parameter types as an INSERT assigns to columns
(numbers convert and round, DATE widens to TIMESTAMP, VARCHAR limits are
enforced), a quoted string of no type reads as its parameter's type, as
in PostgreSQL (`next_day('2024-01-31')` of a DATE; among overloads one
that takes a string first), and the body's value is cast to the return
type, which must be assignable from it. Inside the body a column of an
inner query hides a parameter of the same name, and `name.param` names
the parameter explicitly.

The definition is stored as text, like a view, and compiled at each call
site, so the body sees the tables, views and functions that exist when the
calling statement is prepared. A statement prepared before a function or
view it uses is replaced or dropped fails with DB_STATE and must be
prepared again; a rolled back replacement leaves it valid. Bodies cannot
call themselves, use aggregates or window functions at their top level,
contain parameters, or use NEXTVAL, SETVAL or NEXT VALUE FOR, and CHECK
constraints and generated columns cannot call functions. A name already
used by a built-in function or keyword form is refused unless written
with its schema (`public.f`): calls without the schema then reach the
built-in function, as in PostgreSQL. Calls work
anywhere an expression does, including GROUP BY (calls of the same
function with the same arguments match), window clauses, RETURNING, MERGE
and recursive queries; each call site counts toward the limit of 64
nested queries per statement. An error inside a body points at the call
and names the function. `information_schema.routines` and
`information_schema.parameters` describe functions and their parameters.
`DROP FUNCTION name [(types)] [RESTRICT | CASCADE]` refuses to drop a
trigger function that triggers execute (2BP01), or with CASCADE drops
those triggers and the views that call the function with it.

```sql
CREATE FUNCTION greet(name TEXT, greeting TEXT DEFAULT 'hello', mark TEXT = '!')
  RETURNS TEXT RETURN greeting || ' ' || name || mark;
SELECT greet('ann'), greet('bob', 'hi'), greet('cy', mark => '?'),
       greet(greeting := 'hey', name := 'dee');
```

A parameter may have a default, `param type DEFAULT value` or `param
type = value` (T522, T523, T525, as in PostgreSQL): a call that leaves
out the last parameters, or names the others, takes their defaults.
After an input parameter with a default, every input parameter needs
one (42P13), and an OUT parameter takes none. Arguments may be named,
`name => value` or `name := value` (T524), after any positional ones and
in any order. A default is read in the routine's schema at each call,
so `DEFAULT CURRENT_TIMESTAMP` or `DEFAULT NEXT VALUE FOR s` gives a new
value each time. It reads no columns, parameters or `?` markers, and
one whose value is fixed is computed when the routine is created, so
`n SMALLINT DEFAULT 100000` fails there (22003). Among overloads, one
that takes as many arguments as the call is chosen; otherwise the first
that the call fits with its defaults. `parameter_default` in
`information_schema.parameters`, `pronargdefaults` and `proargdefaults`
in `pg_proc`, and `pg_get_function_arguments` show them.

PostgreSQL's VARIADIC last parameter, an array (`f(sep text, VARIADIC
parts text[])`), takes the arguments from its place on as the array's
elements: `f('-', 'a', 'b')`; `f('-', VARIADIC ARRAY['a', 'b'])` passes
an array as it is, also by name (`VARIADIC parts => ...`).
`pg_proc.provariadic` holds the element type and
`pg_get_function_arguments` shows the keyword. A VARIADIC parameter that
is not an array or not the last is refused (42P13). The built-in
functions of any number of arguments take a VARIADIC array where
PostgreSQL's do: `format(f, VARIADIC a)`, `concat(VARIADIC a)`,
`concat_ws(sep, VARIADIC a)` and `json[b]_build_object` and `_array`; a
NULL array gives NULL, or no arguments to format. PostgreSQL's names of
the parameters of `make_interval`, `make_date`, `make_time`,
`make_timestamp[tz]` and the `jsonb_path_*` functions (`vars`, `silent`)
name their arguments too, the left-out ones taking their defaults.

## Triggers

```sql
CREATE TRIGGER audit_balance AFTER UPDATE OF balance ON accounts
  REFERENCING OLD ROW AS o NEW ROW AS n
  FOR EACH ROW WHEN (o.balance <> n.balance)
  INSERT INTO audit VALUES (n.id, o.balance, n.balance, CURRENT_TIMESTAMP);
CREATE TRIGGER normalize BEFORE INSERT OR UPDATE ON accounts FOR EACH ROW
  BEGIN ATOMIC
    SET new.owner = UPPER(TRIM(new.owner));
    SET new.balance = COALESCE(new.balance, 0);
  END;
CREATE TRIGGER no_overdraft BEFORE UPDATE ON accounts FOR EACH ROW WHEN (new.balance < 0)
  SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'balance cannot go negative';
CREATE TRIGGER totals AFTER INSERT ON orders REFERENCING NEW TABLE AS added
  FOR EACH STATEMENT UPDATE stats SET orders = orders + (SELECT COUNT(*) FROM added);
DROP TRIGGER totals;
```

`CREATE TRIGGER name {BEFORE | AFTER} event [OR event ...] ON table
[REFERENCING ...] [FOR [EACH] {ROW | STATEMENT}] [WHEN (condition)]
action` (SQL:2023 T211, T212, T213, T217) runs an action when INSERT,
UPDATE [OF columns] or DELETE changes a base table. The action is one
statement, `BEGIN ATOMIC statement; ... END`, or PostgreSQL's `EXECUTE
FUNCTION name (arguments)` of a PL/pgSQL trigger function
([compatibility](compatibility.md#trigger-functions)). Row triggers see
the changed row as `NEW` and `OLD` unless REFERENCING renames them (`OLD
[ROW] [AS] o`, `NEW [ROW] [AS] n`); AFTER triggers may also name `OLD
TABLE` and `NEW TABLE` transition tables, which their statements read
like tables.
Statement triggers are FOR EACH STATEMENT, the default, and fire once per
statement even when it changes no rows.

BEFORE row triggers run on each proposed row, before generated columns,
CHECK constraints and keys are checked: `SET new.column = expression`
changes the row, and `SIGNAL SQLSTATE 'xxxxx' [SET MESSAGE_TEXT =
'text']` rejects the statement with DB_CONSTRAINT. BEFORE triggers in
this form cannot change data (SQL's rule; PostgreSQL's trigger functions
can: [trigger functions](compatibility.md#trigger-functions)). AFTER
triggers run INSERT, UPDATE, DELETE or MERGE
statements, or SIGNAL, once the statement's changes and its referential
actions are done: row triggers for every changed row, including rows that
cascading foreign keys changed, and statement triggers for the
statement's own table. Triggers of one timing fire in the order they
were created, each for all its rows in turn. MERGE fires the triggers of
the events its clauses cause, and `INSERT ... ON CONFLICT DO UPDATE`
runs BEFORE INSERT on every proposed row, then BEFORE UPDATE and UPDATE
triggers for rows it updates. As in PostgreSQL, a statement trigger for
several events fires once for each of them such a statement can cause:
INSERT, UPDATE, DELETE before it, DELETE, UPDATE, INSERT after it.
`UPDATE OF columns` fires when the SET list names one of them (referential
actions count as naming their columns).

Everything a trigger does belongs to the triggering statement: it commits
or rolls back with it, and in autocommit mode the statement runs in a
transaction of its own. Triggers may fire other triggers, up to 16 levels
deep. A trigger is checked when created by compiling its statements, and
compiled again when a statement first fires it after the catalog, the
default schema, privileges or policies changed, so it sees the tables
and columns as they are then; until such a change the session keeps its
triggers compiled for its next statements. As in PostgreSQL, a trigger
may take the name of a table or of another table's trigger: the
triggers are told apart by their tables in `DROP TRIGGER [IF EXISTS]
name ON table`, `COMMENT ON TRIGGER name ON table` and `CREATE OR
REPLACE TRIGGER`, which replaces the table's trigger of the name. DROP
TABLE drops the table's triggers and RENAME TABLE keeps them;
`information_schema.triggers` lists them with one row per event. The
CLI keeps the semicolons inside `BEGIN ATOMIC ... END` together.

```sql
ALTER TABLE accounts DISABLE TRIGGER no_overdraft;
ALTER TABLE accounts ENABLE REPLICA TRIGGER audit_balance;
SET session_replication_role = replica;      -- origin, replica or local
ALTER TABLE accounts ENABLE TRIGGER ALL;
```

`ALTER TABLE table {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER {name
| ALL | USER}` sets a trigger's state, PostgreSQL's `tgenabled`: a
disabled trigger does not fire; an enabled one fires unless the
session's `session_replication_role` is `replica`; one enabled for
REPLICA fires only then, one enabled ALWAYS in any session. `ALL` and
`USER` name each trigger of the table (foreign keys are no triggers
here, and stay enforced). The state belongs to the trigger: it is kept,
rolled back with its transaction, and dumped as pg_dump writes it, an
`ALTER TABLE ... DISABLE TRIGGER` after the `CREATE TRIGGER`. `SET
[LOCAL] session_replication_role`, `RESET` and `SHOW` keep the role for
the session or the transaction. `pg_trigger` lists the triggers with
their states, type bits, arguments, `UPDATE OF` columns and transition
tables, and `pg_get_triggerdef(oid)` gives a trigger's `CREATE TRIGGER`
as it was written.

### INSTEAD OF triggers

```sql
CREATE VIEW dept_totals AS SELECT dept, SUM(salary) AS total, COUNT(*) AS n
  FROM emp GROUP BY dept;
CREATE TRIGGER raise INSTEAD OF UPDATE ON dept_totals FOR EACH ROW
  UPDATE emp SET salary = salary + (new.total - old.total) / old.n WHERE dept = old.dept;
CREATE TRIGGER close_dept INSTEAD OF DELETE ON dept_totals
  DELETE FROM emp WHERE dept = old.dept;
UPDATE dept_totals SET total = total + 1000 WHERE dept = 'dev';
DELETE FROM dept_totals WHERE n < 2 RETURNING dept;
```

`CREATE TRIGGER name INSTEAD OF {INSERT | UPDATE | DELETE} [OR ...] ON
view [REFERENCING OLD [ROW] AS o NEW [ROW] AS n] [FOR EACH ROW] [WHEN
(condition)] action` (T213) makes a view take changes of that kind,
whatever its query: the statement changes nothing itself, and the
triggers run once for each row of the view it would change. DELETE and
UPDATE read the view and keep the rows their WHERE accepts, with OLD the
view's row; UPDATE's NEW is OLD with the SET list applied; INSERT's NEW is
a row of the view built from VALUES or a query, NULL in columns it does
not list. Every row is computed before any trigger fires. A trigger for
the event takes precedence over updating the view automatically; without
one, a view that is not updatable refuses the change. RETURNING returns
the NEW rows, or the OLD rows of DELETE, and the statement counts the rows
the triggers were run for. INSTEAD OF triggers are row triggers on views,
without transition tables or an UPDATE column list; BEFORE and AFTER
triggers stay on base tables. DROP VIEW drops a view's triggers and
renaming it keeps them; `information_schema.triggers` reports the timing
`INSTEAD OF`, and `information_schema.views` reports
`is_trigger_updatable`, `is_trigger_deletable` and
`is_trigger_insertable_into`. A statement prepared before an INSTEAD OF
trigger for its view and event was created or dropped fails with
`DB_STATE` and must be prepared again.

## OVERLAPS and UNIQUE predicates

```sql
SELECT * FROM bookings a JOIN bookings b ON a.room = b.room AND a.id < b.id
WHERE (a.starts, a.ends) OVERLAPS (b.starts, b.ends);
SELECT (TIMESTAMP '2026-01-01 10:00:00', INTERVAL '2' HOUR) OVERLAPS (slot_start, slot_end);
SELECT dept FROM staff s WHERE UNIQUE (SELECT email FROM staff t WHERE t.dept = s.dept);
SELECT ABS(TIMESTAMP '2026-01-01 00:00:00' - TIMESTAMP '2026-01-03 12:00:00');   -- 2 12:00:00
```

`(start, end) OVERLAPS (start, end)` (SQL:2023 8.14, F053) compares two
periods of DATE, TIME or TIMESTAMP values; either end may be written
first, or given as an interval from the start. Each period runs from its
smaller end, and the result follows the standard's definition under
three-valued logic, so periods that only touch do not overlap and a NULL
end usually makes the answer unknown. `UNIQUE (query)` (8.11, F291) is
true when no two rows of the query without NULLs are equal, and may be
correlated. `ABS` also takes intervals.

## Row pattern recognition (MATCH_RECOGNIZE)

```sql
SELECT * FROM ticker MATCH_RECOGNIZE (
  PARTITION BY symbol ORDER BY day
  MEASURES strt.day AS start_day, LAST(down.day) AS bottom, LAST(up.day) AS end_day,
           COUNT(*) AS days, AVG(price) AS mean, MATCH_NUMBER() AS match
  ONE ROW PER MATCH
  AFTER MATCH SKIP TO LAST up
  PATTERN (strt down+ up+)
  DEFINE down AS down.price < PREV(down.price),
         up AS up.price > PREV(up.price)
) AS mr;

SELECT symbol, day, price, step, run_length FROM ticker MATCH_RECOGNIZE (
  PARTITION BY symbol ORDER BY day
  MEASURES CLASSIFIER() AS step, FINAL COUNT(*) AS run_length
  ALL ROWS PER MATCH
  PATTERN (flat{2,}? | PERMUTE(rise, fall) {- noise -}*)
  SUBSET move = (rise, fall)
  DEFINE flat AS price = PREV(price), rise AS price > PREV(price),
         fall AS price < PREV(price), noise AS COUNT(move.*) < 2
) AS mr;
```

`table MATCH_RECOGNIZE (...) [AS] name` (SQL:2016 and SQL:2023 R010)
finds runs of rows that match a regular expression over pattern
variables, in each partition in ORDER BY order. A variable matches a row
when its DEFINE condition is true with the row mapped to it; undefined
variables match any row. PATTERN takes concatenation, `|`, grouping,
`*`, `+`, `?`, `{n}`, `{n,}`, `{,m}` and `{n,m}`, each reluctant with a
trailing `?`, the anchors `^` and `$`, `PERMUTE(...)` and exclusion
`{- ... -}`; alternatives and repetitions are tried in the standard's
preference order, as by a backtracking regular expression engine.
`SUBSET u = (a, b)` names a union of variables.

In DEFINE and MEASURES, `a.col` is the column of the last row mapped to
`a`, and a bare column the last row so far (in DEFINE, the row being
tested). `FIRST(expr [, n])` and `LAST(expr [, n])` read the n-th row of a
variable from the start or the end of the match, `PREV(expr [, n])` and
`NEXT(expr [, n])` move n rows from it, also around FIRST and LAST; an
expression is NULL when there is no such row. `CLASSIFIER()` gives the
variable of a row, `MATCH_NUMBER()` numbers the partition's matches, and
COUNT (also `COUNT(a.*)`), SUM, AVG, MIN and MAX aggregate a variable's
rows. In MEASURES these see the match up to the row being reported
(RUNNING) unless marked FINAL, which sees the whole match.

ONE ROW PER MATCH (the default) returns the PARTITION BY columns and the
measures; ALL ROWS PER MATCH returns every row of every match: the
PARTITION BY and ORDER BY columns, the measures, then the input's other
columns. ALL ROWS PER MATCH shows empty matches as one row unless OMIT
EMPTY MATCHES; WITH UNMATCHED ROWS adds the rows no match covers, with
NULL measures. AFTER MATCH SKIP PAST LAST ROW (the default), TO NEXT ROW,
TO FIRST v and TO [LAST] v choose where the next match may start; a skip
to a variable the match did not use, or back to its first row, fails
with DB_STATE. Unquoted variable names fold to lower case, so CLASSIFIER
returns them in lower case. The input is any table, view or derived table
(the first FROM item, joined with others afterwards); the output is a
derived table, so it can be filtered, grouped, joined and used in views.
Conditions that read only the tested row and its neighbours are computed
once per row and variable; others are evaluated on every attempt, and a
match attempt stops with DB_LIMIT after four million steps. DEFINE and
MEASURES take no subqueries, parameters or window functions.

## Domains

```sql
CREATE DOMAIN quantity AS INTEGER DEFAULT 1 NOT NULL
    CONSTRAINT positive CHECK (VALUE > 0);
CREATE DOMAIN sku AS VARCHAR(12) CHECK (VALUE LIKE 'SKU-%');

CREATE TABLE line (id INTEGER PRIMARY KEY, item sku, qty quantity, spare quantity DEFAULT 5);
INSERT INTO line (id, item) VALUES (1, 'SKU-7');       -- qty 1, spare 5
INSERT INTO line VALUES (2, 'SKU-8', 0, 1);             -- fails: positive
SELECT CAST(? AS quantity);                             -- checks the value
CREATE FUNCTION half(q quantity) RETURNS quantity RETURN q / 2;

ALTER DOMAIN quantity SET DEFAULT 10;                   -- qty now defaults to 10
ALTER DOMAIN quantity ADD CONSTRAINT bounded CHECK (VALUE <= 1000);
ALTER DOMAIN quantity DROP CONSTRAINT bounded;
ALTER DOMAIN quantity RENAME CONSTRAINT positive TO above_zero;
ALTER DOMAIN quantity DROP NOT NULL;
DROP DOMAIN sku;                                        -- fails while line.item uses it
SELECT * FROM information_schema.domains;
```

`CREATE DOMAIN name [AS] type` (SQL:2023 F251) names a built-in data type
with a literal or clock DEFAULT and constraints: `NOT NULL` or `NULL`, and
`[CONSTRAINT name] CHECK (condition)`, where `VALUE` is the value being
checked; unnamed checks are called `domain_check`, `domain_check1`, and so
on. A domain types table columns (CREATE TABLE and ADD COLUMN), CAST
targets and function parameters and results. Every value written to a
column of the domain, cast to it, passed to such a parameter or returned
by such a function must satisfy its constraints; an unknown result
passes a CHECK, as for table constraints. A column without a DEFAULT of
its own takes the domain's, including later changes to it; `ALTER COLUMN
... DROP DEFAULT` returns a column to the domain's default. ADD COLUMN
checks the value existing rows receive.

`ALTER DOMAIN` sets or drops the default and NOT NULL, adds a CHECK
(stored values of every column of the domain must satisfy it), drops one
(`IF EXISTS`) and renames one. `DROP DOMAIN [IF EXISTS] name [RESTRICT]`
refuses while a column or function uses the domain; CASCADE, `NOT VALID`,
`COLLATE`, renaming a domain and domains of domains are not supported.
Domains share the namespace of tables, views, functions and triggers and
cannot take a built-in type's name. Statements prepared before a domain
changes fail with DB_STATE. CHECK conditions take no subqueries,
parameters, SQL-invoked functions, clocks, sequences or casts to domains;
TRY_CAST cannot target a domain. `information_schema.domains`,
`domain_constraints` and `check_constraints` describe domains, and
`information_schema.columns` names a column's domain (`domain_name`);
`column_default` shows only a column's own default.

## The MATCH predicate

```sql
SELECT o.id FROM orders AS o
WHERE NOT ((o.customer, o.region) MATCH FULL (SELECT id, region FROM customers));

SELECT (1, NULL) MATCH PARTIAL (SELECT a, b FROM t),          -- some row has a = 1
       (3, 3) MATCH UNIQUE SIMPLE (SELECT a, b FROM t),        -- exactly one row equals it
       5 MATCH (VALUES (1), (5));
```

`row MATCH [UNIQUE] [SIMPLE | PARTIAL | FULL] (query)` (SQL:2023 F741)
tests a row, or a single value, against a query's rows with the rules of
referential constraints, and is never unknown. SIMPLE (the default) is
true when the row has a NULL; PARTIAL and FULL are true when it is all
NULL, and FULL is false when only some of it is. Otherwise a row of the
query must equal it, for PARTIAL in its non-NULL values, and with UNIQUE
exactly one row must. The query may be correlated and its width must be
the row's. Predicate subqueries (MATCH, IN, ANY, ALL and UNIQUE) read
their columns by position, so their select lists may repeat a name.

## Assertions

```sql
CREATE ASSERTION no_overdraft
    CHECK (NOT EXISTS (SELECT 1 FROM accounts WHERE balance < 0));
CREATE ASSERTION within_budget
    CHECK ((SELECT SUM(balance) FROM accounts) <= (SELECT SUM(total) FROM budget))
    DEFERRABLE INITIALLY DEFERRED;

UPDATE accounts SET balance = balance - 500 WHERE id = 1;  -- fails if it overdraws
BEGIN;
INSERT INTO accounts VALUES (9, 1000);                     -- may exceed the budget for now
UPDATE budget SET total = total + 1000;
COMMIT;                                                    -- within_budget decides here
SET CONSTRAINTS within_budget IMMEDIATE;                   -- in a transaction: check now
DROP ASSERTION within_budget;
SELECT * FROM information_schema.assertions;
```

`CREATE ASSERTION name CHECK (condition) [[NOT] DEFERRABLE] [INITIALLY
{IMMEDIATE | DEFERRED}]` (SQL:2023 F521) states a condition over the whole
database; it may read any tables, views and functions. The condition must
hold when the assertion is created, and is then checked when a data
change (INSERT, UPDATE, DELETE, MERGE, TRUNCATE, also through views)
ends, if the change wrote rows of a table the assertion reads: false
fails the statement and undoes it, triggers included; unknown passes.
Changes made by triggers are checked when the statement that fired them
ends. A deferred assertion is checked at COMMIT instead, which rolls the
transaction back when it fails; `SET CONSTRAINTS {ALL | name, ...}
{DEFERRED | IMMEDIATE}` changes the mode for the rest of the
transaction, checking at once what becomes immediate. Which tables an
assertion reads is found by the names in its text and in the views and
functions it names, so a change may check an assertion that does not
depend on it. DROP TABLE, DROP VIEW and RENAME of a table an assertion
names fail; `DROP ASSERTION [IF EXISTS] name` removes one. Assertions
share the namespace of tables and are not tables; parameters are not
allowed in them. `information_schema.assertions` lists them with their
deferral, and `check_constraints` gives their conditions.

## Unicode normalization

```sql
SELECT NORMALIZE('e' || CHR(769)) = CHR(233);              -- TRUE: NFC composes
SELECT NORMALIZE(CHR(64257), NFKD);                          -- 'fi'
SELECT name FROM users WHERE name IS NOT NFC NORMALIZED;
SELECT NORMALIZE(name, NFKC) AS key, COUNT(*) FROM users GROUP BY NORMALIZE(name, NFKC);
```

`NORMALIZE(text [, NFC | NFD | NFKC | NFKD])` (SQL:2023 T061) returns the
text in the Unicode normalization form (NFC when omitted), and `text IS
[NOT] [NFC | NFD | NFKC | NFKD] NORMALIZED` tests whether it is in that
form, following UAX #15: full canonical or compatibility decomposition,
canonical ordering of combining marks, and canonical composition for NFC
and NFKC, with Hangul syllables composed and decomposed algorithmically.
The tables (src/unicode_norm.c, generated by scripts/unicode_norm.py) are
from Unicode 15.1.0, the version of the case mappings. NULL gives NULL;
text that is not valid UTF-8 fails with DB_TYPE.

## LIKE, chained transactions and session values

```sql
CREATE TABLE archive (LIKE orders INCLUDING ALL, archived_at TIMESTAMP);
CREATE TABLE scratch (LIKE orders);          -- columns, types, domains, NOT NULL

BEGIN;
INSERT INTO orders VALUES (1, 'a');
COMMIT AND CHAIN;                           -- a new transaction, same access mode
UPDATE orders SET note = 'b';
ROLLBACK AND NO CHAIN;

SELECT CURRENT_USER, SESSION_USER, CURRENT_SCHEMA, CURRENT_CATALOG;  -- dsadb, dsadb, public, dsadb
DROP TABLE scratch RESTRICT;
```

`LIKE source` in CREATE TABLE (T171) copies the columns of a table or
view, with their types, domains and NOT NULL, at the point where it
appears among other column and constraint definitions; `{INCLUDING |
EXCLUDING} {DEFAULTS | CONSTRAINTS | GENERATED | IDENTITY | INDEXES |
COMMENTS | STATISTICS | STORAGE | COMPRESSION | ALL}` (T173 and
PostgreSQL's) also copies the columns' own defaults, the CHECK
constraints (with their names), the generation expressions, the identity
column (a new generator with the source's options), the keys and
indexes, and the column comments; STATISTICS, STORAGE and COMPRESSION
change nothing here. INDEXES copies the primary key, UNIQUE and EXCLUDE
constraints, UNIQUE indexes and plain indexes on columns, with their
INCLUDE columns, methods and structures, under the names PostgreSQL
gives copies (`b_pkey`, `b_x_key`, `b_z_excl`, an index's `b_x_y_idx`);
indexes on expressions or with a WHERE condition and WITHOUT OVERLAPS
keys are not copied. A second primary key is PostgreSQL's 42P16. Foreign
keys are not copied, as in PostgreSQL. A SERIAL column's copy shares
its sequence through its default, as PostgreSQL's does. The source is
read when the statement is prepared.

`COMMIT` and `ROLLBACK` take `AND [NO] CHAIN` (T261): with CHAIN a new
transaction starts at once with the same access mode, and SET CONSTRAINTS
modes start afresh. CURRENT_USER, SESSION_USER and SYSTEM_USER are
`dsadb`, CURRENT_ROLE is NULL, and CURRENT_SCHEMA and CURRENT_CATALOG
are the schema and catalog the information schema reports. DROP of any
object takes RESTRICT, which is what it does; CASCADE is refused.

## Data change delta tables

```sql
SELECT id FROM FINAL TABLE (INSERT INTO orders (note) VALUES ('a'), ('b')) AS o;   -- generated keys
SELECT o.id, o.total FROM OLD TABLE (UPDATE orders SET total = 0 WHERE id < 10) AS o;  -- values before
SELECT COUNT(*) FROM OLD TABLE (DELETE FROM orders WHERE total = 0) AS gone;
SELECT * FROM NEW TABLE (MERGE INTO stock USING arrivals AS a ON stock.sku = a.sku
                         WHEN MATCHED THEN UPDATE SET qty = stock.qty + a.qty
                         WHEN NOT MATCHED THEN INSERT VALUES (a.sku, a.qty)) AS s;
SELECT a.id, c.name FROM FINAL TABLE (INSERT INTO orders (customer) VALUES (7)) AS a
       JOIN customers AS c ON c.id = a.customer;
```

`{OLD | NEW | FINAL} TABLE (data change) AS name [(columns)]` (SQL:2023
7.6) is a FROM item whose rows are every column of the rows an INSERT,
UPDATE, DELETE or MERGE changes: OLD TABLE as they were before it (UPDATE,
DELETE, MERGE), NEW TABLE as it wrote them, after defaults, identity,
generated columns and BEFORE triggers (INSERT, upserts, UPDATE, MERGE).
FINAL TABLE is NEW TABLE checked once the change is complete: if an AFTER
trigger or a referential action changed or removed one of its rows, the
statement fails with DB_STATE. A delta table may appear only in the FROM
clause of the outermost query of a SELECT statement, not in subqueries,
WITH, set operations, views, functions or other statements; a view
changed through INSTEAD OF triggers cannot be its target.

The change and the query are one statement. The change runs when the
query executes, before the query reads anything else, so other FROM items
and subqueries see the changed tables. The whole result is computed then,
in a transaction of its own in autocommit, and fetched afterwards: an
error in the query, a constraint, an assertion or FINAL TABLE's check
undoes the change. Each execution of a prepared statement changes again.
EXPLAIN shows `DATA CHANGE name [plan | OLD TABLE]` without running it.

```sql
WITH moved AS (DELETE FROM jobs WHERE state = 'done' RETURNING *)
INSERT INTO archive SELECT * FROM moved;
WITH u AS (UPDATE stock SET qty = qty - 1 WHERE sku = ? RETURNING qty) SELECT qty FROM u;
```

PostgreSQL's data-modifying WITH queries work the same way: in the WITH
list of the outermost statement (a SELECT, INSERT, UPDATE or DELETE), a
query may be an INSERT (upserts too), UPDATE or DELETE, whose RETURNING
list makes its rows (UPDATE's as it wrote them, DELETE's as they were). It
runs once when the statement runs, however many times the statement reads
it: when first read, or after the statement when nothing reads it. The
change and the statement succeed or fail together. A set operation over
such a query is refused ("active read cursors block writes"), and the
statement may see the change in the tables it reads, where PostgreSQL's
reads them as they were before.

Fix: a referential action (CASCADE, SET NULL, SET DEFAULT) that updates
referencing rows fired `AFTER UPDATE OF column` triggers whatever their
columns; it fires those that name a referencing column.

## Primary keys of any type, and upserts on any key

```sql
CREATE TABLE stock (shop INTEGER, sku TEXT, qty INTEGER, PRIMARY KEY (shop, sku));
CREATE TABLE days (day DATE CONSTRAINT days_key PRIMARY KEY, note TEXT);
CREATE TABLE moves (shop INTEGER, sku TEXT, FOREIGN KEY (shop, sku) REFERENCES stock);  -- the primary key

INSERT INTO stock VALUES (1, 'a', 5)
    ON CONFLICT (shop, sku) DO UPDATE SET qty = stock.qty + excluded.qty;
INSERT INTO accounts (email, n) VALUES ('x@y', 1)
    ON CONFLICT (email) DO UPDATE SET n = accounts.n + 1;               -- any UNIQUE constraint

ALTER TABLE log ADD CONSTRAINT log_key PRIMARY KEY (at, seq);
ALTER TABLE log DROP CONSTRAINT log_key;
```

A primary key (E141-03) may have any columns of any comparable types:
one INTEGER or BIGINT column is the table's integer key, as before, and
any other key is kept as a UNIQUE map flagged as the primary key. Its
columns are NOT NULL; `CONSTRAINT name` names either kind (default
`table_pkey`, as PostgreSQL names it). `ALTER TABLE ... ADD [CONSTRAINT
name] PRIMARY KEY (columns)` checks that the table has no primary key
and no NULLs in the columns, and makes them NOT NULL (undone with the
change); DROP CONSTRAINT removes such a key and leaves the columns NOT
NULL. A key added on one INTEGER or BIGINT column becomes the table's
integer key, as CREATE TABLE makes it: its map reads the rows by key, so
point lookups, ranges (`ADAPTIVE PRIMARY KEY RANGE`) and key order serve
the tables that pgbench and pg_restore load first and key afterwards. A
duplicate among the rows refuses it; the log keeps it as the key it is,
a rollback undoes it, and replicas follow. DROP CONSTRAINT drops an
integer key too, unless a foreign key needs it, and a rollback brings it
back whole. `REFERENCES table` without columns references the primary
key, whatever its width, and the information schema reports `PRIMARY
KEY` with the key's name.

`ON CONFLICT (columns)` names the integer key or any UNIQUE constraint
or UNIQUE index over exactly those columns, in any order; `DO UPDATE`
without a target uses the primary key. As in PostgreSQL, rows with NULL
in the target never conflict, and another key the row violates is an
error. `ON CONFLICT ON CONSTRAINT name` names the primary key
(`table_pkey` unless named) or a UNIQUE constraint; a CHECK or FOREIGN
KEY constraint there is refused (42809), an unknown name too (42704). A
target may hold expressions, `ON CONFLICT (lower(email))`, for a UNIQUE
index on one written alike (case, spacing and outer parentheses aside),
and a WHERE condition, `ON CONFLICT (k) WHERE live`, for a partial
UNIQUE index with that condition, which a target without it does not
name (42P10, as PostgreSQL refuses). A collation or operator class after
a part is read and left aside.

## Application-time periods and WITHOUT OVERLAPS

```sql
CREATE TABLE booking (
    room INTEGER, guest TEXT, arrive DATE, leave DATE,
    PERIOD FOR stay (arrive, leave),
    PRIMARY KEY (room, stay WITHOUT OVERLAPS));          -- one guest per room at a time

INSERT INTO booking VALUES (7, 'ada', DATE '2024-05-01', DATE '2024-05-04'),
                           (7, 'bob', DATE '2024-05-04', DATE '2024-05-06');  -- meets, no overlap
SELECT room FROM booking WHERE stay CONTAINS DATE '2024-05-03';
SELECT a.guest, b.guest FROM booking AS a, booking AS b
 WHERE a.stay IMMEDIATELY PRECEDES b.stay;
SELECT * FROM booking WHERE stay OVERLAPS PERIOD (DATE '2024-05-02', DATE '2024-05-05');
ALTER TABLE rates ADD CONSTRAINT one_rate UNIQUE (room, valid WITHOUT OVERLAPS);
SELECT * FROM information_schema.periods;
```

`PERIOD FOR name (start, end)` in CREATE TABLE (an application-time
period, feature T181 of SQL:2011 and later) names two columns of one type, both DATE or both
TIMESTAMP of one precision, as the half-open interval [start, end). The
columns become NOT NULL, and every row must have start < end (a "period
name must start before it ends" constraint error). A table has at most one
application-time period; its name is not a column's name. The period's
columns cannot be dropped or made nullable; other columns can.

A key with `period WITHOUT OVERLAPS` last, in `PRIMARY KEY (...)` or
`UNIQUE (...)`, in CREATE TABLE or ALTER TABLE ADD CONSTRAINT, allows
rows with equal key columns as long as their periods do not overlap. It
is checked once each statement is complete, including referential
actions and MERGE, so rows may trade periods within one statement. NULL
key columns never conflict unless the key says NULLS NOT DISTINCT. Such
a key can be referenced only by a temporal foreign key (below), cannot
be an ON CONFLICT target, and an INTEGER PRIMARY KEY with WITHOUT
OVERLAPS is a composite key, not the table's integer key.

### Temporal foreign keys

```sql
CREATE TABLE products (id INTEGER, price DECIMAL(8,2), vf DATE, vt DATE,
    PERIOD FOR valid (vf, vt),
    PRIMARY KEY (id, valid WITHOUT OVERLAPS));
CREATE TABLE offers (offer INTEGER, product INTEGER, vf DATE, vt DATE,
    PERIOD FOR valid (vf, vt),
    FOREIGN KEY (product, PERIOD valid) REFERENCES products (id, PERIOD valid));

INSERT INTO products VALUES (5, 10.00, DATE '2024-01-01', DATE '2024-07-01'),
                            (5, 12.00, DATE '2024-07-01', DATE '2025-01-01');
INSERT INTO offers VALUES (1, 5, DATE '2024-06-01', DATE '2024-09-01');   -- covered by both rows
INSERT INTO offers VALUES (2, 5, DATE '2024-12-01', DATE '2025-02-01');   -- 23503: past the product
DELETE FROM products FOR PORTION OF valid FROM DATE '2024-06-15' TO DATE '2024-06-20'
 WHERE id = 5;                                                           -- 23503: offer 1 needs it
```

`FOREIGN KEY (columns, PERIOD p) REFERENCES parent (columns, PERIOD q)`
(SQL:2011's temporal referential constraint, spelled as in PostgreSQL
18) names the table's period last on both sides; `REFERENCES parent`
alone takes the parent's primary key. The referenced columns must be a
`WITHOUT OVERLAPS` key of the parent, and both periods DATE or TIMESTAMP.
A child row with all key columns non-NULL needs parent rows with its key
whose periods, joined, cover its own period [start, end) without a gap:
one parent row, or several that meet. It is checked like any foreign
key: after each statement, or at COMMIT when the constraint is DEFERRABLE
and deferred, against the rows as the statement left them. So a parent's
DELETE, a narrowed period, a changed key, and UPDATE or DELETE ... FOR
PORTION OF on either table fail only when some child is left with a gap,
and a statement may move periods between parent rows as long as every
child stays covered. As in PostgreSQL, the actions are NO ACTION only:
ON DELETE or ON UPDATE with RESTRICT, CASCADE, SET NULL or SET DEFAULT
are refused (0A000). MATCH FULL refuses partly NULL keys; a table may
reference itself. A snapshot transaction that relied on a parent row
another transaction has since removed or given another period retries
(40001). `pg_get_constraintdef` and dumps write the PERIOD back.

Period predicates (T502) compare a period named by the table (`p` or `alias.p`) or `PERIOD (start, end)` with another period:
`OVERLAPS`, `EQUALS`, `CONTAINS`, `PRECEDES`, `SUCCEEDS`,
`IMMEDIATELY PRECEDES` and `IMMEDIATELY SUCCEEDS`. `CONTAINS` also takes
a single date or timestamp. All intervals are half-open: [a, b) PRECEDES
[c, d) when b <= c, and IMMEDIATELY PRECEDES when b = c. A NULL bound
gives UNKNOWN, and `PERIOD (start, end)` with start >= end is a range
error. A period name is not a value: it is valid only in these predicates.
An index whose first two columns are a period's start and end
(`CREATE INDEX booking_stay ON booking (arrive, leave)`) is a period
index: `CONTAINS`, `EQUALS` and `OVERLAPS` with literals or parameters,
and conditions such as `arrive <= ? AND ? < leave`, read the rows it
offers from an interval tree instead of the whole table (see
performance.md).
`information_schema.periods` lists every period with its start and end
columns.

## UPDATE and DELETE FOR PORTION OF, and correlation names

```sql
UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2025-03-01'
   SET price = 12.00
 WHERE product_no = 5;                 -- one row becomes three: before, changed, after
DELETE FROM products FOR PORTION OF valid_at FROM DATE '2021-08-01' TO DATE '2023-09-01'
 WHERE product_no = 5;
UPDATE accounts AS a SET balance = a.balance + 1
 WHERE EXISTS (SELECT 1 FROM bonus AS b WHERE b.id = a.id);
DELETE FROM log l WHERE l.at < DATE '2020-01-01' RETURNING l.id;
```

`FOR PORTION OF period FROM start TO end` after the table of an UPDATE or
DELETE (SQL:2011 T181) changes only the history between the bounds. The
rows it changes are those that meet the WHERE clause and whose period
overlaps [start, end): UPDATE narrows each to the bounds and applies SET to
it, DELETE removes it. The parts of each old period before `start` and
after `end` are inserted again as new rows with the old values, the
"leftovers". The bounds are read once, when the statement executes: they
may use parameters and functions but no columns or subqueries, and have
the period's type (a DATE also bounds a TIMESTAMP period). A NULL bound,
or `start` not before `end`, is a range error. SET cannot assign the
period's columns, and the target must be a table, not a view.

Leftovers are inserted as INSERT inserts rows: BEFORE INSERT row triggers,
generated columns, CHECK constraints, keys and foreign keys, then AFTER
INSERT row triggers; such a statement also fires INSERT statement
triggers, and UPDATE OF triggers on the period's columns. The row count,
RETURNING and delta tables report the changed rows only. Leftovers copy
every column, so a key without the period, such as an INTEGER PRIMARY KEY,
refuses them; use `PRIMARY KEY (key, period WITHOUT OVERLAPS)`.

UPDATE and DELETE take a correlation name, `UPDATE t [AS] name` and
`DELETE FROM t [AS] name` (after FOR PORTION OF), which then names the
target everywhere in the statement instead of the table's name, views and
INSTEAD OF triggers included.

## System-versioned tables

```sql
CREATE TABLE account (
    id INTEGER PRIMARY KEY, owner TEXT, balance DECIMAL(12,2),
    sys_start TIMESTAMP(6) GENERATED ALWAYS AS ROW START,
    sys_end   TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
    PERIOD FOR SYSTEM_TIME (sys_start, sys_end)
) WITH SYSTEM VERSIONING;

UPDATE account SET balance = balance - 10 WHERE id = 7;    -- the old row is kept
SELECT * FROM account;                                       -- current rows only
SELECT * FROM account FOR SYSTEM_TIME AS OF TIMESTAMP '2024-06-30 23:59:59';
SELECT id, balance, sys_start, sys_end FROM account FOR SYSTEM_TIME ALL WHERE id = 7;
SELECT * FROM account FOR SYSTEM_TIME FROM TIMESTAMP '2024-01-01 00:00:00' TO TIMESTAMP '2024-02-01 00:00:00';
SELECT now.id, now.balance - a.balance                       -- change since then
  FROM account FOR SYSTEM_TIME AS OF ? AS a JOIN account AS now ON now.id = a.id;
```

An index made on a system-versioned table (`CREATE INDEX i ON account
(owner)`) is made on its history too, as `"i$history"` on
`"account$history"` and never unique, so `FOR SYSTEM_TIME` reads and
joins find the same keys indexed in both; `DROP INDEX i` drops both, and
a dump, which leaves the history out, brings the copy back with the
index. Indexes on expressions of a versioned table are not supported.

A system-versioned table (SQL:2011 T180) keeps every version of its rows.
Its `ROW START` and `ROW END` columns, TIMESTAMPs of one precision named
by `PERIOD FOR SYSTEM_TIME`, are generated: INSERT, UPDATE, MERGE, upserts
and referential actions set a new version's start to the transaction's
time and its end to the type's highest value (`9999-12-31
23:59:59.999999`), and only DEFAULT may be written to them. The version
an UPDATE or DELETE replaces is kept with its end set to the
transaction's time, unless it began in the same transaction. The
transaction's time is the clock at its first change of a versioned row
(each statement outside a transaction is a transaction); a row that began
after it cannot be replaced ("invalid row version"). A table may also have
an application-time period, and FOR PORTION OF works on it. The named
period remains visible on a FOR SYSTEM_TIME source. Qualify it with the
table alias when more than one source has a period of that name.

Queries read current rows unless a table in FROM says `FOR SYSTEM_TIME`:
`AS OF t` (start <= t < end), `FROM t1 TO t2` (versions overlapping
[t1, t2)), `BETWEEN [ASYMMETRIC | SYMMETRIC] t1 AND t2` (up to and
including t2), or `ALL`. The bounds are dates or timestamps read once,
parameters included; a NULL bound selects nothing. Keys, foreign keys,
CHECK constraints and indexes apply to current rows.

The kept versions are in a hidden table, `name$history`, which follows the
table through RENAME and DROP and which statements may read and index
(`CREATE INDEX versions ON "account$history" (id)`, not UNIQUE) but not
change; with such an index, `FOR SYSTEM_TIME ... WHERE id = ?` reads only
that key's versions, and with one on the row end column a period reads
only the versions that end after it begins (see performance.md); names ending in `$history` are reserved, and a versioned table's
name has at most 55 bytes. A versioned table's columns cannot be added,
dropped, altered or renamed, and it cannot be truncated. CREATE TABLE ...
LIKE copies its row start and row end as plain columns.
`information_schema.periods` lists `SYSTEM_TIME`.

`db_set_clock(db, "2024-01-01 00:00:00")` fixes the UTC clock that
CURRENT_TIMESTAMP and system versioning read, for tests and for loading
history; `db_set_clock(db, NULL)` returns to the system clock.

Fixes: an upsert (`ON CONFLICT ... DO UPDATE`) did not check WITHOUT
OVERLAPS keys; DEFAULT in INSERT, UPDATE and MERGE for a NOT NULL
generated column failed with a NOT NULL error.

## Ledger tables

```sql
CREATE TABLE payments (id INTEGER PRIMARY KEY, payee TEXT, amount DECIMAL(12,2))
  WITH (ledger = on);
INSERT INTO payments VALUES (1, 'alice', 10.00), (2, 'bob', 7.50);
SELECT dsadb_ledger_digest();               -- keep this text somewhere else
-- {"time": "2026-12-19T17:35:01Z", "tables": [{"id": 1, "schema": "public",
--   "table": "payments", "rows": 2, "hash": "bdd7f254...2e19"}], "hash": "0f4b19e5...b1b3"}
UPDATE payments SET amount = 0 WHERE id = 1;   -- 42809: a ledger table takes inserts only
SELECT dsadb_ledger_verify(?);              -- the digest: 2 rows verified, or XX001
SELECT * FROM dsadb_ledger;                 -- ledger_id, schemaname, relname, rows, hash
```

An append-only ledger table only ever gains rows, and whoever holds a
digest of it can check that the rows the digest counted are all still
there, unchanged and in their order: SQL Server's append-only ledger
tables. An [updatable ledger table](#updatable-ledger-tables) takes
updates and deletes too and keeps every version its rows had.
`WITH (ledger = on)` makes one, and `ALTER TABLE t SET (ledger = on)`
turns a table into one, its rows so far the first. A ledger table stays
one (`ledger = off` and `RESET (ledger)` are refused) and is never
temporary. UPDATE, DELETE, TRUNCATE, `ON CONFLICT ... DO UPDATE`,
`SET DATA TYPE`, DROP COLUMN, ADD COLUMN with a default, NOT NULL or a
generation clause, and routines or triggers holding one fail with 42809
as they are prepared; a change that reaches a row some other way (a
MERGE, a foreign key's CASCADE or SET NULL) fails its statement as it
ends. Inserts of every kind, ADD COLUMN of a nullable column, renames,
indexes, constraints that hold and grants are fine. A transaction that
inserts into a ledger table keeps the database until it ends, the other
sessions waiting, so the rows' ROW_ID order is the order they were
committed in.

A table's hash is SHA-256 over `dsadb ledger 1` and a newline, then,
for each row in ROW_ID order, the size of its encoding in four
big-endian bytes and the encoding: each visible column's cell as a
snapshot stores it (a presence byte, then the value), up to the last
one that is not NULL, so that a column added later leaves the rows
before it as they hashed. `dsadb_ledger_digest()` returns as JSON each
ledger table the session may read: its number (`id`, which follows
renames), schema, name, rows and hash, and a hash of them all. Keep it
where whoever could change the database cannot: another system, a
write-once store, a timestamping service. `dsadb_ledger_verify(digest)`
computes each table's hash over as many rows as the digest counted, so
rows added since do not matter, and returns the rows verified. A row
changed, removed, moved or put between others, a table dropped (its
number stays taken) and a digest edited fail with XX001 naming the
table. Both wait for the transaction's own ledger rows to commit
(25001), and a table the session may not read fails verification with
42501. Dumps write the table with `WITH (ledger = on, ledger_id = n)`
and its rows in ROW_ID order, so a restored copy verifies against the
same digests.

A digest vouches for what it counted: rows added after the latest one
wait for the next, and someone able to rewrite both the database and
every copy of its digests can rewrite its history. A paged reader does
not read ledgers (0A000). Hashing takes about half a microsecond per
row. `tests/ledger.py` checks the hashes against a model of random
tables and inserts, and the verdicts against tampered copies, edited
digests, reopened files, restored dumps and concurrent sessions.

### Updatable ledger tables

```sql
CREATE TABLE accounts (id INTEGER PRIMARY KEY, owner TEXT, balance DECIMAL(12,2))
  WITH (ledger = updatable);
INSERT INTO accounts VALUES (1, 'alice', 10.00);
UPDATE accounts SET balance = 5.00 WHERE id = 1;
SELECT ledger_operation, id, balance FROM accounts_ledger;
-- INSERT 1 10.00 / DELETE 1 10.00 / INSERT 1 5.00
```

An updatable ledger table takes UPDATE, DELETE, MERGE and upserts too,
and keeps every version its rows had in its history: an append-only
ledger table named after it (`accounts_ledger`, in its schema) of
`ledger_operation` (`INSERT` or `DELETE`), `ledger_transaction` (the
transaction's number, as `txid_current()` gives it) and its columns.
As each statement ends, what it did goes there: for each row it
changed, in ROW_ID order, a DELETE of the version the row had before
the statement and an INSERT of the one it has after (an update is both;
a row it put and took away again, or left as it was, adds nothing).
Work rolled back leaves nothing there either. `ALTER TABLE t SET
(ledger = updatable)` makes an ordinary table one, its rows the
history's first INSERTs; a table stays the kind of ledger it is.

The history is hashed as an append-only table is and stands for its
table in digests and in `dsadb_ledger` (its rows and its hash).
Verifying also replays the whole history, each INSERT adding a version
and each DELETE taking one of those away, which must leave the table's
rows exactly: a row changed, removed or added other than through the
table fails with XX001, as an edited history does. Verifying holds
about 50 bytes in memory for each of the table's rows. TRUNCATE, DROP
COLUMN, SET DATA TYPE and an ADD COLUMN that fills the rows are refused
(42809); a nullable ADD COLUMN and RENAME COLUMN reach the history too.
Only its table writes a history (42809), which cannot be dropped while
its table exists (2BP01); dropping the table leaves the history a ledger
table of its own. A dump writes the table as an ordinary one and, after
the rows of both, `ALTER TABLE t SET (ledger = updatable, ledger_history
= h, ledger_id = n)`, which links them only when the history replays to
the rows (42809 otherwise). `tests/ledger.py` runs random histories of
inserts, updates, deletes, upserts, MERGEs, rollbacks and savepoints
against a model of both tables, and verifies every digest it took
against tampered copies, reopened files and restored dumps.

## Write times and TTLs

```sql
CREATE TABLE sessions (id UUID PRIMARY KEY, data TEXT)
  WITH (write_times = on, default_time_to_live = 86400);
ALTER TABLE sessions SET (default_time_to_live = 3600);
ALTER TABLE sessions RESET (default_time_to_live);
SELECT id, ".ttl" IS NOT NULL AS expiring FROM sessions;   -- a system column, by name
```

`write_times = on` gives a table the two hidden system columns CQL
keeps each cell's write time and TTL in, `.cql` and `.ttl` (see
[CQL's write times and TTLs](cql.md#write-times-and-ttls)). Every table
CQL creates has them; only `CREATE TABLE` takes the option, and a
default TTL needs it. `SELECT *`, `INSERT` without a column list and
`information_schema` leave the system columns out, but any statement
may name them, as dumps do to keep the times. SQL statements see the
stored values, expired ones included; `VACUUM` deletes the rows whose
cells have all expired, makes the other expired cells NULL, and forgets
their times. `SHOW CREATE TABLE` and dumps write the table with
`WITH (write_times = on, default_time_to_live = n)`. A temporary,
partitioned or foreign table keeps no write times.

## DROP ... RESTRICT and CASCADE, DEFAULT in MERGE

```sql
DROP TABLE orders RESTRICT;      -- refused while a view, trigger, assertion or foreign key needs it
DROP TABLE orders CASCADE;       -- drops those views, triggers and assertions, and the foreign keys
DROP VIEW recent CASCADE;
MERGE INTO stock USING arrivals AS a ON stock.sku = a.sku
 WHEN MATCHED THEN UPDATE SET qty = stock.qty + a.qty, updated = DEFAULT
 WHEN NOT MATCHED THEN INSERT VALUES (DEFAULT, a.sku, a.qty, DEFAULT);
```

`DROP TABLE` and `DROP VIEW` take a drop behavior. A view needs a dropped
table or view when it mentions it and no longer compiles; a trigger of
another table, when its statements mention it and no longer compile; a
trigger of a dropped table or view goes with it; an assertion, when it
mentions it; a foreign key of another table, when it references it.
RESTRICT refuses the drop while any needs it; CASCADE drops the views,
triggers and assertions in turn, and the foreign keys, in one statement
that a failure undoes. Without a behavior, DROP keeps its earlier rules:
foreign keys and assertions refuse it, views and triggers are left to
fail when used. Functions, domains, sequences, triggers and assertions
take RESTRICT only.

MERGE's `UPDATE SET` and `INSERT VALUES` take `DEFAULT`: the column's
default, the next identity value, or the generated value; generated and
GENERATED ALWAYS identity columns take only DEFAULT, as in INSERT and
UPDATE.

An INSERT or MERGE `INSERT` without a column list may give fewer values
than the table has columns, as in PostgreSQL: they go to the first
columns, and the rest take their defaults (`INSERT INTO line VALUES (2)`).
More values than columns are refused.

## Extended CASE, row values, hypothetical set functions and more syntax

```sql
SELECT CASE score WHEN < 50 THEN 'low' WHEN BETWEEN 50 AND 79 THEN 'mid'
                  WHEN 80, 90, 100 THEN 'round' WHEN IS NULL THEN 'none' ELSE 'high' END
FROM results;                                   -- F262, F263
SELECT * FROM t WHERE (a, b) < (SELECT x, y FROM u WHERE u.id = t.id) OR (a, b) IS NULL;
UPDATE t SET (a, b) = (SELECT x, y FROM u WHERE u.id = t.id), c = 0;   -- T641
SELECT RANK(70) WITHIN GROUP (ORDER BY score DESC),
       CUME_DIST(70) WITHIN GROUP (ORDER BY score) FROM results;      -- T612
CREATE RECURSIVE VIEW reach (src, dst) AS
    SELECT a, b FROM edge UNION SELECT r.src, e.b FROM reach r JOIN edge e ON r.dst = e.a;
SELECT j.k, l.x, r.y FROM l FULL JOIN r USING (k) AS j;               -- F404
SELECT NTH_VALUE(v, 2) FROM LAST IGNORE NULLS OVER (ORDER BY id) FROM w;
SELECT SUBSTRING('foobar' SIMILAR '%#"o_b#"%' ESCAPE '#');            -- 'oob', T581
SELECT CHAR_LENGTH(s USING OCTETS), POSITION('é' IN s USING CHARACTERS) FROM t;
SELECT /* comments /* nest */ */ UNKNOWN IS NULL, CURRENT_TIMESTAMP(0), SINH(1);
SELECT U&"t\00e4ble".id FROM U&"t\00e4ble";
SELECT t.id FROM NEW TABLE (INSERT INTO t VALUES (9, 1, 2, 'x'));
```

- A simple CASE's WHEN operand can be a predicate missing its first
  operand, the CASE operand: a comparison (also with ANY, SOME or ALL), [NOT]
  BETWEEN, [NOT] IN (list or query), [NOT] LIKE, SIMILAR TO, IS [NOT] NULL,
  IS [NOT] DISTINCT FROM, IS TRUE and the rest; and a WHEN can list several
  operands, any of which selects it. The operand is evaluated once
  (`OP_EXTENDED_CASE`; its WHEN predicates read it as `OP_CASE_VALUE`).
  Plain simple CASEs keep their equality-only form.
- Row values: `(a, b) IS [NOT] NULL` (every field, or none, is NULL);
  `(a, b) op (row subquery)` for =, <>, <, <=, >, >= and IS [NOT] DISTINCT
  FROM, where no row reads as a row of NULLs and two rows are an error;
  `(a, b) = ANY | SOME (query)` and `<> ALL (query)`, which are IN and NOT IN.
- Multiple column assignment in UPDATE, MERGE and ON CONFLICT DO UPDATE:
  `SET (a, b) = (x, y)`, `= ROW (x, DEFAULT)` or `= (row subquery)`. A row
  subquery is read once per assigned column, its copies binding the first
  copy's parameters, so a query whose rows do not change gives each column
  its field of the same row. Subqueries stay unsupported in ON CONFLICT.
- Hypothetical set functions RANK, DENSE_RANK, PERCENT_RANK and CUME_DIST
  (args) WITHIN GROUP (ORDER BY keys) [FILTER (WHERE ...)]: the rank a row of
  the arguments would have among the group's rows, sorted with them like
  the ordered aggregates (spilling when needed). An empty group ranks the
  row first. The arguments are one value per group: they cannot read the
  group's rows.
- CREATE [OR REPLACE] RECURSIVE VIEW v (columns) AS query, kept as `WITH
  RECURSIVE v (columns) AS (query) SELECT columns FROM v`.
- `JOIN ... USING (k, ...) AS name`: `name.k` is the join column (the
  coalesced value in RIGHT and FULL joins) and `name.*` lists them.
- NTH_VALUE (x, n) FROM LAST counts from the end of the frame, with IGNORE
  NULLS and EXCLUDE too.
- SUBSTRING (text SIMILAR pattern ESCAPE e): two escape-quote separators
  split the pattern into R1, R2 and R3; when the text matches R1 R2 R3 the
  result is the part matching R2 after the shortest prefix matching R1 and
  before the shortest suffix matching R3, else NULL. SIMILAR TO
  compiles a pattern once for many runs.
- `USING CHARACTERS | OCTETS` in CHAR_LENGTH, CHARACTER_LENGTH, POSITION,
  SUBSTRING and OVERLAY. OCTETS counts bytes and refuses to cut a UTF-8
  character in two.
- Bracketed comments nest (`/* a /* b */ c */`), in the library and the
  CLI's statement splitter; `UNKNOWN` is the null BOOLEAN literal, also as
  a column default; `U&"..." [UESCAPE 'c']` identifiers; SINH, COSH and
  TANH; CURRENT_TIME (p), CURRENT_TIMESTAMP (p), LOCALTIME (p) and
  LOCALTIMESTAMP (p) round to p fractional digits like a cast.
- A data change delta table without a correlation name is named by the
  table it changes.
- The Python module prepares a cached statement again when a schema
  change made it stale (a dropped and recreated table, a replaced view, a
  new column) instead of raising.

## SQLSTATE codes and hash grouping within the sort budget

```python
try:
    db.execute("INSERT INTO t VALUES (1, 'dup')")
except dsadb.Error as e:
    e.status, e.sqlstate                 # ('CONSTRAINT', '23505')
```

```c
if (db_execute(stmt) != DB_OK) puts(db_last_error(db)->sqlstate);   /* "22012" ... */
```

Every failure reports an SQLSTATE (SQL:2023 24.1): `db_error_t` has a
`sqlstate` field ("00000" after a success), `db_status_sqlstate` gives a
status's class, the Python module's `dsadb.Error` has `sqlstate`, and the
CLI prints the code after the status name (`RANGE 22012 at byte 8:
division by zero`). Standard subclasses are used where the standard has
one: cardinality 21000, string truncation 22001, numeric range 22003,
datetime format and overflow 22007 and 22008, division by zero 22012, cast
22018, regular expressions 2201B, read-only transaction 25006, savepoints
3B001, WITH CHECK OPTION 44000, among others. Integrity and catalog
failures use the implementation-defined subclasses PostgreSQL made
familiar: 23502 NOT NULL, 23503 foreign key, 23505 unique, 23514 check,
23P01 overlapping periods, 42601 syntax, 42P01 unknown table, 42703 unknown
column, 42803 grouping, 2BP01 dependent objects. A trigger's `SIGNAL
SQLSTATE 'xxxxx'` reports its own code, and so does DB2's
`RAISE_ERROR('xxxxx', message)` where it is evaluated: it has no value of
its own, so it belongs in a CASE branch (`CASE WHEN v < 0 THEN
RAISE_ERROR('70001', 'negative') ELSE v END`); the code must be five
digits or capital letters, not of class 00 (428B3 otherwise). The
module's own failures report 07001 (parameter count) and 08003 (closed
connection).

### Integrity errors

```python
try:
    db.execute("INSERT INTO t VALUES (1, 'dup')")
except dsadb.Error as e:
    str(e)            # duplicate key value violates unique constraint "t_pkey"
    e.detail          # Key (id)=(1) already exists.
    e.constraint, e.table, e.schema    # ('t_pkey', 't', 'public')
    e.column          # None: a NOT NULL error's column
```

Integrity errors are worded as PostgreSQL 17 words them, and they carry
the fields its drivers read beside the message:

| SQLSTATE | Message | Detail |
|---|---|---|
| 23505 | `duplicate key value violates unique constraint "k"` | `Key (a, b)=(1, x) already exists.` |
| 23505 | `could not create unique index "k"` | `Key (a)=(1) is duplicated.` |
| 23502 | `null value in column "c" of relation "t" violates not-null constraint` | `Failing row contains (1, null).` |
| 23514 | `new row for relation "t" violates check constraint "k"` | `Failing row contains (...).` |
| 23503 | `insert or update on table "c" violates foreign key constraint "k"` | `Key (p)=(9) is not present in table "p".` |
| 23503 | `update or delete on table "p" violates foreign key constraint "k" on table "c"` | `Key (id)=(1) is still referenced from table "c".` |

ALTER TABLE's checks of existing rows say `check constraint "k" of
relation "t" is violated by some row` and `column "c" of relation "t"
contains null values`, without a detail.

The fields are the constraint's name, the table and its schema, and the
column of a NOT NULL error. `db_last_error_field(db, field)` returns one
of them for the last error: `'n'` the constraint, `'t'` the table, `'s'`
the schema, `'c'` the column, `'D'` the detail; NULL where the error has
none. The fields are kept in `db_error_t`'s message buffer, after the
message's NUL, so a very long message or detail may leave no room for
the ones after it. `dsadb.Error` has them as `detail`, `constraint`,
`table`, `schema` and `column` (None when absent). The server sends
them in its ErrorResponse (`D`, `n`, `t`, `s`, `c`), where psycopg's
`diag`, pgx's `PgError` and node-postgres' error read them. The CLI
prints the detail on a second line, as psql does (`DETAIL:  Key
(id)=(1) already exists.`).

NOT NULL is checked on the whole row, after its BEFORE triggers and
generated columns, as PostgreSQL checks it: a BEFORE trigger may fill a
column the statement leaves NULL or omits, and a trigger that sets one
to NULL fails the row. An INSERT that omits a NOT NULL column without a
default fails on its rows, so an `INSERT ... SELECT` that finds no rows
succeeds. MERGE's INSERT still refuses such an omission when it is
planned. The detail lists the row's visible columns, cut short when it
would not fit.

GROUP BY does not sort every input row under the sort memory target.
Groups enter a hash map while it fits the target; once it is full, rows
of groups it lacks go to the group sort, which spills, and those
groups fold after the map's groups (hybrid hash aggregation). Grouping
with few groups costs one pass over the input. A sorted DISTINCT
first drops the repeats it finds in a bounded set and, when the set held
every row and there is no ORDER BY, skips the sort. The default sort
target is still an eighth of the memory limit but is capped at 64 MiB
instead of 1 MiB. Measured through Python on 10,000 rows against SQLite
in memory: GROUP BY over 100 groups 1.3 ms (SQLite 1.8 ms), over 50 TEXT
keys 1.3 ms (2.9), over 5,000 groups 4.4 ms (4.5), DISTINCT over 100
values 0.77 ms (0.80); before, the same GROUP BYs took 5 to 10 ms while
their sorts spilled.

## Temporary tables, column type changes, and faster paged probes

```sql
CREATE GLOBAL TEMPORARY TABLE work (id INTEGER PRIMARY KEY, v TEXT);   -- emptied at COMMIT
CREATE TEMP TABLE scratch (k INTEGER) ON COMMIT PRESERVE ROWS;         -- kept until dropped
DECLARE LOCAL TEMPORARY TABLE MODULE.batch (id INTEGER) ON COMMIT DELETE ROWS;
ALTER TABLE orders ALTER COLUMN qty SET DATA TYPE BIGINT;              -- values converted
ALTER TABLE orders ALTER COLUMN total DROP EXPRESSION;                 -- generated -> ordinary
ALTER TABLE orders DROP COLUMN note CASCADE;                           -- with what uses it
CREATE TABLE t (a INTEGER, CONSTRAINT soft CHECK (a > 0) NOT ENFORCED);
SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY;
CREATE TABLE names (n NATIONAL CHARACTER VARYING(40) CHARACTER SET UTF8, body CLOB(10M));
```

Temporary tables (SQL:2023 11.3, 14.16): `CREATE GLOBAL TEMPORARY`,
`CREATE LOCAL TEMPORARY`, `CREATE TEMP[ORARY]` and `DECLARE LOCAL
TEMPORARY TABLE [MODULE.]name`. They live in the connection and are never
written: snapshots, the live log and checkpoints leave them out, so a
reopened database does not have them, and changes to them commit without
a log record. `ON COMMIT DELETE ROWS` (the default for GLOBAL and LOCAL,
as in the standard) empties the table at every COMMIT, autocommit
statements included; `ON COMMIT PRESERVE ROWS` (the default for TEMP)
keeps the rows. Rollback, savepoints, constraints, indexes, identity
columns and upserts work as for any table. Views, triggers and assertions
cannot read a temporary table, a trigger cannot be defined on one, and a
foreign key cannot join a temporary and a permanent table.
`information_schema.tables` reports `GLOBAL TEMPORARY` or `LOCAL
TEMPORARY`.

Changing columns: `ALTER COLUMN c SET DATA TYPE t` (or `TYPE t`) converts
every stored value and the default as an assignment would, CASTing first
between kinds of type: a string too long for a new VARCHAR, or a number
out of range, fails the statement and leaves the table as it was; CHECK
constraints and generated columns are recompiled for the new type and
must still hold. A column that keys a primary key, UNIQUE constraint,
index or foreign key, an identity column, a generated column and a period
column keep their types. `ALTER COLUMN c DROP EXPRESSION [IF EXISTS]`
turns a generated column into an ordinary one that keeps its values. `DROP
COLUMN c`, as PostgreSQL's, drops with the column the table's own CHECK
constraints that read it, its primary key, UNIQUE and EXCLUDE
constraints and indexes that hold it, and its foreign keys on it. `DROP
COLUMN c RESTRICT` (the default) refuses (2BP01) a column that something
else needs: another table's foreign key, a view or trigger (a view's `*`
counts every column it had when created) or a generated column; `DROP
COLUMN c CASCADE` drops those too. A column that an index on an
expression reads cannot be dropped. All three are journaled: ROLLBACK
undoes them, and the live log replays them. A transaction may drop
constraints and indexes of a table before changing its columns.

`CHECK (...) NOT ENFORCED` keeps a condition in the catalog (and in
`information_schema.check_constraints`) without evaluating it;
`information_schema.table_constraints.enforced` says which.
`information_schema.columns` has `is_identity`, `identity_generation`,
`is_generated` and `generation_expression`. `SET SESSION CHARACTERISTICS
AS TRANSACTION READ ONLY | READ WRITE` sets the access mode of later
transactions, autocommit statements included (an explicit mode on BEGIN
or SET TRANSACTION still wins). Character types accept the standard's
other spellings: `NCHAR`, `NATIONAL CHAR[ACTER] [VARYING]`, `NVARCHAR`,
`CHAR VARYING`, `CLOB`, `NCLOB`, `CHAR[ACTER] LARGE OBJECT [(n K|M|G)]`,
a `CHARACTERS` length unit, and `CHARACTER SET` with a Unicode set
(strings are UTF-8; other sets are refused). Assigning a string with
excess trailing spaces to a VARCHAR cuts the spaces, as the
standard's store assignment does for CHAR and VARCHAR alike, instead of
failing.

The paged snapshot reader does not decode a block per probe. Joins
probe the right table's primary key through the decoded block cache (a
binary search in sorted blocks), `IN` lists visit only the blocks and the
rows of their keys, a correlated subquery over a paged table builds its
automatic index from a copy of the needed columns, and ORDER BY the key
with a row limit stops at the first block past the limit. On 10,000 rows
(complete benchmark, medians): a 10-key IN list 800 → 14 µs, a primary
key join 43 → 1 µs per probe, a three-way join 26 → 0.4 ms, a self join
10.5 → 0.3 ms, NOT EXISTS 1.6 s → 15 ms, EXISTS 9.4 → 4 ms; a keyset page
reads one block.

## Binary strings and dynamic SQL

```sql
CREATE TABLE files (name VARCHAR(100) PRIMARY KEY, digest BINARY(32), body BLOB);
INSERT INTO files VALUES ('a.txt', X'9F86D081 884C7D65', X'48656C6C6F');
SELECT name, OCTET_LENGTH(body), SUBSTRING(body FROM 1 FOR 2), ENCODE(digest, 'base64') FROM files;
SELECT * FROM files WHERE body = DECODE('SGVsbG8=', 'base64');

PREPARE by_name FROM 'SELECT body FROM files WHERE name = ?';
EXECUTE by_name USING 'a.txt';
EXECUTE IMMEDIATE 'CREATE INDEX files_digest ON files (digest)';
DEALLOCATE PREPARE by_name;
```

Binary strings (SQL:2023 4.3, 6.31): `BINARY(n)` (padded with X'00'),
`BINARY VARYING(n)` or `VARBINARY(n)`, and `BINARY LARGE OBJECT` or `BLOB`
(with an optional `(n K|M|G)` length) or `BYTEA`, all one new type,
`DB_BINARY`. Literals are `X'...'` (hex digit pairs, spaces allowed,
continued across lines like strings). Binary strings compare octet by
octet (a prefix sorts first) and work as keys, UNIQUE constraints,
indexes, join keys, GROUP BY and DISTINCT keys, in sorts that spill, in
snapshots, the live log and the paged reader. Operations: `||` and
`CONCAT`, `OCTET_LENGTH` (also `CHAR_LENGTH` and `BIT_LENGTH`),
`SUBSTRING`, `LEFT`, `RIGHT`, `POSITION`, `OVERLAY`, `TRIM` (X'00' by
default, or one octet) and `LTRIM`/`RTRIM`/`BTRIM` with a set of octets,
`HEX`, `ENCODE(b, 'hex' | 'base64')` and `DECODE(text, 'hex' |
'base64')`, comparisons, IN, BETWEEN, CASE, COALESCE, NULLIF, MIN, MAX,
COUNT. `CAST` converts between binary types (a cast cuts to the length)
and between binary strings and text as UTF-8; storing a longer value in a
column fails unless only X'00' octets are cut. A binary string never
compares with or combines with text: that is a TYPE error, as in the
standard. The C API has `db_bind_blob` and `DB_BINARY` vectors of raw
octets; the Python module binds `bytes`, `bytearray` and `memoryview` as
binary strings and returns `bytes` (it bound `bytes` as text before); the
CLI prints binary values as `X'...'`; information_schema reports `binary`,
`binary varying` and `binary large object`.

A quoted string beside a binary string reads as PostgreSQL's bytea input
does: in INSERT and UPDATE, a column's DEFAULT, comparisons and IN
lists, as `pg_dump --inserts` writes bytea. So do `'...'::bytea` and
`CAST(text AS BYTEA)`.
- `'\x0041ff'` is hexadecimal pairs, with spaces allowed between them.
- Otherwise the text's bytes count, with `\\` for a backslash and `\ooo`
  for an octet in octal.
- PostgreSQL's errors apply: an odd number of digits or a bad digit is
  22023, and any other backslash is 22P02.
- `CAST(text AS BLOB)` and `VARBINARY` keep the text's own bytes, as
  MySQL does.

Dynamic SQL at the SQL level (20.6 to 20.10): `PREPARE name FROM 'text'`
(or `PREPARE name [(types)] AS statement`) checks a statement and names
it for the connection, replacing a statement of that name; `EXECUTE name
[USING values]` runs it with the values bound to its parameters in order
(without USING, the parameters are left for the caller to bind); `EXECUTE
IMMEDIATE 'text'` runs a statement without parameters; `DEALLOCATE
[PREPARE] name | ALL`. An EXECUTE returns the named statement's rows. Names
are session state: transactions do not undo them, and an EXECUTE prepared
before a later PREPARE or DEALLOCATE prepares again (the Python module
does that by itself). Statements may EXECUTE others up to eight deep.

## Time zones

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, at TIMESTAMP WITH TIME ZONE DEFAULT CURRENT_TIMESTAMP,
                     opens TIME WITH TIME ZONE);
INSERT INTO events (id, at) VALUES (1, TIMESTAMP '2026-03-01 09:15:00-03:30');
SELECT at AT TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE, at AT TIME ZONE 'UTC',
       EXTRACT(HOUR FROM at), EXTRACT(TIMEZONE_HOUR FROM at) FROM events;
SET TIME ZONE INTERVAL '+01:00' HOUR TO MINUTE;
SELECT CAST(at AS TIMESTAMP), at AT LOCAL FROM events;   -- in the session's zone
```

`TIME WITH TIME ZONE` and `TIMESTAMP WITH TIME ZONE` (also `TIMETZ` and
`TIMESTAMPTZ`, with a fractional precision) hold a UTC instant and a
displacement in whole minutes, -14:00 to +14:00; they show the local time
of their own zone followed by the displacement, `2026-03-01
09:15:00-03:30`. A `TIME` or `TIMESTAMP` literal or a bound value that ends
in a displacement (`+02:00`, `-0530`, `+02`, `Z`) is WITH TIME ZONE; one
without a displacement read into such a column takes the session's zone.
Comparisons, keys, GROUP BY, DISTINCT and ORDER BY go by the instant, so
`12:00+02:00` equals `10:00Z`. `x AT TIME ZONE z` shows the same instant
in zone z (an `INTERVAL HOUR TO MINUTE`, or text such as `'+05:30'`,
`'UTC'`, `'Z'`), `x AT LOCAL` in the session's zone; a datetime without a
zone is first read in the session's zone. `SET TIME ZONE LOCAL | interval |
'+HH:MM'` sets the session's displacement (LOCAL is UTC here); CAST to and
from types without a zone, storing into such columns and
`CURRENT_TIMESTAMP` defaults of zoned columns go through it, and
`CURRENT_TIMESTAMP`, `LOCALTIMESTAMP` and their kin give the session's
local time (unchanged with the default UTC). EXTRACT reads the local
fields, `TIMEZONE_HOUR` and `TIMEZONE_MINUTE` the displacement and EPOCH
the instant; adding an interval keeps the zone and subtracting two zoned
values gives the exact interval. A `DATE`, `TIMESTAMP` or `TIME` beside a
value WITH TIME ZONE (compared or subtracted, or in CASE, COALESCE,
NULLIF, GREATEST, LEAST, IN, BETWEEN, a UNION or VALUES column, or
GENERATE_SERIES) is read in the session's zone and the result is WITH TIME
ZONE, as PostgreSQL resolves them. `CURRENT_TIMESTAMP`, `now()` and
`CURRENT_TIME` are WITH TIME ZONE, in the session's zone (6.32);
`LOCALTIMESTAMP` and `LOCALTIME` are its local time without one. Text read
as a `TIMESTAMP` or `TIME` drops a trailing displacement or zone name, as
PostgreSQL does (`CAST('2026-01-01 10:00:00+02' AS TIMESTAMP)` is 10:00);
an unknown area/location name is an error (22023). Oracle's, MySQL's and
SQL Server's date functions (ADD_MONTHS, LAST_DAY, MONTHS_BETWEEN,
DATEDIFF, DATEADD, TIMESTAMPADD, TIMESTAMPDIFF) and period predicates read
a zoned value as the session's local datetime. Zones may also be named
(`'Europe/Rome'`, from the tz database: see [Named time
zones](#named-time-zones)). The C API's `db_bind_time` and
`db_bind_timestamp` take a trailing displacement, and the Python module
binds aware `datetime` and `time` values with their offsets.

## Cursors

```sql
DECLARE recent SCROLL CURSOR WITH HOLD FOR
    SELECT id, total FROM orders WHERE total > 100 ORDER BY id FOR UPDATE;
OPEN recent;
FETCH NEXT FROM recent;           -- one row
FETCH FORWARD 10 FROM recent;     -- up to ten rows; FETCH ALL, BACKWARD n, PRIOR, FIRST, LAST
FETCH ABSOLUTE -1 FROM recent;    -- RELATIVE n too; MOVE takes the same orientations
UPDATE orders SET total = total * 0.9 WHERE CURRENT OF recent;
CLOSE recent;
```

Cursors (SQL:2023 14.1 to 14.6 and 14.11) are session objects. `DECLARE
name [INSENSITIVE] [[NO] SCROLL] CURSOR [WITH HOLD] FOR query [FOR READ
ONLY | FOR UPDATE [OF columns]]` checks and names a query; `OPEN` runs it
and keeps its rows (cursors are insensitive: later changes do not show);
`FETCH [orientation] [FROM] name` returns the rows the orientation selects
as a result set and moves the cursor, following the standard's positions
(before the first row, on a row, after the last); `MOVE` moves without
returning rows; `CLOSE name | ALL`. Without SCROLL only NEXT and forward
counts are allowed. COMMIT closes cursors without HOLD and ROLLBACK closes
every cursor; outside an explicit transaction cursors stay open until
closed. A cursor over one table's rows (no joins, grouping or DISTINCT) is
updatable: `UPDATE ... WHERE CURRENT OF` and `DELETE ... WHERE CURRENT OF`
change the base row the cursor is on; `FOR UPDATE` makes OPEN insist on
it. Failures carry the standard's SQLSTATEs (34000 unknown cursor, 24000
invalid cursor state, 42P03 duplicate). A FETCH is an ordinary prepared
query over the cursor's rows (kept in a hidden local temporary table), so
it can be prepared once and executed repeatedly; each execution moves on.

## Session statements

`SET TRANSACTION` outside a transaction sets the mode of the next
transaction, as the standard says (17.2): the next `BEGIN`, or the next
autocommit statement, which is a transaction of its own; inside a
transaction it changes that transaction, as before. `SET SESSION
AUTHORIZATION 'name'` and `SET ROLE name | NONE` set what `CURRENT_USER`,
`SESSION_USER` and `CURRENT_ROLE` report, and so whose privileges a
statement has (see Roles and privileges). `DECLARE c CURSOR FOR stmt` declares a dynamic cursor over a
statement named by `PREPARE`. A `READ ONLY` transaction may still change
temporary tables, as the standard allows, so cursors open in one.

```sql
SET app.tenant = '42';                       -- or set_config('app.tenant', '42', false)
CREATE POLICY mine ON docs USING (tenant = current_setting('app.tenant')::INTEGER);
BEGIN; SET LOCAL app.user = 'ann'; ... COMMIT; -- back to what it was
SHOW app.tenant;  RESET app.tenant;
```

A setting whose name has a dot (`app.tenant`, `request.jwt.claims`) is
PostgreSQL's custom setting: `SET [SESSION | LOCAL] name {= | TO} value
| DEFAULT`, `set_config(name, value, is_local)`, `RESET name`, `RESET
ALL`, `SHOW name` and `current_setting(name [, missing_ok])` keep and
read its text for the session, as row-level security policies of
multi-tenant schemas read it. Names are case-insensitive. Inside a
transaction a ROLLBACK undoes a SET, and `SET LOCAL` (or `is_local`)
lasts until the transaction ends; outside one, `SET LOCAL` does nothing.
A setting once made stays, empty after RESET or a ROLLBACK; one never
made is an error for `current_setting` unless `missing_ok`. Each session
of a server keeps its own.

## Schemas

```sql
CREATE SCHEMA shop AUTHORIZATION ann
  CREATE TABLE item (id INTEGER PRIMARY KEY, price INTEGER CHECK (price > 0))
  CREATE TABLE sale (item_id INTEGER REFERENCES item, n INTEGER)
  CREATE VIEW revenue AS SELECT SUM(price * n) AS total FROM item JOIN sale ON item.id = item_id;
INSERT INTO shop.item VALUES (1, 5);
SELECT shop.item.price, dsadb.shop.item.id FROM shop.item;
SET SCHEMA shop;                 -- unqualified names now look in shop first
SELECT total FROM revenue;
SELECT * FROM public.t;          -- and public names stay reachable
DROP SCHEMA shop CASCADE;        -- RESTRICT (the default) refuses a non-empty schema
```

Tables, views, sequences, functions, domains, triggers and assertions
live in schemas (SQL:2023 4.20, 11.1, 11.2, 19.6): `CREATE SCHEMA [IF NOT
EXISTS] name [AUTHORIZATION user] [DEFAULT CHARACTER SET UTF8]` with
schema elements that run in the new schema in one transaction with it,
`DROP SCHEMA name [RESTRICT | CASCADE]`, `SET SCHEMA 'name' | name` and
`CURRENT_SCHEMA`. Names may be written `[dsadb.][schema.]name` anywhere
a table, view, sequence, function, domain, trigger or assertion is named,
and columns as `[dsadb.][schema.]table.column`; `public` is the default
schema and `MODULE` names declared local temporary tables. An
unqualified name means the default schema's object if it has one, else
public's. A stored definition (a view's query, a function's body, a
trigger, an assertion, a domain) reads its unqualified names in its own
schema first, from its creation on, whatever the session's default
schema is when it is used. `DROP SCHEMA ... CASCADE` drops every object
of the schema as `DROP ... CASCADE` would, including what depends on them
in other schemas, all or nothing. `information_schema.schemata` lists
the schemas, and every `information_schema` view reports each object's
schema. A schema-qualified name has at most 63 bytes in all, and new
names cannot contain `.`. Prepared statements are prepared again when
SET SCHEMA or a new schema object may change what their names find.

## Arrays and multisets

```sql
CREATE TABLE post (id INTEGER PRIMARY KEY, tags VARCHAR(20) ARRAY[8], votes INTEGER MULTISET);
INSERT INTO post VALUES (1, ARRAY['sql', 'c89'], MULTISET[5, 3, 5]);
UPDATE post SET tags[3] = 'dsa' WHERE id = 1;            -- extends the array, up to 8
SELECT tags[1], CARDINALITY(tags), 5 MEMBER OF votes, SET(votes) FROM post;
SELECT p.id, t.tag, t.n FROM post AS p, UNNEST(p.tags) WITH ORDINALITY AS t(tag, n);
SELECT ARRAY_AGG(id ORDER BY id), COLLECT(id), FUSION(votes) FROM post;
SELECT votes MULTISET UNION ALL MULTISET[1] FROM post WHERE MULTISET[5] SUBMULTISET OF votes;
```

Arrays and multisets of any predefined type are column, domain,
parameter, function and result types (SQL:2023 4.10): `type ARRAY[n]`,
whose maximum cardinality n defaults to 1048576, and `type MULTISET`,
which has none. They are built with `ARRAY[...]`, `MULTISET[...]`,
`ARRAY(query)` (in the query's order) and `MULTISET(query)`, and read
with `a[i]` (2202E outside 1 to CARDINALITY), `CARDINALITY`,
`ARRAY_MAX_CARDINALITY` (the declared maximum), `TRIM_ARRAY`, array
`||`, and CAST to a collection of the same kind, element by element.
Storing one converts each element as into a column of its type (22001,
22003) and then checks the declared maximum (2202F). `UPDATE ... SET
a[i] = v` and `ON CONFLICT DO UPDATE SET a[i] = v` replace an element,
extending the array with NULLs; a NULL array or position fails with
2200E, a position outside 1 to the maximum with 2202E. Multisets have
`MULTISET UNION`, `INTERSECT` and `EXCEPT` (ALL or DISTINCT), `SET`,
`ELEMENT` (21000 unless there is one element), `[NOT] MEMBER [OF]`,
`[NOT] SUBMULTISET [OF]`, `IS [NOT] A SET` and `IS [NOT] EMPTY`. `=` and
`<>` are three-valued: arrays compare position by position, multisets
by any pairing of their elements, so `MULTISET[1, NULL] = MULTISET[1,
2]` is unknown; `<` and kin are refused. GROUP BY, DISTINCT, set
operations, keys, indexes and ORDER BY treat equal collections as
duplicates (NULL elements alike; a multiset's order does not count) and
order them element by element, NULLs and prefixes first. PostgreSQL's
`a @> b`, `a <@ b` and `a && b` ask whether one array holds every
element of the other, or shares one with it, as sets
(compatibility.md); an index on the column answers them from its
elements (performance.md). `a[lo:hi]`, `a[lo:]` and `a[:hi]` are
PostgreSQL's slices, its other array functions are there too.

`UNNEST(c, ...) [WITH ORDINALITY] [AS] t [(names)]` in FROM lists the
elements of each collection side by side, the shorter ones padded with
NULLs, then their position; it may read the FROM items before it, as
LATERAL does (after RIGHT, FULL or NATURAL JOIN only the queries around
it), and each operand is evaluated once. Without names its columns are
`unnest` (`unnest1`, `unnest2`, ...) and `ordinality`. A derived table
may read the columns of the queries around its FROM clause (7.6), so
`SELECT id, (SELECT SUM(x) FROM UNNEST(t.a) AS u(x)) FROM t` works, while
the FROM items beside it stay out of reach unless LATERAL. `ARRAY_AGG(v
[ORDER BY ...])` keeps NULL elements; `COLLECT(v)` (a multiset),
`FUSION(m)` and `INTERSECTION(m)` skip NULLs; all take FILTER, and no
rows give NULL. `information_schema.columns` reports `ARRAY` or
`MULTISET` with `maximum_cardinality` and `dtd_identifier`, and
`information_schema.element_types` describes the elements of each
collection column and domain. The C API binds collections with
`db_bind_collection` and reads them with `db_collection_size` and
`db_collection_next`; the Python module binds a list as an array, a
`collections.Counter`, a `set` or a `frozenset` as a multiset (and a
`dict` as its JSON text), and returns lists (a multiset's sorted, NULLs
first); the CLI prints `ARRAY[...]` literals. A collection cast to a
character type (`CAST(a AS TEXT)`, `a::varchar(n)`), and one that
`format`, `concat` or `concat_ws` writes, reads as PostgreSQL prints an
array: `{1,2,3}`, `{"a b","c\"d",NULL}`, an element quoted when it is
empty, `NULL` in any case, or holds a quote, a backslash, a brace, a
comma or white space; booleans `t` and `f`; `JSONB` elements as their
JSON text, quoted. Arrays of `JSONB` are stored like arrays of text. Not
done: a collection of collections, and `UNNEST(?)` needs a CAST to type
its parameter.

## Roles and privileges

```sql
CREATE SCHEMA shop AUTHORIZATION ann;      -- ann owns shop and what is in it
CREATE ROLE clerk;                          -- the creator holds it WITH ADMIN OPTION
GRANT SELECT, INSERT (id, qty) ON stock TO clerk;
GRANT clerk TO bob;
GRANT USAGE ON SEQUENCE ticket TO PUBLIC;
GRANT EXECUTE ON FUNCTION price TO bob WITH GRANT OPTION;
SET SESSION AUTHORIZATION 'bob';
SELECT * FROM stock;                        -- 42501: clerk is not enabled yet
SET ROLE clerk;
SELECT id, qty FROM stock;                  -- bob, PUBLIC and clerk's privileges
REVOKE SELECT ON stock FROM clerk CASCADE;  -- RESTRICT (the default) refuses to strand grants
```

Privileges follow SQL:2023 4.41, 12 and 19.2-19.3. A session acts as
its user, PUBLIC, and its current role with every role that role
contains; roles granted to the user are enabled by `SET ROLE`, which
takes a role granted to the user or to PUBLIC, directly or through
another role (0P000 otherwise), and `SET ROLE NONE` or `SET SESSION
AUTHORIZATION` drop it. The database owner `dsadb`, the user a session
starts as, holds every privilege. A schema's owner (its AUTHORIZATION)
owns the schema's objects and alone creates, changes or drops objects
in it, as user or through an enabled role; `public` is `dsadb`'s, and
only `dsadb` creates a schema for someone else. Temporary tables are
their session's.

`CREATE ROLE r [WITH ADMIN CURRENT_USER | CURRENT_ROLE]`, `DROP ROLE r`
(with ADMIN OPTION on r; 2BP01 while r owns a schema), `GRANT r, ... TO
grantee, ... [WITH ADMIN OPTION] [GRANTED BY CURRENT_USER |
CURRENT_ROLE]` and `REVOKE [ADMIN OPTION FOR] r FROM ...`. `GRANT
privileges ON [TABLE] t | SEQUENCE s | DOMAIN d | FUNCTION f | ROUTINE f
TO grantee, ... [WITH GRANT OPTION] [GRANTED BY ...]`, with SELECT,
INSERT, UPDATE, DELETE, REFERENCES and TRIGGER on tables and views
(SELECT, INSERT, UPDATE and REFERENCES also for listed columns), USAGE
on sequences and domains, EXECUTE on functions, and ALL PRIVILEGES for
every one the grantor may grant; `REVOKE [GRANT OPTION FOR] ... FROM
... [RESTRICT | CASCADE]`. A grant needs the privilege WITH GRANT
OPTION, held by the session, or by the current role with `GRANTED BY
CURRENT_ROLE`. A grant stays only while a chain of grant options leads
back to the object's owner: REVOKE RESTRICT fails with 2BP01 if it
would leave grants without one, CASCADE revokes them, and DROP ROLE
always does. Dropping an object revokes its privileges and renaming it
or its columns carries them along, in the same transaction.

Each statement is checked when it runs: SELECT on every column it reads
(RETURNING and WHERE included), INSERT or UPDATE on the columns it
writes, DELETE (also for TRUNCATE), what MERGE's actions do, REFERENCES
on a foreign key's parent columns, TRIGGER on a trigger's table, USAGE
on the sequences and domains it uses and EXECUTE on the functions it
calls. A view's query, a function's body, a trigger, an assertion and
a domain's constraint run with the rights of their schema's owner, so a
view grants what it shows and no more; a change through a view
needs the privilege on the view, and the view's owner needs it on the
table. Missing privileges fail with `DB_DENIED`, SQLSTATE 42501;
GRANTED BY CURRENT_ROLE without a role with 0L000, an inapplicable
privilege or a role cycle with 0LP01, and a role named PUBLIC, dsadb,
NONE or _SYSTEM with 42939. Roles and grants are transactional and
persist in snapshots, live logs and paged reads.

`information_schema` has `table_privileges`, `column_privileges`,
`usage_privileges`, `routine_privileges`, `role_table_grants`,
`applicable_roles`, `enabled_roles` and
`administrable_role_authorizations`, each with the grants made to or by
the session's identifiers (all of them for `dsadb`); its other views
list only objects the session owns or holds a privilege on.

PostgreSQL's forms work as well:

```sql
GRANT USAGE ON SCHEMA shop TO clerk;
GRANT SELECT ON ALL TABLES IN SCHEMA shop TO clerk;   -- each one there now
ALTER DEFAULT PRIVILEGES IN SCHEMA shop GRANT SELECT ON TABLES TO clerk;
ALTER DEFAULT PRIVILEGES FOR ROLE ann REVOKE EXECUTE ON FUNCTIONS FROM PUBLIC;
```

`GRANT ... ON ALL {TABLES | SEQUENCES | FUNCTIONS | PROCEDURES |
ROUTINES} IN SCHEMA s, ...` (and REVOKE) is the statement for each such
object of the schemas when it runs, all or nothing; TABLES includes
views. `GRANT {USAGE | CREATE | ALL} ON SCHEMA s` keeps the schema's
privileges, which `has_schema_privilege` reports and the dump writes;
what a session may use is still its objects' privileges (as in the
standard, which has no schema privileges), and creating in a schema
still takes owning it, as its objects are its owner's. `ALTER DEFAULT
PRIVILEGES [FOR ROLE r, ...] [IN SCHEMA s, ...] {GRANT | REVOKE} ... ON
{TABLES | SEQUENCES | FUNCTIONS | ROUTINES | TYPES | SCHEMAS} ...` sets
what the objects r creates (the session's user, or its role) get, in
those schemas or anywhere: the creator grants them in the same
transaction as the CREATE. A session sets its own defaults and those of
roles it holds; `dsadb` sets anyone's. They show in `pg_default_acl`,
persist, and go with DROP ROLE.
`with_hierarchy` is YES for SELECT, which covers what WITH HIERARCHY
OPTION would. An embedded database has no login: `SET SESSION
AUTHORIZATION` takes any user name, so privileges guard a cooperating
application's users from each other's mistakes, not from code in the
same process. Not done: dropping the views and routines a revoked
privilege leaves without rights (they fail when used instead),
privileges on character sets, collations and transliterations, and
UNDER.

## Procedures and SQL/PSM

```sql
CREATE PROCEDURE transfer(IN src INTEGER, IN dst INTEGER, IN amount DECIMAL(10,2), OUT remaining DECIMAL(10,2))
  MODIFIES SQL DATA
BEGIN ATOMIC
  DECLARE have DECIMAL(10,2);
  DECLARE EXIT HANDLER FOR SQLSTATE '23514'
    RESIGNAL SET MESSAGE_TEXT = 'balance cannot go negative';
  SELECT balance INTO have FROM accounts WHERE id = src;
  IF have < amount THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'insufficient funds';
  END IF;
  UPDATE accounts SET balance = balance - amount WHERE id = src;
  UPDATE accounts SET balance = balance + amount WHERE id = dst;
  SET remaining = have - amount;
END;
CALL transfer(1, 2, 30, NULL);             -- one row: remaining

CREATE PROCEDURE totals(OUT report VARCHAR(200))
BEGIN
  DECLARE n INTEGER DEFAULT 0;
  SET report = '';
  each: FOR a AS SELECT id, balance FROM accounts ORDER BY id DO
    SET n = n + 1;
    IF a.balance > 100 THEN ITERATE each; END IF;
    SET report = report || CAST(id AS VARCHAR(10)) || ' ';
  END FOR each;
END;
```

`CREATE [OR REPLACE] PROCEDURE name ([IN | OUT | INOUT] param type, ...)
[characteristics] body` and `DROP PROCEDURE` (SQL:2023 11.60, 11.62),
`CALL name (arguments)` (15.1) and SQL/PSM (Part 4) bodies. The
characteristics are `LANGUAGE SQL`, `[NOT] DETERMINISTIC`, `NO SQL`,
`CONTAINS SQL`, `READS SQL DATA`, `MODIFIES SQL DATA`, `SPECIFIC name`,
`PARAMETER STYLE SQL`, `DYNAMIC RESULT SETS 0` and `{NEW | OLD} SAVEPOINT
LEVEL`. A body is one statement, usually `[label:] BEGIN [[NOT] ATOMIC]
declarations statements END [label]`, whose declarations are variables
(`DECLARE a, b type [DEFAULT value]`), records (`DECLARE r RECORD`,
PostgreSQL's: `INTO r` and `SET (r) = (query)` give it the row's
columns, read as `r.column`), conditions (`DECLARE c CONDITION
[FOR SQLSTATE 'xxxxx']`), cursors (`DECLARE c CURSOR FOR query`) and
handlers (`DECLARE {CONTINUE | EXIT | UNDO} HANDLER FOR {SQLSTATE
'xxxxx' | condition | SQLEXCEPTION | SQLWARNING | NOT FOUND}, ...
statement`). The statements are `SET v = value` and `SET (a, b) =
(row)`, `SELECT ... INTO v, ...`, INSERT, UPDATE, DELETE, MERGE and
TRUNCATE, which as PostgreSQL's may end in `RETURNING ... INTO v, ...`
(the first row returned, NULLs for none, P0003 for more than one),
`CALL`, `IF ... THEN ... ELSEIF ... ELSE ... END IF`, both
`CASE` statements (20000 when nothing matches and there is no ELSE),
`[label:] LOOP`, `WHILE ... DO`, `REPEAT ... UNTIL`, `FOR [name AS] query
DO ... END FOR`, `LEAVE label`, `ITERATE label`, `OPEN`, `FETCH [NEXT]
[FROM] c INTO ...` and `CLOSE`, `SIGNAL` and `RESIGNAL [SQLSTATE 'xxxxx'
| condition] [SET MESSAGE_TEXT = value]`, and `GET [CURRENT | STACKED]
DIAGNOSTICS` with ROW_COUNT and NUMBER, or `CONDITION 1` with
RETURNED_SQLSTATE, MESSAGE_TEXT, MESSAGE_LENGTH, CLASS_ORIGIN and
SUBCLASS_ORIGIN.

A compound statement also runs as a statement of its own, once, as a
procedure without a name or parameters would (DB2's dynamic compound
statement, PostgreSQL's `DO`); its names resolve in the session's
schema, and as one statement it is atomic:

```sql
BEGIN ATOMIC
  DECLARE n INTEGER DEFAULT 0;
  WHILE n < 3 DO
    SET n = n + 1;
    INSERT INTO log VALUES (n, 'step');
  END WHILE;
END;
```

Its `?` markers are the statement's parameters, in order, and its
`$name` markers too, one parameter for each name however often it is
written (markers inside strings, dollar-quoted ones included, and
comments are text); as it runs each is written into the block as a
literal of the value bound (a DOUBLE as `CAST(... AS DOUBLE PRECISION)`,
a datetime or interval typed), so a block takes parameters as any
statement does, arrays and multisets excepted (0A000). GQL's
data-changing statements run as such blocks
([GQL](gql.md#changing-the-graph)).

The shell and the server keep its semicolons, as they do a procedure's
(CQL's `BEGIN BATCH ... APPLY BATCH` runs as one; see [CQL](cql.md)).
Schema statements and `COMMENT ON` may appear in compound statements of
procedures and blocks.

A name that no column binds is a variable or parameter, the innermost
first: a column of a table hides a variable of its name, and `label.v`
or `procedure.param` names one explicitly; a FOR loop's columns are
variables of its body, also as `name.column`. Values are assigned as an
INSERT stores them (22001, 22003). When a statement raises an exception
or a completion condition, the innermost block with a handler for it
runs its most specific one (an SQLSTATE or condition before the general
classes) in that block's context: CONTINUE goes on after the statement,
EXIT leaves the block, UNDO undoes the block's changes first (it needs
BEGIN ATOMIC); an unhandled exception ends the call, and an unhandled
completion condition, such as SELECT INTO or FETCH finding no row
(02000), is noted and passed over. SELECT INTO with more than one row
fails with 21000, cursor misuse with 24000, RESIGNAL outside a handler
with 0K000, stacked diagnostics outside one with 0Z002.

CREATE PROCEDURE compiles every statement, so a misspelled name or a
missing table is reported then; a procedure may call itself, and calls
nest up to 32 deep. CALL returns one row with the final values of the
OUT and INOUT parameters, named after them, and no row when there are
none; inside a routine an OUT argument must be a variable. A call is
one statement: in autocommit it is a transaction, and a call that fails
inside a transaction undoes all it did. Queries that a FOR loop or a
cursor reads are read whole when they open, so later assignments and
changes do not alter them. A routine that says READS SQL DATA or
CONTAINS SQL cannot change (2F002) or read (2F004) SQL data, nor call a
procedure that would; one that says nothing may do both. CALL needs
EXECUTE (`GRANT EXECUTE ON PROCEDURE p`), and the body runs with the
privileges of the procedure's schema owner. Triggers may CALL
procedures. Procedures are catalog entries like functions, listed in
`information_schema.routines` (`PROCEDURE`) and `parameters` with
`parameter_mode`; the CLI keeps the semicolons of a body together. Not
done: dynamic result sets, savepoint levels, scrollable cursors in
routines, and SQLWARNING conditions, which nothing raises yet.

## Functions with SQL/PSM bodies

```sql
CREATE FUNCTION fib(n INTEGER) RETURNS BIGINT DETERMINISTIC
BEGIN
  DECLARE a BIGINT DEFAULT 0;
  DECLARE b BIGINT DEFAULT 1;
  DECLARE t BIGINT;
  WHILE n > 0 DO
    SET t = a + b; SET a = b; SET b = t; SET n = n - 1;
  END WHILE;
  RETURN a;
END;
CREATE FUNCTION owner_of(k INTEGER) RETURNS VARCHAR(20) READS SQL DATA
BEGIN
  DECLARE o VARCHAR(20);
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET o = 'nobody';
  SELECT owner INTO o FROM accounts WHERE id = k;
  RETURN o;
END;
SELECT id, fib(id), owner_of(id) FROM accounts WHERE owner_of(id) <> 'nobody';
```

A function's body may be any SQL/PSM statement instead of `RETURN
value` (SQL:2023 Part 4): everything a procedure body may hold, plus
`RETURN value`, which ends it; it changes data only when it says
MODIFIES SQL DATA (as PostgreSQL's VOLATILE functions may: see
[functions that change
data](compatibility.md#functions-that-change-data)). Such a function is
called anywhere an expression may be (select lists, WHERE, GROUP BY,
ORDER BY, VALUES, SET, other routines), once per row; its arguments are
assigned to the parameters' types, its RETURN value to the result type
(22001, 22003), and a call that ends without RETURN fails with 2F005.
It may call itself and procedures; without MODIFIES SQL DATA neither
may change data while it runs (2F002, also when CREATE FUNCTION sees a
data change). Each call
site compiles the body once per execution of its statement and reuses
it for every row, so a function over a large table costs a few
microseconds a call. `RETURN value` bodies are still inlined into the
calling statement, as before.

## Querying JSON text

Use JSON_VALUE for a typed scalar, JSON_EXISTS for a path match, and
JSON_QUERY for a serialized fragment from stored UTF-8 text. IS JSON tests
document syntax, shape and optional key uniqueness. See [the SQL/JSON
subset](sql-json.md) for syntax and error handling. These operations do not
imply native JSON support.

## Conformance metadata

```sql
SELECT feature_id, sub_feature_id, feature_name, sub_feature_name
  FROM information_schema.sql_features WHERE is_supported = 'NO';
SELECT * FROM information_schema.sql_parts;
SELECT * FROM information_schema.sql_implementation_info;   -- DBMS NAME, DBMS VERSION, ...
SELECT * FROM information_schema.sql_sizing;                -- identifier and column limits
```

`information_schema.sql_features` gives the engine's declared support
for the SQL:2023 feature IDs it lists (E011, F312, T321-04 and others).
A parent marked YES must have all its listed subfeatures marked YES.
An absent ID is unreported, not NO. `sql_parts` lists the standard's
parts separately; partial implementations, such as the call-level
library and file-backed foreign tables, do not imply whole-part support.
`sql_implementation_info` reports the DBMS name and version, identifier
case, the build's default isolation level and null collation. `sql_sizing`
reports limits, including the configured statement size. The
[capability report](testing.md#capability-and-deployment-report) exports
these views and verifies samples on the build you run. The catalog and
the probes are not a full Core SQL or ISO conformance assessment.

## Named arguments, schema and dynamic statements in procedures

```sql
CREATE PROCEDURE build(IN n INTEGER) BEGIN
  DECLARE i INTEGER DEFAULT 0;
  CREATE TABLE built (x INTEGER PRIMARY KEY, y INTEGER);
  WHILE i < n DO
    SET i = i + 1;
    EXECUTE IMMEDIATE 'INSERT INTO built (x) VALUES (' || CAST(i AS VARCHAR(5)) || ')';
  END WHILE;
  UPDATE built SET y = x * 10;
END;
CALL build(n => 4);
```

CALL takes named arguments (`name => value`, T521) after any positional
ones, and parameters' defaults (T522, T523) for those it leaves out. A
procedure's body may contain SQL-schema statements (T651); its
statements then compile when they run, since what they name may not
exist before. `EXECUTE IMMEDIATE value [INTO targets] [USING values]`
(T652, with PostgreSQL's INTO and USING) runs a statement built at run
time in the routine's scope: INTO takes the first row a query or a
RETURNING gives (NULLs for none; 42601 for a statement that returns
none), a query without INTO runs with its rows dropped, USING's values
are its parameters `$1`, `$2` ... (or its `?` in order), and it is not
transaction control (2D000), not NULL (22004), and within the routine's
data access indication (schema statements need MODIFIES SQL DATA).
ROW_COUNT counts the rows a change made or a
query returned. Routines with compound bodies may call each other in cycles
(T655): a call of a routine not created yet resolves when it runs.

## Result sets from procedures

```sql
CREATE PROCEDURE report(IN d INTEGER) READS SQL DATA DYNAMIC RESULT SETS 2
BEGIN
  DECLARE totals CURSOR WITH RETURN FOR
    SELECT dept, COUNT(*) AS n FROM emp GROUP BY dept ORDER BY dept;
  DECLARE people CURSOR WITH RETURN FOR
    SELECT name FROM emp WHERE dept = d ORDER BY name;
  OPEN totals;
  OPEN people;
END;
CALL report(10);            -- two results: totals, then people
```

A procedure returns the WITH RETURN cursors still open as it ends (T471),
in the order they opened and at most as many as DYNAMIC RESULT SETS says,
each from the first row it has not fetched. In C, the first is the CALL
statement's result after `db_execute` (after the OUT parameters' row,
when there are OUT parameters), and `db_next_result(stmt)` moves to the
next until it returns DB_DONE; SQL/CLI's SQLMoreResults does the same, the
shell prints them one after another, and in Python
`db.results("CALL report(10)")` returns a list of row lists.

## Modules

```sql
CREATE MODULE payroll
  PROCEDURE raise_pay(IN d INTEGER, IN pct INTEGER) MODIFIES SQL DATA
    UPDATE emp SET pay = pay * (100 + pct) / 100 WHERE dept = d;
  FUNCTION payroll_total(d INTEGER) RETURNS DECIMAL(10,2) READS SQL DATA
    RETURN (SELECT SUM(pay) FROM emp WHERE dept = d);
END MODULE;
CALL raise_pay(10, 5);
DROP MODULE payroll RESTRICT;
```

A module (SQL/PSM P001) creates its procedures and functions together, in
its schema, and they are called like any routine; DROP MODULE drops them
together (RESTRICT refuses while something still uses one), and they
cannot be dropped or replaced one by one. information_schema.modules and
routines.module_name describe them.

## Subqueries in CHECK

```sql
CREATE TABLE items (id INTEGER PRIMARY KEY,
                    code VARCHAR(5) CHECK (code IN (SELECT code FROM codes)));
ALTER TABLE tree ADD CONSTRAINT rooted
  CHECK (parent IS NULL OR EXISTS (SELECT 1 FROM tree AS t WHERE t.id = tree.parent));
```

A CHECK may read other rows and tables (F671). It is checked as each data
change statement ends: over its whole table when the statement changed a
table the condition reads, over the added rows when the statement only
added rows to the table; a violation (23514) undoes the statement. Tables
such a CHECK reads cannot be dropped or renamed while it does.

## Overloaded routines

```sql
CREATE FUNCTION describe(x INTEGER) RETURNS VARCHAR(20) RETURN 'integer';
CREATE FUNCTION describe(x VARCHAR(20)) RETURNS VARCHAR(20) RETURN 'text';
CREATE FUNCTION describe(x INTEGER, y INTEGER) RETURNS VARCHAR(20) RETURN 'pair';
SELECT describe(1), describe('a'), describe(1, 2);
DROP FUNCTION describe(VARCHAR(20));
```

Functions may share a name when their parameters differ, procedures when
their parameter counts differ (T341). A call takes the overload its
arguments' types fit best, CALL the procedure with as many parameters;
DROP names the parameter types (or the specific name, `name#n`) when the
name is overloaded.

## Table functions

```sql
CREATE FUNCTION staff(d INTEGER)
  RETURNS TABLE (who VARCHAR(20), wage DECIMAL(10,2))
  READS SQL DATA
  RETURN TABLE (SELECT name, pay FROM emp WHERE dept = d);

SELECT * FROM TABLE (staff(10)) AS s;
SELECT d.title, s.who FROM dept AS d, staff(d.id) AS s;      -- per department
SELECT d.title, s.who FROM dept AS d LEFT JOIN staff(d.id) AS s ON TRUE;
```

A function that `RETURNS TABLE (...)` (T326) is read in FROM, as
`TABLE (f(args))` or `f(args)`, with an optional alias and column names
(the function's name and columns otherwise). Its arguments may read the
FROM items before the call, as LATERAL does, and its body runs again
only when they change. Arguments are assigned to the parameters and rows
to the declared columns, so types convert and lengths are checked; with
RETURNS NULL ON NULL INPUT a NULL argument gives no rows. The body is one
query (`RETURN TABLE (query)` or `RETURN query`); it may use set
operations, derived tables and other table functions over the
parameters. information_schema.routines shows data_type `TABLE`, and
information_schema.parameters lists the columns as OUT.

```sql
CREATE FUNCTION running(n INTEGER) RETURNS TABLE (k INTEGER, total INTEGER)
BEGIN
  DECLARE i INTEGER DEFAULT 1;
  SET total = 0;
  WHILE i <= n DO
    SET k = i; SET total = total + i;
    RETURN NEXT;                         -- the columns as they are now
    SET i = i + 1;
  END WHILE;
  RETURN QUERY SELECT 0, SUM(pay) FROM emp;  -- a query's rows
END;
SELECT * FROM running(3);
```

The body may also be an SQL/PSM compound statement, with PostgreSQL's
RETURN NEXT and RETURN QUERY: the table's columns are variables of the
body, and `RETURN NEXT` returns them as a row, `RETURN NEXT values`
those values, `RETURN NEXT r` the row of an enclosing `FOR r AS query`
loop, `RETURN QUERY query` the query's rows and `RETURN QUERY EXECUTE
value [USING values]` a dynamic query's; `RETURN` alone ends the rows,
as does the end of the body. ROW_COUNT counts the rows RETURN QUERY
returned. The routine runs when the call's rows are read, again when its
arguments change. A table function of one column may also be called in
a select list, as PostgreSQL's set-returning functions are: each row of
the other items repeats for each of its rows.

Set operation inputs read the queries around the compound too:
`EXISTS (SELECT ... WHERE x = t.a UNION SELECT ... WHERE y = t.b)`
correlates, as do INTERSECT, EXCEPT, grouping sets and recursive arms.

## COMMENT ON

```sql
COMMENT ON TABLE orders IS 'one row per order';
COMMENT ON COLUMN orders.total IS 'in cents';
COMMENT ON FUNCTION net(INTEGER) IS 'after tax';
COMMENT ON INDEX orders_day IS NULL;              -- removes it
SELECT object_name, object_type, column_name, comment FROM information_schema.comments;
```

Tables, views, materialized views, columns, schemas, sequences,
functions and procedures, triggers, domains and indexes take a comment,
set by the owner of the object's schema. Comments follow renames, go
with drops and with ROLLBACK, persist like the catalog, and show in
`information_schema.comments` (an extension: the standard has no
comments), `SHOW TABLES` and `DESCRIBE`.

## Materialized views

```sql
CREATE MATERIALIZED VIEW totals AS
  SELECT region, SUM(amount) AS total FROM sales GROUP BY region;
CREATE INDEX totals_region ON totals (region);
REFRESH MATERIALIZED VIEW totals;
CREATE MATERIALIZED VIEW later (r, t) AS SELECT region, amount FROM sales WITH NO DATA;
DROP MATERIALIZED VIEW IF EXISTS later;
```

A materialized view keeps its query's rows as a table of its name, read
and indexed like one; `REFRESH` runs the query again in place of the
rows (`WITH NO DATA` empties it), and nothing else changes it (INSERT,
UPDATE, DELETE, MERGE, TRUNCATE, ALTER TABLE and DROP TABLE fail with
42809). CREATE, REFRESH and DROP each commit or roll back as one, inside
a transaction or as their own; the query is read in the view's schema
and with the session's privileges each time. information_schema.tables
lists the view as `MATERIALIZED VIEW`. The definition lives in a hidden
table, so snapshots, live databases and readers keep it. Not done:
dependencies (dropping a table the query reads leaves the rows; REFRESH
then fails). [Incremental materialized views](#incremental-materialized-views)
are kept without REFRESH.

```sql
CREATE INCREMENTAL MATERIALIZED VIEW by_device
  WITH (primary_key = '(device, at, id)', partition_key = '(device)', clustering_order = '(at DESC, id ASC)')
  AS SELECT device, at, id, v FROM readings WHERE device IS NOT NULL AND at IS NOT NULL;
CREATE TABLE snapshot WITH (primary_key = '(id)') AS SELECT id, v FROM readings;
```

`WITH (primary_key = '(columns)')` gives the view's table a primary key,
its columns NOT NULL, and `partition_key` and `clustering_order` its
[key layout](cql.md#tables-as-sql-sees-them), so CQL reads it by
partition in that order; a row that breaks the key fails the statement
that makes it (CREATE, REFRESH, or for an incremental view the change to
its tables), and dumps write the key back. Other parameters
(PostgreSQL's storage parameters) change nothing. `CREATE TABLE ... AS`
takes `primary_key` too. Its columns, a view's among them, are of the
query's columns' domains when they read one directly, as in PostgreSQL.
CQL's materialized views are such views, with `cql_view = 'where
clause'`.

## Incremental materialized views

```sql
CREATE INCREMENTAL MATERIALIZED VIEW by_region AS
  SELECT h.region, COUNT(*) AS n, SUM(s.amount) AS total, AVG(s.amount) AS mean,
         MAX(s.amount) AS top
  FROM sales s JOIN shops h ON s.shop = h.id
  WHERE s.amount > 0 GROUP BY h.region;

CREATE INCREMENTAL MATERIALIZED VIEW hourly AS
  SELECT TIME_BUCKET(INTERVAL '1' HOUR, ts) AS hour, device, AVG(v) AS mean
  FROM metrics GROUP BY 1, 2;
```

An incremental materialized view is kept current by every statement that
changes a table it reads, from the rows that statement changed: a new
sale adjusts its region's row without reading the other sales. The view
changes inside the statement's own transaction, after the statement's
cascades and before its AFTER triggers, so the rest of the transaction
sees it as the tables are and a rollback undoes both. With
`SET incremental_maintenance = commit` the views are kept once, when the
transaction commits, from all of its changes together: a bulk load of
20,000 single-row INSERTs in one transaction took 0.04 s instead of
0.18 s. Inside such a transaction the views stay as they were when it
began; an autocommit statement keeps them as it ends, and setting the
value back to `statement` in a transaction keeps what was noted at once. Otherwise it is a
materialized view as above: read and indexed like a table, refreshed,
dropped, and listed in information_schema. Time buckets make it a
continuous aggregate, as `hourly` is.

The query is one SELECT over tables or other materialized views, joined
(`JOIN ... ON`, `USING`, `NATURAL`, commas, and `LEFT`, `RIGHT` and `FULL`
outer joins), a table as often as it needs (a self-join), with a WHERE
and one of:

- GROUP BY and aggregates, or aggregates of all its rows. `COUNT`,
  `SUM` and `AVG` adjust to each change, and `MIN` and `MAX` to rows
  added. A group that loses its `MIN` or `MAX`, or that has another
  aggregate (`STRING_AGG`, `COUNT(DISTINCT x)`, an expression of
  aggregates), runs the query again for that group alone. GROUP BY
  takes expressions, positions and output names. With `HAVING`, the
  view holds the groups that meet it: each group a change touches runs
  the query again for that group alone, `HAVING` included, so a group
  comes into the view or leaves it as its aggregates cross the
  condition (an index on the grouped columns makes each run a probe).
- SELECT DISTINCT.
- Rows, each kept with the ROW_IDs of the rows it was made from.

A table read twice changes one FROM item at a time: each item is a
table of its own to the product rule, the others read as they are, so a
statement that changes it changes two of the view's tables. An outer join
keeps every row of one side (the tables before a `LEFT JOIN`, the one
after a `RIGHT JOIN`): a change there adjusts the view as an inner join's
does. A change to the side whose missing rows NULLs fill in for (after a
`LEFT JOIN`, before a `RIGHT JOIN`, both sides of a `FULL JOIN`) can add or
take away a row of NULLs elsewhere, so that statement runs the view's
query again; put the table that changes most on the side kept whole.

It cannot have subqueries, set operations, WITH, HAVING without GROUP
BY, window functions, ORDER BY, LIMIT, DISTINCT ON, grouping sets,
parameters, or functions whose value changes from one run to the next
(`RANDOM()`, `CURRENT_TIMESTAMP`, sequences, the current user). It
cannot read views or temporary, foreign or partitioned tables, tables
with row-level security, or a paged database (0A000).

Hidden columns after the view's own hold what adjusting needs: the
GROUP BY values, the rows of each group and the counts and sums behind
`SUM` and `AVG`. They have indexes of their own. `SELECT *`,
information_schema and dumps leave them out. While the view exists, a
table it reads keeps its name and columns: DROP TABLE, RENAME and
column changes fail with 2BP01, as does dropping a materialized view
that another one reads. TRUNCATE runs the view's query again. So does a
statement whose cascades change more than three tables of one grouped
view. `WITH NO DATA`, or `REFRESH ... WITH NO DATA`, leaves the view
empty and unkept until the next REFRESH. Dumps create the views that
way and refresh them once the rows are back. `SUM` and `AVG` of `DOUBLE
PRECISION` add and subtract as rows come and go, so their last digits
can differ from a fresh sum.

Creating one requires owning the schema, as `CREATE TABLE` does. Its
query reads with the owner's privileges. A session that may change the
tables keeps the view without any privilege on the view itself.

With a grouped view over 100,000 rows, a one-row insert takes about
10 µs more than without one. A REFRESH takes about 4 ms.
tests/incremental.py runs random inserts, updates, deletes, cascades,
MERGE, upserts, triggers, savepoints and rollbacks against views of
every kind, views over views, self-joins and outer joins among them.
After every statement it compares each view with its query.

## UUIDs

```sql
CREATE TABLE accounts (id UUID PRIMARY KEY DEFAULT gen_random_uuid(), name VARCHAR(20));
INSERT INTO accounts (name) VALUES ('ada'), ('grace');   -- each row its own id
```

`UUID` is PostgreSQL's uuid ([uuid, json and network address
columns](#uuid-json-and-network-address-columns)). `DEFAULT
GEN_RANDOM_UUID()` (or `UUID()`, `UUID_GENERATE_V4()`) on a uuid column
or a character column of 36 or more gives each row a version 4 UUID of
its own, whether the INSERT leaves the column out, writes DEFAULT, or
comes through INSERT ... SELECT, MERGE or an upsert; ADD COLUMN gives
every existing row its own. information_schema shows the default as
`GEN_RANDOM_UUID()`.

## Collations

```sql
CREATE TABLE people (id INTEGER PRIMARY KEY, email VARCHAR(80) COLLATE NOCASE UNIQUE, city TEXT COLLATE NOACCENT);
INSERT INTO people VALUES (1, 'Ada@example.com', 'Zürich');
INSERT INTO people VALUES (2, 'ADA@EXAMPLE.COM', 'Bern');      -- 23505: the same email under NOCASE
SELECT id FROM people WHERE city = 'zurich';                   -- 1
SELECT id FROM people WHERE email LIKE 'ada@%';                -- 1: LIKE folds under NOCASE
SELECT name FROM staff ORDER BY name COLLATE UNICODE;          -- a, A, á, b, B ...
SELECT 'a' COLLATE "C" < 'B', 'ab  ' COLLATE RTRIM = 'ab';     -- FALSE, TRUE
CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE DOMAIN tag AS VARCHAR(20) COLLATE ci;
```

Five collations: `UCS_BASIC` (the default: code point order, also
`"C"`, `POSIX`, `BINARY`, `DEFAULT`, `utf8mb4_bin`), `NOCASE` (case
folded, as SQLite's NOCASE for ASCII and Unicode's simple case mapping
beyond it; `case_insensitive`, `und-u-ks-level2`, `utf8mb4_0900_as_ci`),
`NOACCENT` (canonical decomposition without combining marks, case
folded; `utf8mb4_0900_ai_ci`, `utf8mb4_general_ci`, `und-u-ks-level1`),
`RTRIM` (trailing spaces ignored, PAD SPACE) and `UNICODE` (letters,
then accents, then case with lowercase first, then code points: a
deterministic order for people; `und`, `unicode`). A column, a
domain, `ALTER COLUMN ... TYPE ... COLLATE` and `ADD COLUMN` take one;
`expr COLLATE name` gives an expression one explicitly. A comparison
uses an explicit collation, else its left operand's, else its right
operand's (a column without one does not override the other side's, as
in PostgreSQL); string functions that return their argument's text
(`||`, CONCAT, UPPER, SUBSTRING, TRIM, REPLACE, ...) keep it, and views,
derived tables and WITH queries pass a column's on. Everything that
compares strings follows it: `=` and `<`, ORDER BY, DISTINCT, GROUP BY,
MIN and MAX, joins, IN and EXISTS, set operations, window partitions,
CASE, LIKE (case- and accent-insensitive collations fold both sides),
UNIQUE constraints and primary keys, ON CONFLICT and foreign keys (under
the parent key's). Indexes over a collated column are not used for
lookups; UNIQUE maps are kept under the collation, so a primary key under
NOCASE still finds rows in one probe. `CREATE COLLATION name FROM
existing`, `(LOCALE = ..., DETERMINISTIC = ...)` with the ICU locales
these stand for, and `DROP COLLATION [IF EXISTS]`;
information_schema.collations, character_sets and
collation_character_set_applicability list them, and columns.collation_name
names a column's. Live databases, snapshots and the paged reader keep
them. tests/collations.py compares 2,100 rows of ASCII text under NOCASE,
RTRIM and BINARY with SQLite through 47 query shapes, and Unicode text
under NOCASE, NOACCENT and UNICODE with Python models of the rules.

## Enumerated types

```sql
CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
CREATE TABLE person (name TEXT, current_mood mood);
INSERT INTO person VALUES ('Moe', 'happy'), ('Larry', 'sad'), ('Curly', 'ok');
SELECT name FROM person WHERE current_mood > 'sad' ORDER BY current_mood;   -- Curly, Moe
ALTER TYPE mood ADD VALUE 'ecstatic' AFTER 'happy';
INSERT INTO person VALUES ('Joe', 'angry');                                -- 23514
CREATE TABLE shirts (name TEXT, size ENUM('small', 'medium', 'large'));     -- MySQL
```

PostgreSQL's enumerated types: a value is one of the labels (1 to 63
bytes each), and labels compare and sort in the order the type lists
them: ORDER BY, MIN and MAX, GROUP BY, window orders, BETWEEN, IN,
GREATEST and LEAST, comparisons between columns of the type, and with
strings and parameters, which must be labels (22P02 when not). Labels of
two different types do not compare (42883). `ALTER TYPE ... ADD VALUE
[IF NOT EXISTS] 'label' [BEFORE | AFTER 'label']` adds one; DROP TYPE
drops an unused type. The type is a domain over VARCHAR(63), so CAST,
information_schema.domains, live databases and snapshots treat it as
one. MySQL's column type `ENUM('a', 'b')` is a VARCHAR(63) checked to
hold a label; its values sort as strings. tests/enums.py compares random
types and rows with a Python model.

## Composite types

```sql
CREATE TYPE pair AS (a integer, b text);
CREATE TABLE ct (id integer PRIMARY KEY, p pair);
INSERT INTO ct VALUES (1, ROW(1, 'x')), (2, (2, 'y')::pair), (3, '(3,"z z")');
SELECT (p).a, (p).b FROM ct WHERE (p).a > 1;        -- 2 y, 3 z z
SELECT (p).* FROM ct;                               -- the columns a and b
SELECT p::text FROM ct ORDER BY ct.p;               -- (1,x) (2,y) (3,"z z")
SELECT to_jsonb(p) FROM ct WHERE id = 1;            -- {"a": 1, "b": "x"}
SELECT '(1,2,3)'::pair;                             -- 22P02, Too many columns.
```

PostgreSQL's composite types. A column of one holds a record of the
type's fields. `ROW (a, b)`, a parenthesized list of two or more values
and a record literal in quotes all go into it. Each field is converted
as the type's column takes it. A string field is read as the column's
type reads text, as PostgreSQL reads an unknown literal. A record
literal is read as record_in reads it: an empty field is NULL, `""` is
an empty string, a backslash takes the next character and a doubled
quote stands for one quote. Records are written as record_out writes
them, in the server's results, casts to text, COPY, dumps and the
command line tool. The Python module returns a tuple.

`(value).field` reads a field, also through nested types
(`((s).a).x` or `(s).a.x`). In a select list, `(value).*` gives one
column for each field. `(ROW (1, 2)).f2` reads an anonymous record's
field.

Records compare and sort field by field, as PostgreSQL compares
composite values. Two NULL fields are equal, and a NULL field comes
after any value. So ORDER BY, GROUP BY, DISTINCT, joins, IN, MIN and
MAX all work on them. `value IS NULL` holds when every field is NULL,
and `IS NOT NULL` when none is. Comparing two row constructors, as in
`(a, b) = (c, d)`, keeps SQL's three-valued rules. `to_jsonb` and
`row_to_json` name the fields after the type's columns. `pg_typeof`
gives the type's name, or `record` for an anonymous one.

pg_type lists the type (typtype `c`), and pg_class has its relation
(relkind `c`), whose pg_attribute rows are the fields.
information_schema.columns gives a column of it as `USER-DEFINED`. The
server sends the type's oid, so a client can read the fields through
the catalogs: psycopg's `CompositeInfo.fetch` and `register_composite`
work. DROP TYPE refuses a type that a column or another type still
uses (2BP01, with the column in the detail). The errors are
PostgreSQL 17's. Live databases, snapshots and dumps keep the types,
the columns and their values.

```sql
UPDATE ct SET p.b = 'w', p.a = (p).a + 1 WHERE id = 1;   -- fields of p
SELECT ct FROM ct;                                  -- each row as a record
SELECT (ct.*)::text, pg_typeof(ct) FROM ct;         -- (1,"(2,w)"), ct
CREATE FUNCTION mkpair(x integer) RETURNS pair LANGUAGE sql
    AS $$ SELECT x, 'f'::text $$;
SELECT * FROM mkpair(7);                            -- the columns a and b
CREATE FUNCTION tag(v pair) RETURNS text LANGUAGE sql RETURN v.b;
```

`SET c.f = value` assigns one field of a composite column, in UPDATE,
INSERT ... ON CONFLICT DO UPDATE and MERGE. The other fields keep
their values, and several fields of one column can be set at once.
A FROM item's name where a value goes, or `t.*` inside an expression,
is that item's row as a record (PostgreSQL's whole-row reference). A
table's row record has the table's row type, so `(t).c`,
`pg_typeof(t)` and `to_jsonb(t)` know its columns. A query's or a
WITH query's row has fields named as its columns (`(x).a`), and
`pg_typeof` calls it `record`.

Each table has a row type of its columns, as in PostgreSQL: CAST
names it (`ROW (2, 'x')::t`, `'(2,x)'::t`), and so do PL/pgSQL
variables of it. A column that an index on an expression keeps is no
field. A table's row type is not yet a column type.

Functions return and take composite types. A LANGUAGE sql body's
last query makes the row from its columns. In FROM, such a function
gives one column for each field, with `WITH ORDINALITY` and column
aliases too. `v.f` and `(v).f` read a field of a parameter. In
PL/pgSQL, a variable can be of a composite type or of a table's row
type (`DECLARE r pair;`, `DECLARE r t;`, with a default too). Its
fields are `r.f`, `r := value` assigns it, and `SELECT ... INTO r`
fills it. A bare `SELECT expression` body is now run as the
expression alone, with no query.

Not yet: arrays of composite types (0A000 from `ARRAY[ROW (...)]`,
`ARRAY (query)` and `array_agg`), `ALTER TYPE ... ADD ATTRIBUTE` and
the other attribute changes (0A000), domains over composite types and
`DROP TYPE ... CASCADE`. tests/pg_compat.py compares the behaviour
with PostgreSQL 17.

## Vectors

```sql
CREATE TABLE items (id INTEGER PRIMARY KEY, embedding VECTOR(3));
INSERT INTO items VALUES (1, '[1, 2, 3]'), (2, '[4, 5, 6]');
SELECT id FROM items ORDER BY embedding <-> '[3, 1, 2]' LIMIT 5;
SELECT id, embedding <=> ? AS distance FROM items WHERE embedding <-> ? < 0.5;
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops);
```

pgvector's vectors: a VECTOR(n) column is a DOUBLE PRECISION ARRAY[n]
and takes the text form '[1, 2, 3]' (or '{1, 2, 3}'), an array, or a
list from the Python module. `<->` is the L2 (Euclidean) distance, `<=>`
the cosine distance, `<#>` the negative inner product and `<+>` the L1
distance, between any two arrays of numbers or such strings; the
functions L2_DISTANCE, COSINE_DISTANCE, INNER_PRODUCT, L1_DISTANCE,
VECTOR_DIMS, VECTOR_NORM and L2_NORMALIZE take them too. The operators
bind more tightly than comparisons and less than `+`, as in PostgreSQL.
Nearest-neighbour ranking is exact, unless an [HNSW index](#hnsw-indexes)
on the column proposes the rows. A [filtered search](hybrid-search.md)
combines range, text and point indexes (`hybrid_search`, on by default)
before evaluating vector distances. Whole-partition aggregates and
[ordered ranks with QUALIFY](hybrid-search.md#nearest-matches-per-region)
can use the same candidates. The windows see all rows passing the exact
predicates before the rank cutoff and pagination. For point indexes,
`SET spatial_delta_limit = 512` reserves room for up to 512 changed slots
at the next point probe.
The default is 64 and the allowed range is 0 through 4096.
Vectors of different dimensions, or with a NULL element, are an error;
a cosine distance with a zero vector is NULL. The engine
rescales extreme finite inputs when evaluating L2 distance, cosine distance,
VECTOR_NORM and L2_NORMALIZE so that large or tiny intermediate squares
do not cause false overflow, zero or NULL results. If the final distance
or norm is outside DOUBLE PRECISION range, it still raises `22003`.
Between two operands that are not arrays, `<=>` is MySQL's NULL-safe equality.
A vector given as text (`'[1,2,3]'`, written in the statement or bound as
a string) is read into numbers once per statement, not once per row.

### HNSW indexes

```sql
CREATE INDEX items_embedding ON items USING hnsw (embedding vector_cosine_ops);
SELECT id FROM items ORDER BY embedding <=> ? LIMIT 10;
SELECT id FROM items WHERE category = 7 ORDER BY embedding <=> ? NULLS LAST LIMIT 10;
SET hnsw_ef_search = 100;       -- more of the true nearest rows, slower
SET vector_index_scans = off;   -- rank every row, exactly
```

An HNSW index is a hierarchical navigable small world graph (Malkov and
Yashunin) over a vector column: `ORDER BY` the column's distance to a
literal or parameter `LIMIT n`, on a statement that reads that one table
whole, takes its rows from the graph instead of ranking every row. The
operator class names the distance: `vector_l2_ops` (`<->`, the default),
`vector_ip_ops` (`<#>`), `vector_cosine_ops` (`<=>`) or `vector_l1_ops`
(`<+>`); a query by another distance ranks every row. `EXPLAIN` shows `IF
vector_index_scans HNSW CANDIDATES USING INDEX name`.

For a prepared query, `EXPLAIN` names eligible access paths. The
executor compares costs again with the current filter values and the
sum of `LIMIT` and `OFFSET`. `EXPLAIN ANALYZE` reports the path taken.
A deleted graph node can still lead to live neighbors. It no longer
uses a slot in the query's candidate limit.

The answer is approximate as pgvector's is: the graph proposes the
`hnsw_ef_search` rows (40 by default, at least `LIMIT` plus `OFFSET`) it
finds nearest, and a near row it misses is left out. Each proposed row is
read under the statement's own snapshot, privileges and row policies and
ranked by its exact distance, so the rows returned are real ones, in
their true order. With a `WHERE`, the search widens, doubling, until
enough proposed rows meet it; when that would weigh a quarter of the
graph, the statement ranks every row instead, so a filtered query never
returns fewer rows than it should. With the table's statistics (ANALYZE)
a filter's share of the rows decides first: the graph examines some 16
neighbours of each of `max(hnsw_ef_search, (LIMIT + OFFSET) / share)` candidates,
a scan reads every row and weighs the share, an index on the filter's
columns (an equality or an `IN` list) reads and weighs the share alone,
priced in the [cost units](engines.md#cost-units) (`cost_row`,
`cost_probe`, `cost_index_row`, and a distance of the vector's values
`cost_distance + values x cost_distance_value`), and the cheapest runs.
For literal comparisons, IN lists and BETWEEN the estimate uses
common-value frequencies and histogram bounds. A filter on parameters
is weighed again by the values bound to them each time the statement
runs, so one prepared statement takes the graph for a value most rows
pass and ranks exactly for a rare one; its plan shows `IF
vector_index_scans AND CHEAPER FOR THE BOUND VALUES HNSW CANDIDATES
USING INDEX name`, and keeps the filter's own index for the runs that
rank exactly. A filter keeping very few rows can then favor exact
ranking even on a skewed column. A wide IN list can favor the graph. A
range already using an ordered index ranks the matches exactly. The same applies to a single positive
IN filter on an ordered INTEGER column when its literals cover a
complete interval of 2 to 4,096 values. The planner checks for holes,
ignores duplicates and NULL members, and keeps the normal list path
for parameters and non-integer expressions. The exact ranking can be
slower than graph search on broad intervals. Use
`SET vector_index_scans = off` when every query needs exact results.
It ranks every row, too, when rows the
graph does not hold could come first: NULL vectors under `NULLS FIRST`
(the ascending default here; write `NULLS LAST` to let the graph answer),
or vectors it cannot hold (another dimension, a zero vector under the
cosine distance, a non-finite element), whose distances the full read
gives or reports.

`USING ivfflat` (with pgvector's `WITH (lists)`) makes the same graph,
which needs no lists trained before the rows and keeps up with writes, so
an IVFFlat declaration's queries are approximate in the same way.

`CREATE INDEX` makes the graph from the rows, with `hnsw_m` links per
node a layer (16, twice that on the bottom layer) and `hnsw_ef_construction`
candidates weighed for each node (64); pgvector's `WITH (m, ef_construction)`
is accepted and these settings decide. Writes are noted and folded in by
the next search: a changed or deleted row leaves a dead node that
searches pass through, `VACUUM`'s moves keep the graph, and past as many
dead nodes as live ones it is made again. The graph lives in memory under
`memory_limit`. One that does not fit the budget is not tried again until
the table grows or shrinks by an eighth, and the queries rank every row
meanwhile.

A snapshot and a live store's compaction (`VACUUM`, or the one a long log
starts) keep the graph beside its table: each node's level and links,
and a dead node's vector, while a live node's is read again from its row.
Opening them finds the graph made, the rows written since its last search
folded in (a changed row's old node kept dead), and the changes in the log
after the compaction noted for the next search. A store reopened from its
log alone keeps the index and its operator class and makes the graph at
the first query, as does a snapshot written with `hnsw_keep_graphs` off.
`dsadb_indexes` shows each graph: `graph_nodes`, `graph_live`,
`graph_dead`, `graph_pending` (rows noted for the next search),
`graph_levels` and `graph_quantization`.

`SET hnsw_quantization = int8` makes the graphs made after it keep each
node's vector in eight bits: every element as a whole number from -127
to 127 times the vector's own scale (its largest magnitude over 127).
The graph then takes half the memory (390 bytes a node instead of 805
for 128 dimensions with 16 links), searches compare the query's floats
with those bytes, and the rows proposed are still ranked by their exact
distance, so only which rows are proposed can change: over 30,000
vectors of 128 dimensions every query found the same ten rows as with
floats (L2 and cosine, `hnsw_ef_search` 40 and 100). Making the graph
takes about 1.6 times as long. A graph keeps its quantization in
snapshots and compactions; one made again takes the setting then.

Over 100,000 vectors of 128 dimensions with the structure of real
embeddings, `ORDER BY embedding <=> ? LIMIT 10` took 0.44 ms against 34
ms for the exact ranking, finding 99.5% of the true ten (`hnsw_ef_search`
40; 100% at 100, 0.73 ms); making the graph took 12 s, and a kept graph
makes the first search after an open as fast as the others. Vectors without
structure, such as uniformly random ones in many dimensions, need a much
larger `hnsw_ef_search` for the same share, as with any HNSW
implementation. `OMIT=vector` builds keep the index as an ordinary one.

## Full-text search

```sql
CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT, tsv TSVECTOR);
INSERT INTO notes VALUES (1, 'The quick brown foxes', to_tsvector('english', 'The quick brown foxes'));
SELECT id, ts_rank(tsv, q) FROM notes, to_tsquery('english', 'fox & (quick | slow)') AS q WHERE tsv @@ q;
SELECT * FROM notes WHERE to_tsvector('english', body) @@ websearch_to_tsquery('english', '"brown fox" -dog');
SELECT ts_headline('english', body, to_tsquery('english', 'fox'), 'MaxWords=20, MinWords=5') FROM notes;
SELECT id, MATCH (body) AGAINST ('+quick -slow' IN BOOLEAN MODE) FROM notes;
```

PostgreSQL's text search with the `english` and `simple` configurations:
to_tsvector (the Snowball English stemmer and its stop words),
to_tsquery, plainto_tsquery, phraseto_tsquery, websearch_to_tsquery,
`@@`, ts_rank and ts_rank_cd, setweight, strip, ts_headline (MaxWords,
MinWords, ShortWord, HighlightAll, MaxFragments, StartSel, StopSel,
FragmentDelimiter), and tsvector and tsquery values. Text is split by a
port of PostgreSQL 16's default parser (its states and 23 token types:
words, numbers, versions, e-mail, hosts, URLs, paths, hyphenated words,
tags, entities), with letters and spaces as a UTF-8 locale classifies
them, and websearch_to_tsquery reads its input as PostgreSQL does; the
results equal PostgreSQL 16's on the documents, queries and random
strings of tests/fts_postgres16.txt, tests/fts_parser_postgres16.txt and
the headlines of tests/headline_postgres16.txt. MySQL's MATCH ...
AGAINST in natural language and boolean mode. `@@` searches use an index
of tsvectors (see Indexes): `CREATE INDEX ... USING GIN
(to_tsvector('english', body))` and a WHERE that searches the same
expression read only the matching rows. MATCH ... AGAINST reads every
row: FULLTEXT indexes are accepted and do not narrow it.

### BM25 and rank fusion

```sql
CREATE INDEX notes_text ON notes USING GIN (to_tsvector('english', body));
SELECT id, ts_rank_bm25(to_tsvector('english', body), to_tsquery('english', 'fox & quick')) AS score
FROM notes WHERE to_tsvector('english', body) @@ to_tsquery('english', 'fox & quick')
ORDER BY score DESC, id LIMIT 10;
```

`TS_RANK_BM25(vector, query [, k1 [, b]])` is Okapi BM25 (k1 1.2 and b
0.75 unless given): for each lexeme the query searches for (not those
under `!`), `idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * length /
average))` with `idf = ln(1 + (N - df + 0.5) / (df + 0.5))`. The term
frequencies and the length are the row's (positions; once for a
stripped lexeme); the documents N, their average length and each
lexeme's document frequency df are the table's, read from the text
index on the vector, so the vector must be a column or expression an
index of tsvectors keeps (`USING GIN` on a TSVECTOR column or on
`to_tsvector(...)`), and the table the statement's only one. The index
counts deleted and updated documents out before it answers, so the
statistics are exact. A prefix lexeme (`fox:*`) counts its own
spelling.

`RRF(k, rank, ...)` fuses ranked lists by reciprocal rank: the sum of
`1 / (k + rank)` over the ranks that are not NULL, NULL when none is.
Ranks come from `ROW_NUMBER()` over each list's order with the key last,
so equal scores rank the same way every time:

```sql
SELECT d.id, RRF(60, t.r, v.r) AS score
FROM docs AS d
LEFT JOIN (SELECT id, ROW_NUMBER() OVER (ORDER BY ts_rank_bm25(tsv, to_tsquery('english', 'fox')) DESC, id) AS r
           FROM docs WHERE tsv @@ to_tsquery('english', 'fox')) AS t ON t.id = d.id
LEFT JOIN (SELECT id, ROW_NUMBER() OVER (ORDER BY embedding <-> '[0.1, 0.2, 0.3]', id) AS r
           FROM docs ORDER BY embedding <-> '[0.1, 0.2, 0.3]' LIMIT 50) AS v ON v.id = d.id
WHERE t.r IS NOT NULL OR v.r IS NOT NULL
ORDER BY score DESC, d.id LIMIT 10;
```

The text filter (`@@`) chooses rows and the scores rank them; neither
changes the other. `tests/bm25.py` checks every score against Okapi BM25
computed from the rows after random inserts, updates and deletes, both
kinds of text index, given and default k1 and b, and fused lists.

## Row-level security

```sql
ALTER TABLE docs ENABLE ROW LEVEL SECURITY;
CREATE POLICY mine ON docs USING (owner = CURRENT_USER);
CREATE POLICY readable ON docs FOR SELECT USING (NOT secret);
CREATE POLICY hours ON docs AS RESTRICTIVE TO staff USING (EXTRACT(HOUR FROM LOCALTIME) BETWEEN 8 AND 18);
CREATE POLICY add ON docs FOR INSERT WITH CHECK (owner = CURRENT_USER);
```

PostgreSQL's row security. Users other than the table's owner (and the
database owner, who is never limited) read only the rows the policies
for their command and roles let through: those any permissive policy's
USING accepts and every restrictive policy's accepts, and none when no
permissive policy applies. Every read of the table counts (joins,
subqueries, views, INSERT ... SELECT, COPY ... TO); UPDATE and DELETE
change only such rows; new rows from INSERT, UPDATE and COPY ... FROM
must pass WITH CHECK (USING when a policy has no WITH CHECK), else
42501. `FORCE ROW LEVEL SECURITY` limits the table's owner too. ALTER
POLICY and DROP POLICY change them; they are kept in hidden tables, so
ROLLBACK, snapshots and the live store keep them.

## Foreign tables

```sql
CREATE EXTENSION file_fdw;
CREATE SERVER files FOREIGN DATA WRAPPER file_fdw;
CREATE FOREIGN TABLE prices (sku TEXT, price NUMERIC(10,2)) SERVER files
  OPTIONS (filename '/data/prices.csv', format 'csv', header 'true');
SELECT p.sku, p.price FROM prices p JOIN items i USING (sku);   -- reads the file now
ALTER FOREIGN TABLE prices OPTIONS (SET filename '/data/prices-2026.csv');
```

SQL/MED's foreign tables with PostgreSQL's file_fdw: a CSV or text file
read as a table with COPY's options each time a statement reads it,
never written. Wrappers, servers and user mappings are kept as
PostgreSQL keeps them, so dumps that make them load.

## Spatial functions

```sql
CREATE TABLE shops (id INTEGER PRIMARY KEY, name TEXT, at POINT SRID 4326);
INSERT INTO shops VALUES (1, 'north', ST_GeomFromText('POINT(12.49 41.90)', 4326));
SELECT name FROM shops
WHERE ST_Within(at, ST_MakeEnvelope(12.4, 41.8, 12.6, 42.0, 4326))
ORDER BY ST_DistanceSphere(at, 'SRID=4326;POINT(12.48 41.89)');
```

Points, lines, polygons with holes, their MULTI forms and collections,
as well-known text: constructors, accessors, area, length, distance,
centroid, envelope, and DE-9IM relations (ST_Intersects, ST_Contains,
ST_Within, ST_Covers, ST_Touches, ST_Equals, ST_DWithin, MySQL's MBR
predicates), in PostGIS's and MySQL's names.

## Partitioned tables

```sql
CREATE TABLE events (id INTEGER, at DATE NOT NULL, body TEXT) PARTITION BY RANGE (at);
CREATE TABLE events_2024 PARTITION OF events FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE events_2025 PARTITION OF events FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE events_rest PARTITION OF events DEFAULT;
INSERT INTO events VALUES (1, '2024-05-01', 'a');        -- read back from events_2024 too
ALTER TABLE events DETACH PARTITION events_2024;          -- a table of its own, with its rows
DROP TABLE events_rest;                                   -- and its rows
```

PostgreSQL's declarative partitioning by RANGE (several columns,
MINVALUE and MAXVALUE), LIST (NULL included) and HASH (MODULUS and
REMAINDER), with DEFAULT partitions, ATTACH and DETACH. The partitioned
table stores every row; each partition is a view of the rows within its
bound, so writes through it are checked against the bound and writes to
the table must find a partition (23514). There is no partition pruning
to gain: queries of a partition filter the table. MySQL's PARTITION BY
clauses (RANGE, LIST, HASH, KEY, COLUMNS) are read as written and their
bounds enforced, with ALTER TABLE ... DROP and TRUNCATE PARTITION.

## Named time zones

```sql
SET TIME ZONE 'Europe/Rome';                    -- or SET timezone TO 'America/New_York'
SELECT TIMESTAMP WITH TIME ZONE '2024-07-01 12:00 Asia/Tokyo';
SELECT ts AT TIME ZONE 'America/Los_Angeles' FROM events;
SET at_time_zone = postgresql;                  -- PostgreSQL's AT TIME ZONE
SELECT created_at AT TIME ZONE 'UTC' FROM events;   -- UTC's local TIMESTAMP, as in PostgreSQL
```

Time zones may be named as in the IANA tz database. A zone's file is read
from `$TZDIR`, the build's `DSADB_TZDIR` (Nix builds pass tzdata's),
`/usr/share/zoneinfo` or `/etc/zoneinfo`, matched without regard to case
as PostgreSQL matches it, and kept for the database's life. Rules after a
file's last transition come from its POSIX TZ footer, so slim files work
for every year. A name that is no file may be a POSIX TZ string such as
`'EST5EDT,M3.2.0,M11.1.0'` or `'<+0330>-3:30'`. Names that would leave the
directory are refused without opening anything. `SET TIME ZONE`, `SET
timezone`, `set_config('TimeZone', ...)`, `RESET timezone`, a literal
ending in a zone's name, `AT TIME ZONE` and `AT LOCAL` take them, and the
server reports the zone to drivers (ParameterStatus `TimeZone`, at login
and after each change). pgjdbc's `TimeZone` startup parameter and libpq's
`PGTZ` thus work unchanged. The displacement at an instant comes from
the zone's rules. A local time in a gap or an overlap reads as
PostgreSQL's does: the displacement before a spring-forward gap and the
one after a fall-back overlap. Times of day use today's displacement.

`timestamptz_model` chooses how a `TIMESTAMP WITH TIME ZONE` reads.
`standard` (the library's default) is SQL's: in the displacement it was
given, so EXTRACT, DATE_TRUNC, TO_CHAR and casts read its local datetime
there and months move that local datetime. `postgresql` (a server's) is
PostgreSQL's timestamptz: an instant, shown, cast to text (with `+01` for
a whole hour), EXTRACTed (`TIMEZONE`, `TIMEZONE_HOUR` and
`TIMEZONE_MINUTE` the session's displacement then), truncated, formatted
and moved by months and whole days in the session's zone, a day being 23
or 25 hours across its daylight saving change. A day-time interval keeps
hours below 24 here, so `INTERVAL '24' HOUR` moves by a calendar day.
Cast or stored as a `TIME WITH TIME ZONE` it is the session's time of
day and displacement, and a `TIME WITH TIME ZONE` cast to a `TIME` keeps
the time as written, as in PostgreSQL; `standard` reads both through the
session's zone, as SQL does.

`at_time_zone` chooses what `AT TIME ZONE` means. `standard` (the
library's default) is SQL's: the same instant shown in the zone, with a
value without a zone read first in the session's. `postgresql` (a
server's) is PostgreSQL's:
`timestamptz AT TIME ZONE z` is z's local `TIMESTAMP`, and `timestamp AT
TIME ZONE z` (or a date) is the instant whose local time in z it is,
shown in the session's zone. `AT TIME ZONE` chains left to right. A
statement keeps the meaning it was prepared with; changing the setting
prepares statements again. Time literals may omit seconds
(`'12:00'`), and SET takes negative numbers
(`log_min_duration_statement = -1`).

`postgresql` also reads zone texts as PostgreSQL does. In `AT TIME
ZONE`, `timezone(z, value)` and `date_trunc(unit, value, z)` (always
PostgreSQL's), z is UTC, GMT or Z in any case, an abbreviation, a zone's
name, or a POSIX TZ string, whose hours are west of Greenwich and whose
abbreviation may be empty: `'+03'` is three hours behind UTC, `'-05:30'`
five and a half ahead, `'UTC+3'` three behind. Abbreviations are
PostgreSQL's default set's (PST, PDT, EST, CET, CEST, JST, AEST and some
sixty more), each a fixed displacement, so `'CET'` is +01:00 in July
too; they come before zones' names in literals (`'2024-07-01 12:00
PDT'`) and make_timestamptz's zone as well, and after them under
`standard`, where `'CET'` follows the zone's daylight saving time. `SET
TIME ZONE` takes a plain number as hours east (`'+3'`, `'-7'`, `'5.5'`),
shown as PostgreSQL shows the fixed zone it makes (`<+03>-03`), and any
other text as a zone's name or POSIX TZ string (`'+03:30'` three and a
half hours west). `standard` reads `'+03:30'` and its kin as ISO's,
east, everywhere. Displacements are kept to the minute, so a local mean
time of seconds (Rome's +00:49:56 before 1893) shows as +00:49 where
PostgreSQL keeps the seconds.
