# CQL

dsadb reads Cassandra's query language. Once a session sets the
language, each statement is compiled into SQL when it is prepared:
keyspaces are schemas, CQL tables are tables, and CQL, SQL, GQL and the
Document API all read and write the same rows. They also share the same
transactions, indexes, log and snapshots.

```sql
SET language = cql;
```

```sql
CREATE KEYSPACE metrics WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};
USE metrics;
CREATE TABLE readings (
    sensor int, day date, at timeuuid,
    value double, tags set<text>, notes list<text>, attrs map<text, int>,
    PRIMARY KEY ((sensor, day), at)
) WITH CLUSTERING ORDER BY (at DESC) AND comment = 'one partition per sensor and day';

INSERT INTO readings (sensor, day, at, value) VALUES (1, '2026-12-19', now(), 20.5);
UPDATE readings SET tags = tags + {'hot'}, attrs['peak'] = 3
    WHERE sensor = 1 AND day = '2026-12-19' AND at = ?;
SELECT at, value FROM readings WHERE sensor = 1 AND day = '2026-12-19' LIMIT 10;   -- newest first
SELECT sensor, day, count(*) FROM readings GROUP BY sensor, day;
SET language = sql;
SELECT avg(value) FROM metrics.readings;                                           -- the same rows
```

The shell, the server's PostgreSQL protocol, the Python module and the
C library all accept CQL text once the setting is made. Cassandra's own
drivers connect too, over [Cassandra's native protocol](#cassandras-native-protocol)
on the server's `--cql-port`. `SET`, `RESET`,
`SHOW`, `EXPLAIN` and transaction statements keep their SQL forms in
both languages. A statement prepared in one language is prepared again
if the session has since switched to the other: the same text can mean a
different statement in each. In CQL, for example, `INSERT` writes over
an existing row, while SQL refuses the duplicate key.

## What a statement means

These match Cassandra:

- **Writes.** `INSERT` writes the row whether or not it is there.
  `UPDATE` does the same for the full key it names.
- **Making rows.** An `UPDATE` that sets only nulls, or only removes
  collection elements, makes no row.
- **Conditional writes.** `IF NOT EXISTS` on `INSERT`, and `IF EXISTS`
  and `IF col = value AND ...` on `UPDATE` and `DELETE`, return one row
  with a Boolean `[applied]`.
- **Counters.** A `counter` column changes only with `c = c + n`,
  `c = c - n` or `c += n`, and starts from 0. A table with counters has
  no other non-key columns and takes no `INSERT`.
- **Collections.** Lists keep their order and duplicates. Sets are kept
  sorted and without duplicates. Maps are kept sorted by key, in the
  order of the key's type (`map<int, text>` sorts numerically). An empty
  collection is null, and a null inside a collection's literal is
  refused, as in Cassandra.
- **Collection changes.** Collections support `+` and `-`, `l = [x] + l`,
  `l[i] = v` and `m[k] = v` (null takes the key out), and
  `DELETE l[i], m[k] FROM ...`. Setting `l[i]` on a missing or null
  list fails, as in Cassandra.
- **Elements are cells.** Each element of a non-frozen list, set or map
  has its own write time and TTL: an element added with a TTL expires
  alone, the later write of an element wins, and `writetime`, `ttl`,
  `maxwritetime` and `minwritetime` read them as Cassandra 5 does
  ([write times and TTLs](#write-times-and-ttls)).
- **Row order.** Rows come back in token order. A token is computed
  as Cassandra's `Murmur3Partitioner` computes it, so `token()` gives the
  same numbers. Within a partition, rows follow its clustering order.
  `ORDER BY` can reverse that order when the partition key is restricted
  by `=` or `IN`. A `timeuuid` clustering column sorts by its time.
- **Restrictions.** A query that would have to filter needs
  `ALLOW FILTERING`. Cassandra's rules apply:
  - the partition key by `=` or `IN`;
  - clustering columns as a prefix, the last of which may be a slice
    (`c > x`, or `(c1, c2) > (x, y)`);
  - a regular column only by `=`, and only with an index on it;
  - `CONTAINS`, `CONTAINS KEY` and `m[k] = v` with an index of the
    collection's elements ([indexes](#indexes)).
- **Required keys.** `INSERT` and `UPDATE` need the full primary key.
  `DELETE` needs the partition key, plus either a clustering prefix or a
  range on clustering columns.
- **Other clauses.** `PER PARTITION LIMIT`, `SELECT DISTINCT`
  (partition key columns), `GROUP BY` (a primary key prefix with the
  whole partition key), `count`, `min`, `max`, `sum`, `avg`,
  `CONTAINS` and `CONTAINS KEY`.
- **Functions.** `token`, `now`, `uuid`, `toTimestamp`, `toDate`,
  `toUnixTimestamp`, `dateOf`, `minTimeuuid`, `maxTimeuuid`,
  `currentTimestamp`, `currentDate`, `currentTime`, `currentTimeUUID`
  (and Cassandra 5's names for them: `to_timestamp`, `current_date` and
  so on), `similarity_cosine`, `similarity_euclidean`,
  `similarity_dot_product`, `CAST`, the blob conversions, Cassandra 5's
  math, collection and masking functions, and the operators `+ - * / %`
  ([operators and functions](#operators-and-functions)). Timestamps may
  be strings or milliseconds since 1970. A function's column is named as
  Cassandra names it: `system.totimestamp(system.now())`,
  `cast(n as text)`, `at + 1mo`.
- **Batches.** `BEGIN [UNLOGGED | COUNTER] BATCH ... APPLY BATCH` is
  atomic. Its statements apply in the order written.
- **Bind markers.** `?` and named markers (`:name`) work anywhere a
  value can go, including `IN ?` and `LIMIT ?`. Each marker has the name
  Cassandra gives it: the column it binds (`id`), `in(id)`, `[limit]`,
  `[per_partition_limit]` or `partition key token`. From Python, a `list`
  binds a list, a `set` binds a set, and a `dict` binds a map.
- **System tables.** `system.local`, `system.peers`, `system.peers_v2`,
  and `system_schema`'s `keyspaces`, `tables`, `columns` and `indexes`
  describe the database as a one-node Cassandra cluster would: one token
  owns the ring, every keyspace replicates as `SimpleStrategy` with one
  replica, and the schema version changes with the schema. Their rows come
  from the catalog, `system_schema.types`, `views`, `functions` and
  `aggregates` included. `system_schema.triggers` is empty, as is
  `system_virtual_schema`.
- **Tuples and user types.** `tuple<...>` and `CREATE TYPE`, frozen or
  not, in columns, in lists and as map values;
  [tuples and user types](#tuples-and-user-types) has the details.
- **Static columns.** A `STATIC` column holds one value for its
  partition: written by the partition key alone or beside a row, read
  with each of the partition's rows, and alone while it is set and the
  partition has no rows; [static columns](#static-columns) has the
  details.
- **Materialized views** and **indexes of collections**: see
  [materialized views](#materialized-views) and [indexes](#indexes).
- **Durations and vectors.** `duration` with every form Cassandra reads
  and the text it writes, timestamps and dates moved by durations;
  `vector<float, n>` and `vector<double, n>` with Cassandra 5's
  similarity functions and `ORDER BY ... ANN OF` on a vector index:
  [durations](#durations) and [vectors](#vectors).
- **User-defined functions and aggregates.** `CREATE FUNCTION ...
  LANGUAGE java` and `CREATE AGGREGATE`, called like Cassandra's own
  functions: [user-defined functions](#user-defined-functions-and-aggregates).
- **DESCRIBE.** `DESCRIBE KEYSPACES`, `TABLES`, `TYPES`, `FUNCTIONS`,
  `AGGREGATES`, `CLUSTER`, `SCHEMA`, `KEYSPACE ks`, `TABLE t`, `TYPE t`,
  `FUNCTION f`, `AGGREGATE a`, `INDEX i`, `MATERIALIZED VIEW v` and
  `DESCRIBE name` answer as Cassandra 4's server does: names, or the
  statements that make the objects again (a keyspace's types, functions
  and aggregates before its tables, a table's indexes and views after
  it), which cqlsh prints.

These differ from Cassandra, because a dsadb row keeps one write time
per cell, not a set of timestamped cells
([write times and TTLs](#write-times-and-ttls) has the rest):

- A row an `UPDATE` made stays when its cells are later set to null.
- Two statements of one `BATCH` that touch the same row apply in
  sequence, so the last one counts. In Cassandra, the delete would win
  regardless of order.
- A failed conditional write returns `[applied]` only, without the
  current row.
- Writes go through dsadb's transactions, so they are isolated.
  `SERIAL` and `LOCAL_SERIAL` consistency levels do not apply here.

Not supported, with an error that says so: `frozen`
collections nested in collections, sets of tuples or user types, tuples
and user types in a primary key or as a map's key, static counters and,
on tables with static columns, conditional statements, `INSERT JSON`,
`DELETE ... USING TIMESTAMP` and `IN ?` on the key; materialized views
of tables with static columns, aggregates of collections, roles,
`SELECT JSON` of the system tables, `writetime` and `ttl` of a
non-frozen user type, and a bind marker for a `BATCH`'s own timestamp.
Bind markers in a `BEGIN BATCH` text are the
batch's parameters, in order, as in a protocol `BATCH`. A `double` or
`float` holds finite numbers: SQL's `DOUBLE PRECISION` has no NaN or
infinities. A `decimal` keeps 38 digits, 18 of them after the point; a
`time` keeps microseconds.

### Write times and TTLs

Every cell a CQL write touches carries its write time, in microseconds,
and may carry a TTL. The later write of a cell wins, whichever arrives
first, as Cassandra resolves them:

```sql
INSERT INTO sessions (id, data) VALUES (?, ?) USING TTL 86400;
UPDATE sessions USING TTL 3600 AND TIMESTAMP 1766140800000000 SET data = ? WHERE id = ?;
SELECT data, writetime(data), ttl(data) FROM sessions WHERE id = ?;
DELETE data FROM sessions USING TIMESTAMP 1766140800000001 WHERE id = ?;
BEGIN BATCH USING TIMESTAMP 1766140800000002 ... APPLY BATCH;
CREATE TABLE cache (k text PRIMARY KEY, v blob) WITH default_time_to_live = 600;
```

- **Times.** A write's time is its `USING TIMESTAMP`, else its batch's,
  else the timestamp the driver sends with the statement (Cassandra's
  drivers send one by default), else the server's clock. A write older
  than a cell's last write leaves that cell alone. `writetime(col)` is a
  cell's time and `ttl(col)` the seconds its TTL has left; both are null
  for a null cell.
- **Expiry.** A cell whose TTL has run out reads as null, in results,
  conditions, filters and the current values that collection and
  `IF` updates read. A row whose marker (an `INSERT`'s) and cells have
  all expired is gone: `INSERT ... IF NOT EXISTS` writes over it.
  `USING TTL 0` writes without one; `default_time_to_live` is the TTL of
  the writes that give none, and `ALTER TABLE ... WITH
  default_time_to_live = n` changes it.
- **Deletions at a time.** `DELETE ... USING TIMESTAMP t` deletes the
  cells written at or before `t`; a row with nothing written after `t`
  goes.
- **Where the times are kept.** A CQL table keeps them in two hidden
  system columns, `.cql` and `.ttl`, which SQL can name. The table is a
  SQL table `WITH (write_times = on[, default_time_to_live = n])`, as
  `SHOW CREATE TABLE` and dumps write it. SQL statements read and write
  the stored values: an expired cell stays until `VACUUM` removes it,
  and rows and cells a SQL statement writes carry no time. Tables made
  by SQL without `write_times` take no `USING TTL` or `USING TIMESTAMP`.
- **Elements.** Each element of a non-frozen collection is a cell of its
  own. `s = s + {x}`, `l = l + [x]`, `l = [x] + l`, `l[i] = v`,
  `m[k] = v` and `m = m + {k: v}` write the elements they name at the
  write's time and with its TTL; `-`, `DELETE l[i]` and `DELETE m[k]`
  take them out. An element whose last write is later than the write
  stays as it is, and `DELETE s ... USING TIMESTAMP t` (or the row's)
  takes out the elements written at or before `t`. An element whose TTL
  has run out is gone from reads, filters, `IF` conditions and the list
  that `l[i]` counts, and a row whose last live cell was such an
  element goes with it. A value set whole (`INSERT`, `s = {...}`) is
  one write of all its elements.

  ```sql
  UPDATE sessions USING TTL 600 SET tokens = tokens + {'a1'} WHERE id = ?;
  SELECT writetime(tokens), ttl(tokens), maxwritetime(tokens) FROM sessions WHERE id = ?;
  ```

  `writetime(c)` and `ttl(c)` of a non-frozen collection are lists, a
  `list<bigint>` and a `list<int>` with an entry for each live element
  in the collection's order (null for an element without a TTL), and
  `maxwritetime(c)` and `minwritetime(c)` the latest and earliest
  write. Of any other column they are its `writetime`. The elements'
  times follow the row's cells in `.cql`; a SQL statement that writes a
  collection gives its elements the collection's time and TTL.
- **Differences.** A collection set whole at an older time than its last
  write (of any of its elements) stays as it is, where Cassandra keeps
  the elements written after it and adds the others. A non-frozen user
  type is one cell. A deletion leaves no tombstone once its row or element is
  gone, so a later write with an older time is not shadowed; `VACUUM`
  forgets the times of deleted and expired cells the same way.

### Tuples and user types

```sql
CREATE TYPE address (street text, city text, zip int, phones set<text>);
CREATE TABLE people (id int PRIMARY KEY, home frozen<address>, work address,
                     at tuple<double, double>, past list<frozen<address>>,
                     visits map<text, frozen<tuple<date, int>>>);
INSERT INTO people (id, home, at) VALUES (1, {street: 'Main', city: 'Rome'}, (41.9, 12.5));
UPDATE people SET work.city = 'Milan', past = past + [{city: 'Turin'}] WHERE id = 1;
SELECT home.city, work, at FROM people WHERE id = 1;
DELETE work.city FROM people WHERE id = 1;
ALTER TYPE address ADD country text;
ALTER TYPE address RENAME zip TO postcode;
```

A tuple takes a literal `(v, ...)` and is always frozen, as in
Cassandra. A user type takes `{field: v, ...}`; the fields it leaves out
are null. `col.field` reads a field, as a column named `col.field`, and
a non-frozen user type's fields are written and deleted one at a time.
Both bind from the protocol in their binary forms, and Cassandra's
drivers read them back as their own tuples and user types (the Python
driver's classes registered with `register_user_type` too). `toJson`,
`fromJson`, `SELECT JSON` and `INSERT JSON` write and read a user type as
an object by its fields' names, a tuple as an array. A field added with
`ALTER TYPE ... ADD` is null in the values written before it, and a
field renamed keeps its values. `DROP TYPE` is refused while a table or
another type uses the type.

Where they are kept: a user type is a domain of the keyspace, named
`cql udt name`, over `TEXT`, whose check holds its fields
(`cql_udt(VALUE, 'street text, city text, ...')`), so dumps and
snapshots keep it as they keep any domain. A value is the JSON array of
its fields in their order (a user type's trailing nulls left out), each
as a map's values are kept; one value has one text, so equality, `IF`
conditions and filters compare them as Cassandra does. A tuple's column,
a frozen user type's and a collection of them is of a domain whose check
holds the CQL type (`cql_typed(VALUE, 'frozen<address>')`). As with
collections, a non-frozen user type is one cell for write times and
TTLs (`maxwritetime` and `minwritetime` read its time), and its field
updates are written as the whole value.

### Static columns

```sql
CREATE TABLE board (team int, at timestamp, score int STATIC, motto text STATIC, note text,
                    PRIMARY KEY (team, at));
INSERT INTO board (team, score) VALUES (1, 0);                  -- the partition's static columns alone
INSERT INTO board (team, at, note, score) VALUES (1, '2026-12-27', 'a goal', 1);
UPDATE board SET motto = 'onward' WHERE team = 1;               -- by the partition key alone
SELECT at, score, motto, note FROM board WHERE team = 1;        -- each row with the static columns
SELECT DISTINCT team, score FROM board;
DELETE score FROM board WHERE team = 1;
ALTER TABLE board ADD coach text STATIC;
```

As in Cassandra: an `INSERT` with the partition key and static columns
only writes them alone; `UPDATE` and `DELETE` of static columns alone
take the partition key alone, and refuse clustering columns; deleting a
row leaves the static columns, deleting the partition takes them. A
partition with no live rows reads as one row of its static columns, its
other columns null, while one of them is set and no clustering or other
column is restricted. `SELECT *` gives the key, the static columns, then
the others, each by name; `SELECT DISTINCT` takes static columns beside
the partition key; `system_schema.columns` gives them as `static` and
`DESCRIBE` writes them so. They take TTLs and write times as any other
cell.

Where they are kept: a table with static columns has a second table,
`"name static"`, keyed by the partition key, holding the static columns
and their write times, and a row for each of the table's partitions. A
read joins each of its rows with the partition's live rows (a lateral
join, one probe of the partition key's index each); a write to both is
one block, its markers still in the statement's order. A trigger on
the table, `"name static key"`, gives each new partition its row there,
for rows SQL writes too. `DROP`, `TRUNCATE`, `RENAME` of a key column
and a default TTL keep the two tables together. On a thousand
partitions of ten rows here, a partition read took 9 µs with static
columns and 6 µs without, and a row's `INSERT` 12 µs and 2 µs.

### JSON

```sql
INSERT INTO readings JSON '{"sensor": 1, "day": "2026-12-19", "at": "50554d6e-29bb-11e5-b345-feff819cdc9f",
                            "value": 20.5, "tags": ["hot"]}';
INSERT INTO readings JSON ? DEFAULT UNSET;          -- members left out keep their values
SELECT JSON sensor, value, tags FROM readings WHERE sensor = 1 AND day = '2026-12-19';
-- {"sensor": 1, "value": 20.5, "tags": ["hot"]}
UPDATE readings SET tags = fromJson('["cold", "dry"]') WHERE sensor = 1 AND day = '2026-12-19' AND at = ?;
SELECT toJson(tags) FROM readings WHERE sensor = 1 AND day = '2026-12-19';
```

`SELECT JSON` answers one text column, `[json]`, with a JSON object per
row; its members are named as the result's columns are: a column or an
alias, in double quotes when it is not a lower-case name (`"\"Name\""`),
and a function's text with `system.` before a native function
(`system.tojson(tags)`). `toJson()` writes a value as Cassandra does:
numbers as numbers, blobs as `"0x..."`, timestamps as
`"2026-12-19 12:30:15.250Z"` (UTC), times with nine digits of fraction,
lists and sets as arrays, maps as objects whose keys are strings.

`INSERT JSON` takes a string or a bind marker (named `[json]`, as
Cassandra names it). Its object's members name columns as Cassandra
reads them: a quoted member name (`"\"Name\""`) exactly, others in
lower case. A member naming no column is an error, and so is a key
column left out. Columns the object leaves out become null (`DEFAULT
NULL`, the default) or keep their values (`DEFAULT UNSET`). Values are
read as `fromJson()` reads them: integers as numbers or strings of
digits, decimals and floats as numbers or strings, booleans as `true`
and `false` or their strings, blobs as `"0x..."`, timestamps as strings
or milliseconds, and collections as arrays and objects or strings of
JSON holding them. A null inside a collection is an error, as in
Cassandra.

A literal object is read when the statement is compiled, so its
members choose the columns written. A marker's object is read as the
statement runs, by `cql_json_field()` (below) from a one-row table of
the marker; with `DEFAULT UNSET` the statement is a `MERGE` whose
update keeps the columns the object does not name.

### Materialized views

```sql
CREATE TABLE users (id int PRIMARY KEY, email text, name text, team int);
CREATE MATERIALIZED VIEW users_by_email AS
    SELECT * FROM users
    WHERE email IS NOT NULL AND id IS NOT NULL
    PRIMARY KEY (email, id);
CREATE MATERIALIZED VIEW team_members AS
    SELECT name FROM users
    WHERE team IS NOT NULL AND id IS NOT NULL AND team > 0
    PRIMARY KEY (team, id) WITH CLUSTERING ORDER BY (id DESC);
SELECT id, name FROM users_by_email WHERE email = 'ada@example.com';
```

A view holds its base table's rows that meet its `WHERE`, keyed by its
own primary key, and is read as a table is, with its own partitions and
clustering order. Cassandra's rules apply: the view's primary key has
every column of the base's and at most one other, each of them
restricted by `IS NOT NULL`; the `WHERE` may also compare columns with
literals (`=`, `IN`, ranges); the select list names columns (`*` for
all of them, the key's always in), without functions or aliases. Writes
go to the base: a write to the view, `TRUNCATE` of it and an index on
it are refused, as is dropping the base while a view reads it.
`ALTER MATERIALIZED VIEW v WITH ...` takes the options (a default TTL
is refused, as in Cassandra) and `DROP MATERIALIZED VIEW` drops it.
`system_schema.views` and `DESCRIBE` give them back; drivers read them
into their schema metadata (the Python driver's `KeyspaceMetadata.views`).

Every change to the base keeps its views in the change's own
statement, whoever makes it: CQL's writes, batches and conditional
writes, and SQL's or another language's statements on the same rows.
The view's cells keep the base's write times and TTLs, so `writetime`
and `ttl` read the same and a cell expires in both at once.

These differ from Cassandra: a view is kept in the same transaction as
its base (Cassandra's are eventually consistent); a table with views
keeps its columns (`ALTER TABLE ... ADD`, `DROP` and `RENAME` are
refused until its views are dropped); and a view's row is there while
it has a live cell of its own or the base row's `INSERT` marker, so a
base row kept alive only by a TTL'd column the view leaves out reads as
gone in the view once its own cells have expired.

Where they are kept: a view is an [incremental materialized
view](sql.md#incremental-materialized-views) of the base, with a
primary key and a key layout as a table's
(`CREATE INCREMENTAL MATERIALIZED VIEW ks.v WITH (primary_key = '(email,
id)', cql_view = 'email IS NOT NULL AND id IS NOT NULL') AS SELECT email,
id, name, team, ".cql", ".ttl" FROM ks.users WHERE ...`), its rows
carrying the base's cell times, and an index on its partition key when
it has clustering columns. Dumps write it so. Here, with one view, a
base row's `INSERT` took 5.5 µs against 2.3 µs without it, an `UPDATE`
that moves the row in the view 11 µs against 6 µs, and a read of one of
the view's partitions 2.5 µs.

### Durations

```sql
CREATE TABLE trips (id int PRIMARY KEY, took duration, at timestamp);
INSERT INTO trips (id, took, at) VALUES (1, 1h30m, '2026-01-31 08:00:00');
INSERT INTO trips (id, took) VALUES (2, P1Y2M3DT4H);            -- ISO 8601; P2W and P0001-02-03T04:05:06 too
SELECT at + 1mo, at - 2d FROM trips WHERE id = 1;               -- 2026-02-28 08:00, 2026-01-29 08:00
```

A duration reads in each of Cassandra's forms: units in their order
(`y`, `mo`, `w`, `d`, `h`, `m`, `s`, `ms`, `us` or `µs`, `ns`, in any
case), ISO 8601's `P1Y2M3DT4H5M6S` and `P2W`, and its alternative
`P0001-02-03T04:05:06`, each with a leading `-` for a negative one, as a
literal, a string or a marker. It is kept and read back as Cassandra
writes it: `90m` is `1h30m`, `-P2W` is `-14d`, and none at all is the
empty text. Months and days are counted to 2,147,483,647 and
nanoseconds to 9,223,372,036,854,775,807; past them, a unit given twice
or out of its order, the error is Cassandra's ("Invalid duration. The
hours are specified multiple times").

`at + 1mo` and `day - 2d`, a timestamp or date and a duration literal,
move a time as Cassandra 4 does, in selectors and in `WHERE`: months on
the calendar (January 31 and
a month are February 28), then days, then the nanoseconds as whole
milliseconds, toward zero. A date takes whole days only. A duration is
no key, no set's element and no map's key, and is compared by `=` alone,
as in Cassandra. Over the protocol a duration is its three vints, and
the driver's `Duration`; `toJson` and `SELECT JSON` write its text.

### Vectors

```sql
CREATE TABLE docs (id int PRIMARY KEY, body text, emb vector<float, 3>);
INSERT INTO docs (id, body, emb) VALUES (1, 'a', [0.1, 0.2, 0.3]);
CREATE CUSTOM INDEX ON docs (emb) USING 'StorageAttachedIndex'
    WITH OPTIONS = {'similarity_function': 'dot_product'};   -- cosine unless named
SELECT id, similarity_dot_product(emb, [1, 0, 0]) FROM docs ORDER BY emb ANN OF [1, 0, 0] LIMIT 10;
```

`vector<float, n>` and `vector<double, n>` hold exactly n numbers. A
float vector keeps each as a float, rounded as Cassandra's would be, in
literals, markers, `INSERT JSON` and `fromJson` alike. A vector of
another scalar (`vector<int, 3>`, `vector<text, 2>`, `vector<duration,
2>`) holds n values of it, none null, as Cassandra 5's vectors do; the
similarity functions and vector indexes take vectors of floats (and of
doubles, here). Vectors of collections, tuples, user types and vectors
are not supported. Another count
fails with Cassandra's message ("Invalid vector literal for emb of type
vector<float, 3>; expected 3 elements, but given 2"). The similarity
functions give Cassandra 5's floats: cosine as `(1 + cos) / 2`,
euclidean as `1 / (1 + d²)` and dot product as `(1 + a·b) / 2`.

`ORDER BY emb ANN OF v LIMIT n` reads a vector index: an HNSW graph
(`USING hnsw` in SQL) built for the index's similarity, its rows those
that have a vector, nearest first. As in Cassandra, it needs the index
and a `LIMIT` of at most 1,000, and takes no `PER PARTITION LIMIT`,
`DISTINCT` or `GROUP BY`. The index is `CUSTOM` in
`system_schema.indexes`, with the options Cassandra 5 keeps
(`class_name`, `target` and a similarity other than cosine), and
`DESCRIBE` writes it back. Over the protocol a vector is Cassandra 5's
`VectorType`: its elements' bytes one after another, each of a type
whose size is not fixed (text, blob, varint, decimal, inet, date, time,
smallint, tinyint, duration) after its length as an unsigned vint; the
driver's list.

### Operators and functions

```sql
SELECT n + 1, price * qty, -n, (a + b) % 7, name + ' ' + surname, at + took FROM t;
SELECT abs(n), exp(x), log(x), log10(x), round(x) FROM t;
SELECT map_keys(attrs), map_values(attrs), collection_count(tags), collection_max(scores),
       collection_sum(scores), collection_avg(scores) FROM readings;
SELECT k FROM t WHERE k = 2 * 3;
```

The operators are Cassandra 4's: `-` before a term, then `*`, `/` and
`%`, then `+` and `-`, each left to right, with parentheses. Two numbers
give the type of Cassandra's table: the wider of the two, a `float`,
`double` or `decimal` when either is one (`int + float` is a `float`,
`bigint + float` a `double`, `varint + float` a `decimal`). An integer's
division goes toward zero and its remainder has the dividend's sign, as
in Java. A timestamp or date and a duration (a literal, a marker or, in
a selector, a column) give the time moved; text and text, their
concatenation. A value's terms are values (an `UPDATE`'s
`l = [1] + l` is still a prepend), and a selector's may name columns.

Cassandra 5's math gives the argument's type: `abs`, `exp`, `log`,
`log10` and `round`, an integer's exponential and logarithms truncated
toward zero as Java's casts leave them, a `float`'s and `double`'s
`round` half up as `Math.round`, a `decimal`'s `HALF_UP`. Its collection
functions: `map_keys` (a set), `map_values` (a list in the keys' order),
`collection_count` of any collection, `collection_min` and
`collection_max` of a list or set, and `collection_sum` and
`collection_avg` of numbers, in the elements' type: an `int`'s sum wraps
around as Java's does and its average truncates, a `float`'s adds in
floats. A function of no collection is null.

Where Java would overflow an `int`, divide by zero or take the logarithm
of 0, SQL stops the statement with an error here, since its integers
do not wrap and its doubles are finite.

```sql
SELECT intAsBlob(n), blobAsText(b), bigint_as_blob(3) FROM t;          -- 0x0000000000000003
SELECT mask_inner(email, 1, null), mask_outer(name, 2, 1, '#'), mask_hash(name, 'SHA-512'),
       mask_default(phone), mask_replace(salary, -1), mask_null(notes) FROM people;
```

The blob conversions, `typeAsBlob` and `blobAsType` (or `type_as_blob`
and `blob_as_type`) for every scalar type, give a value's bytes as
Cassandra serializes them and read them back: an `int`'s four bytes, a
`varint`'s shortest two's complement, a `decimal`'s scale and unscaled
value (its fewest digits after the point), a `duration`'s vints. Bytes
that are no value of the type are refused with Cassandra's message ("In
call to function system.blobasint, value 0x01 is not a valid binary
representation for type int"), and so is an argument of another type.

The masking functions are Cassandra 5's: `mask_null`; `mask_default`, a
fixed value of the type (`****`, 0, false, the empty blob, the zero
UUID, the epoch, a vector of them); `mask_replace(v, r)`;
`mask_inner(text, begin, end [, padding])`, the first `begin` and last
`end` characters kept and the rest padded (`*` unless named), and
`mask_outer`, the reverse; `mask_hash(v [, algorithm])`, the digest of
the value's bytes by `SHA-256` or `MD5`, `SHA-1`, `SHA-384` and
`SHA-512`. A null stays null.

### User-defined functions and aggregates

```sql
CREATE FUNCTION ks.fact(n int) RETURNS NULL ON NULL INPUT RETURNS bigint LANGUAGE java
AS $$ long r = 1; for (int i = 2; i <= n; i++) r *= i; return r; $$;

CREATE FUNCTION avg_state(state tuple<int, bigint>, val int) CALLED ON NULL INPUT
RETURNS tuple<int, bigint> LANGUAGE java
AS $$ if (val != null) { state.setInt(0, state.getInt(0) + 1);
      state.setLong(1, state.getLong(1) + val.intValue()); } return state; $$;
CREATE FUNCTION avg_final(state tuple<int, bigint>) CALLED ON NULL INPUT RETURNS double LANGUAGE java
AS $$ return state.getInt(0) == 0 ? null : Double.valueOf((double) state.getLong(1) / state.getInt(0)); $$;
CREATE AGGREGATE average(int) SFUNC avg_state STYPE tuple<int, bigint> FINALFUNC avg_final INITCOND (0, 0);

SELECT fact(n), ks.fact(3), average(v) FROM readings WHERE sensor = 7;
```

A function's Java is compiled when the function is made, into SQL/PSM:
dsadb runs no JVM. The Java is the part UDFs are written in: blocks,
`if`, `while`, `do`, `for` and for-each over a list, a set, a map's
`keySet()`, `values()` or `entrySet()`, `break`, `continue`, `return`
and `throw`, local variables, assignments with `+=` and the other
compound operators, `++` and `--`, the ternary and casts; the methods of
`String`, the boxed numbers, `BigDecimal`, `BigInteger`, `List`, `Set`,
`Map`, `Map.Entry`, `TupleValue` and `UDTValue`, `Math`'s and the boxed
types' static methods, and `udfContext`'s factories
(`newReturnTupleValue()`, `newArgUDTValue("arg")`, ...). An `int`'s
division goes toward zero, a `String` and a number concatenate as in
Java, and Java's rule of reachable code applies: a body whose end can be
reached without a `return` is refused ("This method must return a result
of type Integer"), and so is a statement after a `return` ("Line 2:
Unreachable code"). Java that is not in that part is refused when the
function is made, as Cassandra refuses Java that does not compile:
"Java source compilation failed: Line 1: ...". Other languages get
Cassandra 5's refusal.

A call is resolved as Cassandra resolves one: a name alone is the
current keyspace's, `ks.name` another's; of overloads, the one whose
argument types the call's match ("Ambiguous call" otherwise), each
argument typed by its parameter. `RETURNS NULL ON NULL INPUT` gives null
for a null argument without running the body; an empty list or set is
null, as Cassandra keeps it. A `throw` stops the statement with
Cassandra's message, "execution of 'ks.f[int]' failed:
java.lang.IllegalStateException: ...", which a driver reads as its
`FunctionFailure`, with the keyspace, function and argument types.

An aggregate folds the rows in the order Cassandra reads them (by
token, then each partition's clustering order), one call of its state
function a row from `INITCOND` (or null), skipping a row with a null
argument when the state function `RETURNS NULL ON NULL INPUT`, then its
`FINALFUNC`; with `GROUP BY`, each group. It may sit beside native
aggregates and `count(*)`.

`CREATE OR REPLACE`, `IF NOT EXISTS`, `DROP FUNCTION f [(types)]` and
`DROP AGGREGATE` check what Cassandra checks, with its messages: a
replaced function keeps its return type and `ON NULL INPUT`, an
aggregate's state and final functions must exist and stay while it does,
and a `DROP` of an overloaded name names its types. The functions are
`system_schema.functions` and `aggregates` rows, `DESCRIBE FUNCTION`s
and schema changes of `FUNCTION` and `AGGREGATE` on the wire, so a
driver's metadata has them. They are SQL functions of the keyspace's
schema that keep their Java, so they survive a reopened database and a
dump.

Where Java's `int` would wrap around, SQL stops the statement with an
error here; a null where Java would throw `NullPointerException`
(arithmetic on a null argument of a `CALLED ON NULL INPUT` function) is
null here.

### Indexes

```sql
CREATE INDEX ON users (team);                 -- a column: team = 3
CREATE INDEX ON readings (tags);              -- a set's or list's values: tags CONTAINS 'hot'
CREATE INDEX ON readings (keys(attrs));       -- a map's keys: attrs CONTAINS KEY 'peak'
CREATE INDEX ON readings (values(attrs));     -- its values: attrs CONTAINS 3
CREATE INDEX ON readings (entries(attrs));    -- its entries: attrs['peak'] = 3
CREATE INDEX ON places (full(home));          -- a frozen collection whole: home = {...}
```

A query that restricts a regular column by `=`, or a collection by
`CONTAINS`, `CONTAINS KEY` or `m[k] = v`, needs an index of that kind
on it, or `ALLOW FILTERING` (a restriction of another column too, as in
Cassandra). `CUSTOM` indexes (SASI's, SAI's) are the same indexes here.
An index without a name is called `table_column_idx`, then
`table_column_idx_1` and so on; one of the same target as another is
refused (with `IF NOT EXISTS`, nothing happens). `system_schema.indexes`
gives each its target as Cassandra does: `team`, `values(tags)`,
`keys(attrs)`, `entries(attrs)`, `full(home)`.

Where they are kept: an index of a column is an index of it. An index of
a collection's elements is a JSONB index (`USING GIN`) of the
expression `CAST(cql_terms(col, mode) AS JSONB)`: a JSON array with a
string for each element, key or entry (`cql_terms` and `cql_term`,
under [functions](#functions)), and the query's term looked up there
(`jsonb_exists`), exactly, before the live elements are tested for a
row with TTLs. A `CONTAINS` of one value among 50,000 rows took 1.5 µs
for each row it found here.

## Tables, as SQL sees them

```sql
CREATE TABLE metrics.readings (
  "sensor" INTEGER NOT NULL, "day" DATE NOT NULL, "at" metrics.cql_timeuuid NOT NULL,
  "value" DOUBLE PRECISION, "tags" metrics."set<text>", "notes" metrics."list<text>",
  "attrs" metrics."map<text, int>",
  PRIMARY KEY ("sensor", "day", "at")
) WITH (partition_key = '("sensor", "day")', clustering_order = '("at" DESC)');
CREATE INDEX "readings_partition_key" ON metrics.readings ("sensor", "day");
```

The primary key lists the partition key, then the clustering columns.
The table's key layout records how many columns form the partition key
and which clustering columns descend. It is plain SQL: any table can
have a key layout (`WITH (partition_key = ..., clustering_order = ...)`
when it is created), and dumps write it back. A table with clustering
columns gets an index on its partition key, so a partition is read with
one probe.

CQL types that SQL spells differently are domains in the keyspace, named
after the CQL type:

| CQL | SQL |
| --- | --- |
| `int`, `bigint`, `smallint`, `text`/`varchar`, `boolean`, `double`, `date`, `blob` | the SQL type of that name |
| `decimal` | `DECIMAL(38, 18)` |
| `time`, `timestamp` | `TIME(6)`, `TIMESTAMP(3) WITH TIME ZONE` |
| `counter`, `float`, `varint`, `inet` | domains `cql_counter` (`BIGINT`), `cql_float` (`REAL`), `cql_varint` (`DECIMAL(38, 0)`), `cql_inet` |
| `ascii`, `tinyint`, `uuid`, `timeuuid` | domains whose checks are Cassandra's: ASCII only, -128 to 127, 36 characters, version 1 |
| `list<t>`, `set<t>` | domains over `t ARRAY` and `t MULTISET` |
| `map<k, v>` | a domain over `TEXT` holding a JSON object |
| `tuple<...>`, `frozen<t>` of a user type | domains over `TEXT` holding a JSON array |
| a user type `t` | the domain `cql udt t` over `TEXT`, holding a JSON array of its fields |
| `list<frozen<t>>`, `map<k, frozen<t>>` of tuples and user types | domains over `TEXT ARRAY` and `TEXT` |
| `duration` | a domain over `TEXT` holding Cassandra's text of it (`cql_duration`) |
| `vector<float, n>`, `vector<double, n>` | domains over `VECTOR(n)` of n elements |
| `vector<t, n>` of another scalar | domains over `t ARRAY` of n elements |

A table made in SQL is read by CQL too. Its partition key is its first
key column unless it has a key layout, and its columns' types are
read from their SQL types. A table with static columns keeps them in
`"name static"` ([static columns](#static-columns)).

## Functions

The functions behind tokens, timeuuids and collection changes can also be
called from SQL:

```sql
SELECT cql_token('int,text', 1, 'a');                    -- Cassandra's token of the partition key (1, 'a')
SELECT cql_timeuuid(), cql_uuid_timestamp(cql_timeuuid());
SELECT cql_add(ARRAY[1, 2], ARRAY[3], 'a'), cql_remove(ARRAY[1, 2, 1], ARRAY[1]);
SELECT cql_map_put('{"a":1}', 'b', 2, FALSE);            -- {"a":1,"b":2}
SELECT cql_to_json(ARRAY[1, 2], 'list<int>');             -- [1, 2]
SELECT cql_from_json(CAST(NULL AS INTEGER ARRAY), '["3", 1]', 'list<int>');
SELECT cql_json_field(CAST(NULL AS DATE), '{"Day": "2026-12-19"}', 'day', 'date', 0);
SELECT cql_compose('tuple<int, text>', 1, 'a');          -- [1, "a"]
SELECT cql_part(CAST(NULL AS TEXT), '[1, "a"]', 'tuple<int, text>', 1);   -- a
```

`cql_terms(c, mode)` gives an index of elements its terms: a list's or
set's values (mode 1), a map's values (1), keys (2) or entries (3), as a
JSON array of strings, 4 added when the values are tuples or user types;
`cql_term(v, mode [, value])` the term of one of them:

```sql
SELECT cql_terms('{"a":1,"b":2}', 3);                     -- ["[\"a\",1]","[\"b\",2]"]
SELECT jsonb_exists(CAST(cql_terms(tags, 1) AS JSONB), cql_term('hot', 1)) FROM readings;
```

The functions that read and write tuples and user types take the type
spelled out, a user type as `udt<keyspace.name, field type, ...>`:
`cql_compose`, `cql_canonical` (a value in its one form), `cql_part`, and
`cql_part_set` (a field set).

`cql_duration(text)` gives a duration's text as Cassandra writes it, or
Cassandra's error; `cql_duration_add(t, d, sign)` moves a timestamp or
date by one; `cql_vector(v, n, is_float)` checks a vector's count and
rounds a float vector's elements:

```sql
SELECT cql_duration('P1DT90M');                                   -- 1d1h30m
SELECT cql_duration_add(TIMESTAMP '2026-01-31 00:00:00', '1mo', 1);   -- 2026-02-28
```

`cql_token` gives Cassandra's tokens: for the int keys 1 to 5 they are
-4069959284402364209, -3248873570005575792, 9010454139840013625,
-2729420104000364805 and -7509452495886106294.

## Performance

A partition read is one probe of the partition key index, followed by a
sort of the partition's rows. A full-key read, `INSERT`, `UPDATE` (a
`MERGE` that probes the primary key) and `DELETE` each take a few
microseconds; see [joins on composite keys](performance.md#joins-on-composite-unique-keys).
A scan of the whole table sorts by token.

Over the protocol, on two cores, one connection from a Python client
gets about 180,000 pipelined prepared point reads a second, and a
50,000-row table read whole (four columns, one frame) takes about 30 ms.
Values are encoded by a codec read once per column, and doubles travel
from the engine's binary64 values with no text between.

## Cassandra's native protocol

```sh
dsadb ./data --serve --cql-port 9042        # PostgreSQL's protocol on 5432, Cassandra's on 9042
```

```python
import uuid
from cassandra.cluster import Cluster       # DataStax's driver, with its default settings
session = Cluster(["127.0.0.1"]).connect()
session.execute("CREATE KEYSPACE app WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
session.set_keyspace("app")
session.execute("CREATE TABLE users (id uuid PRIMARY KEY, name text, tags set<text>)")
insert = session.prepare("INSERT INTO users (id, name, tags) VALUES (?, ?, ?)")
session.execute(insert, {"id": uuid.uuid4(), "name": "ann", "tags": {"a"}})
for row in session.execute("SELECT * FROM users"):     # paged, fetch_size rows at a time
    print(row.name)
```

`cqlsh 127.0.0.1 9042` connects too, and its `DESCRIBE` works.

The server speaks version 4 of Cassandra's protocol on `--cql-port`, in
the same loop as its PostgreSQL connections. Each connection has a
session of its own whose language is CQL. A statement commits on its
own, as in Cassandra, and a `BATCH` runs in one transaction: all of it
or none. A statement waits for a row another connection's transaction
holds, as a PostgreSQL connection's would, and its reply waits for
synchronous standbys. The connection shows in `pg_stat_activity` with its
driver's name as its application.

- **Requests.** `OPTIONS`, `STARTUP`, `AUTH_RESPONSE`, `REGISTER`,
  `QUERY`, `PREPARE`, `EXECUTE` and `BATCH`. Results are `Void`, `Rows`,
  `Set_keyspace`, `Prepared` and `Schema_change`.
- **Values.** Every CQL type above travels in Cassandra's binary form.
  Markers are typed and named as Cassandra types and names them, so a
  driver binds a `dict` by name. Values sent with names (the names flag)
  bind each marker of the name.
- **Paging.** Rows come in pages of the size a driver asks for. The rest
  of a result waits on its connection: up to eight results at once, the
  oldest going first. A paging state brought to another connection, or
  one whose result has gone, runs the statement again from the row it
  names. A paging state works only with the statement and the values it
  came from.
- **Prepared statements.** An id is the digest of the statement's text,
  so preparing it again finds the same id. A statement the catalog
  changed under is prepared again as it runs if its markers and columns
  read the same as before. Otherwise its `EXECUTE` answers `UNPREPARED`,
  and the driver prepares it again and gets the new columns.
- **Errors.** An SQLSTATE becomes Cassandra's error code: `42601`
  `SYNTAX_ERROR`, existing objects `ALREADY_EXISTS`, `42501`
  `UNAUTHORIZED`, `28xxx` `BAD_CREDENTIALS`, `53xxx` `OVERLOADED`, data
  and other statement errors `INVALID`, and the rest `SERVER_ERROR`.
- **Passwords.** With `--auth` other than `trust`, the server asks for a
  password with `PasswordAuthenticator` and checks it against the role's,
  as for PostgreSQL's connections. Drivers send it with their
  `PlainTextAuthProvider`.
- **TLS.** With `--tls-cert` and `--tls-key`, a connection whose first
  byte begins a TLS handshake gets TLS, as with Cassandra's optional client
  encryption. `--require-tls` refuses the others.
- **Compression.** `SUPPORTED` offers `lz4` and `snappy`, and a
  `STARTUP` naming one turns it on. Frames from the driver are read
  compressed or not, by their flag, from the frame after `STARTUP` on.
  Frames to the driver are compressed from the first one after `READY`
  or `AUTH_SUCCESS`, so a driver reads its login in the clear whenever it
  turns its own decompression on. LZ4 bodies carry their size first as a
  big-endian int, as Cassandra's do; Snappy's are its raw format. Both
  codecs are dsadb's own (`src/compress.c`): no library to link, and a
  frame that does not decompress, or would decompress past 256 MB, gets
  a `PROTOCOL_ERROR` and leaves the connection usable.

Not here: protocol versions other than 4
(a driver asking for 5 is told to use 4), events (`REGISTER` is answered,
and no event follows), and consistency levels, which one node meets
already. Drivers run as they do against one Cassandra node: their
metadata, token map and schema agreement come from the system tables.

## Tests

`tests/cqlwire.py` speaks the protocol frame by frame and checks:

- `OPTIONS`, `STARTUP` and the version a driver tries first;
- every type above, sent and read back with random values;
- tuples and user types: their type options (a user type's keyspace,
  name and fields), random values nested in each other and in lists
  and maps, field reads, a value with fewer fields, and the schema
  changes `CREATE`, `ALTER` and `DROP TYPE` announce;
- static columns: markers named and in the statement's order, rows
  read back against a model, and a prepared batch;
- the elements' times: `writetime`, `ttl`, `maxwritetime` and
  `minwritetime` of collections typed and read back against a model,
  their markers named as Cassandra names them (`key(m)`, `value(m)`),
  and a conditional element write bound in order;
- marker names, `dict` binding and values sent with names;
- paging, including paging states taken to another connection and
  paging states of other values;
- `BATCH`es that fail and change nothing, and `UNPREPARED`;
- durations as three zigzag vints and vectors as Cassandra 5's
  `VectorType`, of every scalar, their markers and columns, random values
  read back, values that are none refused, and `ANN OF ?` against a
  model;
- the operators' and functions' columns: their types as Cassandra's
  table gives them and their names as Cassandra's;
- user-defined functions and aggregates: their schema changes with
  their argument types, a failure as `FunctionFailure` with its
  keyspace, function and argument types, their columns, and
  `system_schema.functions`;
- the error codes, `Schema_change` and `Set_keyspace`;
- the system tables against the tables made, and `DESCRIBE`, whose
  statements make the tables again;
- a statement waiting for another connection's row lock;
- passwords, and TLS when `openssl` is installed;
- lz4 and snappy both ways, with a large value whose answer comes back
  smaller than itself, frames packed by the file's own codecs and by
  the `lz4` and `snappy` modules when they are installed (which also
  read the server's frames), a frame that does not decompress, and a
  password with compression;
- random statements, the same through the protocol and through the
  embedded module, compared.

With `cassandra-driver` installed (3.30 is the version checked), it also
checks DataStax's Python driver with its default settings: protocol
negotiation, schema metadata and its refresh after DDL, prepared
statements bound by name for every type, tuples and user types (its own
classes, a registered one, and its user type metadata), static columns
in its metadata, the elements' times as lists, a materialized view and
indexes of elements in its metadata and its queries, its `Duration` and
vectors, `ANN OF` bound, a vector index in its metadata, functions and
aggregates in its metadata and its `FunctionFailure`, paging and a page
resumed from its paging state,
batches, conditional writes and their `[applied]`,
asynchronous calls, and `InvalidRequest` for an error. Then again with
each compression the driver has, its codec counted to see frames go
both ways compressed, with and without a password.

`tests/compress.c` checks the codecs alone: blocks made by the
reference libraries decode to their text; random, repetitive, zero and
long-match inputs of every size up to 300 KB come back from both
formats, within the bound; a buffer one byte short is refused; and
damaged and cut blocks never read or write outside their buffers (it
runs under the sanitizers too). With `cqlsh`
installed (6.2 is checked), a script of DDL (a view and an index of a
set among it), writes, reads, durations, vectors and `ANN OF`,
`DESCRIBE`, `EXPAND` and `PAGING` is run through it and its output read.

`tests/cql.py` checks:

- the int tokens above, and a model of Cassandra's hash for `int`,
  `bigint`, `text` and composite keys;
- a model of the statements' semantics over a random run of writes,
  conditional writes and batches. The run is read back with partition
  reads, reversed orders, slices, tuple slices, `IN`, full scans in
  token order, `PER PARTITION LIMIT`, `DISTINCT`, `GROUP BY` and token
  ranges;
- counters, against a model's sums;
- Cassandra's refusals;
- timeuuid order and ranges;
- the domains' checks;
- collections bound from Python;
- tuples and user types against a model over a random run of literal
  and bound writes, field updates and deletions, list appends and map
  elements, read back whole, by field and by `toJson`; `ALTER TYPE`,
  `DESCRIBE`, filters, `IF`, a TTL, and their refusals;
- static columns against a model over a random run of row and
  static-only writes, updates by the partition key (`IN` too) and by the
  whole key, cell, row and partition deletions and batches, read back
  whole in token order, by partition, with slices, `DISTINCT`, `PER
  PARTITION LIMIT` and filters; TTLs, `ALTER TABLE ADD` and `DROP` of a
  static column on a table with rows, `TRUNCATE`, `DROP`, and the
  refusals;
- collections' elements as cells against a model over a random run of
  element writes, overwrites, element, collection and row deletions at
  times out of order, read back with `writetime`, `ttl`,
  `maxwritetime` and `minwritetime`; then elements expiring alone,
  a row going with its last one, filters, `l[i]` counting the live
  ones, `VACUUM`, a SQL write, a `BATCH`, and the times reopened and
  read back from a dump;
- materialized views against a model of their base table over a
  random run of inserts, updates, row, partition and cell deletions,
  batches, conditional writes and SQL's writes, read back whole in
  token order and by partition in their clustering orders (`DESC`
  among them); `system_schema.views` and `columns`, `DESCRIBE`, and
  Cassandra's refusals;
- indexes of elements against a model over a random run of element
  writes and deletions: `CONTAINS` of a set and a list, `CONTAINS KEY`,
  `CONTAINS` and `m[k] = v` of a map, a frozen map's equality, the
  plan reading the index, an element expiring, the targets and the
  default names, and the refusals;
- durations against a model of Cassandra's: random ones written in
  every form it reads (units in any case, weeks, `µs`, ISO 8601 and its
  alternative), by literals, markers, `INSERT JSON` and `fromJson`, read
  back as Cassandra writes them; timestamps moved by random durations
  against a calendar model; dates, `WHERE`, collections of durations,
  and Cassandra's errors word for word;
- vectors against a model: floats rounded as floats, doubles kept, by
  literals, markers and JSON; the three similarities; `ANN OF` by an
  index of each similarity, its rows the nearest; the index's options
  and `DESCRIBE`; vectors of ints, text, uuids, durations and booleans;
  the refusals;
- the operators against a model of Cassandra's: random numbers of each
  type and pair, the result's type and value as its table and Java's
  arithmetic give them, precedence, parentheses, signs, concatenation,
  durations, WHERE and values; the math functions and the collection
  functions against Java's results; the snake_case names; the refusals;
- the blob conversions against a model of Cassandra's serialization,
  every scalar type of random values both ways, and the masking
  functions against a model of random text, lengths and paddings, with
  `mask_hash`'s digests checked by Python's `hashlib`;
- user-defined functions against a model of Java: random programs of
  loops (`for`, for-each, `while`, `do`), `if`, `break`, `continue`,
  early returns, compound assignments, `Math`'s functions, `String`'s
  and `List`'s methods and Java's division, run over random rows; Java's
  types and methods over every CQL type, collections, tuples and user
  types; aggregates against Python's folds, over the table, by partition
  and of one, in Cassandra's row order; `system_schema`, `DESCRIBE`,
  overloads, `OR REPLACE`, the `DROP` rules and Cassandra's refusals;
- a live directory reopened with its key layouts and types, user
  types and tuples among them, a view, an index of elements, and
  functions and aggregates (and a function read back from a dump).
