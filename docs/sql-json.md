# Querying JSON text

DSADB can query JSON stored as UTF-8 character data. A JSON column is
text, kept as written (as PostgreSQL's json keeps it) and not validated
on assignment; a [JSONB](#jsonb) column keeps documents parsed, in a
binary form.

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, body TEXT);
INSERT INTO events VALUES (1, '{"readings":[{"score":7.25}],"flag":null}');
SELECT JSON_VALUE(body, '$.readings[0].score' RETURNING DECIMAL(8,2)),
       JSON_EXISTS(body, '$.flag'),
       JSON_QUERY(body, '$.readings[0]'),
       JSON_QUERY(body, '$.flag' WITH ARRAY WRAPPER)
FROM events;
-- 7.25, TRUE, {"score":7.25}, [null]

SELECT body IS JSON OBJECT WITH UNIQUE KEYS FROM events;
-- TRUE
```

- Both arguments can be character expressions or bound parameters. A SQL
  NULL argument produces SQL NULL. Paths start at `$`, with optional
  case-sensitive `.member`, JSON-quoted `."member.name"`, and zero-based
  nonnegative `[index]` selectors. A missing key, out-of-range slot or
  wrong container is an empty result. If an object has duplicate keys,
  its last occurrence wins.
- `JSON_VALUE` returns the decoded string, the original text spelling of a
  Boolean or number, or SQL NULL for JSON null. It defaults to TEXT.
  `RETURNING` accepts character types (including CHAR/VARCHAR), BOOLEAN,
  INTEGER/SMALLINT/BIGINT, DECIMAL/NUMERIC and approximate numeric types.
  Conversions follow DSADB CAST rules, including numeric range and
  character width. For exponent notation in numbers, use DOUBLE PRECISION
  or retrieve the original TEXT spelling; exact casts do not read exponents.
- `JSON_VALUE` defaults to NULL on empty or error (invalid document,
  object/array result, or conversion failure). Specify `ERROR ON EMPTY`
  or `ERROR ON ERROR` to distinguish these conditions. `NULL ON EMPTY`
  and `NULL ON ERROR` explicitly opt in to the defaults.
- `JSON_EXISTS` is TRUE for any selected JSON value, including null,
  FALSE if no item matches. For invalid documents it defaults to
  `FALSE ON ERROR`; `TRUE`, `UNKNOWN`, and `ERROR ON ERROR` are available.
- JSON_QUERY returns serialized TEXT for the selected item, preserving
  the item's own whitespace, escapes and exact numeric spelling. A selected
  JSON null is the text null; a missing item defaults to SQL NULL.
  Text return and KEEP QUOTES are the defaults; they can be made explicit
  with RETURNING TEXT [FORMAT JSON] and KEEP QUOTES [ON SCALAR STRING].
  As in PostgreSQL, a jsonb document's item is jsonb, as is any with
  RETURNING jsonb (RETURNING json is the text); OMIT QUOTES [ON SCALAR
  STRING] gives a string item's characters, its escapes decoded (as jsonb
  such text is no JSON: NULL, or 22P02 under ERROR ON ERROR). A wrapper
  takes neither QUOTES clause (42601).
- JSON_QUERY additionally allows one terminal [*], such as $.readings[*],
  to select all direct elements of an array. A non-array or empty array at
  that step is an empty result. WITHOUT [ARRAY] WRAPPER, the default,
  returns a single item as-is and treats multiple items as an error. WITH
  [UNCONDITIONAL] [ARRAY] WRAPPER always wraps a nonempty result sequence;
  WITH CONDITIONAL [ARRAY] WRAPPER wraps only multiple items. An already
  selected array is one item: for example, $.readings and $.readings[*]
  have different results with unconditional wrapping.
- JSON_QUERY supports NULL, ERROR, EMPTY [ARRAY], and EMPTY OBJECT both
  ON EMPTY and ON ERROR. They default to NULL. Without a wrapper, multiple
  selected items raise 22034 under ERROR ON ERROR; no selected item raises
  22035 under ERROR ON EMPTY. A wrapper alone does not determine the empty
  result. Neither policy changes the effect of SQL NULL inputs.
- Use expr IS [NOT] JSON [VALUE|SCALAR|ARRAY|OBJECT] to validate
  a complete character string. VALUE is the default and accepts every
  JSON root type; SCALAR accepts numbers, strings, Booleans and JSON null.
  Malformed input, invalid UTF-8 and a wrong root shape produce FALSE.
  A SQL NULL input produces SQL NULL even with IS NOT JSON. Numeric
  tokens are checked as JSON syntax without a size or range conversion.
- Add WITH UNIQUE KEYS to reject repeated names in any one object, even
  inside nested arrays and objects. Names compare after escape decoding,
  with case and Unicode normalization differences preserved. An object
  and another object may each have the same key. WITHOUT UNIQUE KEYS
  (the default) permits duplicates. A depth or memory limit is an SQL
  error, not FALSE.
- Unsupported or malformed path grammar produces an error regardless of
  ON ERROR. The full document is validated before returning a result.
  The parser rejects invalid UTF-8, raw control characters and unpaired
  surrogate escapes. Paths allow up to 64 selectors and documents up to
  128 levels of nesting. These resource limits also produce errors rather
  than being suppressed by ON ERROR.

No implicit array wrapping or unwrapping, explicit SQL/JSON path modes,
nonterminal wildcards, variables, filters, OMIT QUOTES, DEFAULT ... ON
ERROR, native JSON type, or JSON indexes are implemented by these query
functions; [JSON_TABLE](#json_table) reads PostgreSQL's jsonpath instead.
This is partial SQL/JSON coverage; T821 remains unsupported in
`INFORMATION_SCHEMA.SQL_FEATURES`.

## Constructing a JSON array from SQL scalars

```sql
SELECT JSON_ARRAY('x', 90.50, TRUE, NULL);                     -- ["x",90.50,true]
SELECT JSON_ARRAY('x', TRUE, NULL NULL ON NULL);              -- ["x",true,null]
SELECT JSON_ARRAY(RETURNING TEXT FORMAT JSON);                -- []
SELECT JSON_VALUE(JSON_ARRAY('é', 7, FALSE), '$[1]' RETURNING INTEGER); -- 7
```

`JSON_ARRAY` takes an ordered scalar expression list and returns UTF-8 TEXT.
`ABSENT ON NULL` is the default: SQL NULL items are left out. An explicit
`NULL ON NULL` retains them as JSON null. An empty list or a list of only
omitted items returns `[]`, not SQL NULL. INTEGER, BIGINT, DECIMAL and
finite DOUBLE PRECISION are JSON numbers, and BOOLEAN emits `true` or
`false`. Character values become JSON strings with quotes, backslashes,
and control bytes escaped, including a bound SQL text NUL encoded as
`\u0000`. Invalid UTF-8 raises `22021`. Statement sizing and memory limits
apply to the result and surface as errors, not truncated output.

Plain TEXT input is a JSON string, even when it resembles a document
or comes from another JSON operation. Use explicit `FORMAT JSON` to
embed a validated fragment. The query-producing arm, SQL collections,
binary and temporal conversion are outside this subset. Explicitly cast unsupported scalar
types to TEXT when a JSON string is wanted. `RETURNING TEXT [FORMAT JSON]`
is the only supported return form; it never creates a native JSON
type. The partial constructor and query slices leave T811 and T821
unsupported in `INFORMATION_SCHEMA.SQL_FEATURES`. Run `make test-json-array`
for independent JSON decoding and logical, resident, and paged restore
tests.

## Constructing a JSON object from SQL scalars

```sql
SELECT JSON_OBJECT(KEY 'code' VALUE 'a1', 'count' : 3, 'note' VALUE NULL);
-- {"code":"a1","count":3,"note":null}
SELECT JSON_OBJECT('id' : 7, 'note' : NULL ABSENT ON NULL WITH UNIQUE KEYS);
-- {"id":7}
```

`JSON_OBJECT` takes an ordered list of pairs. Pair syntax is
`[KEY] text_key VALUE scalar_value` or `text_key : scalar_value`.
Use a non-NULL character expression for each name; explicitly cast
non-character keys to TEXT. A NULL name raises `22004` even if its value
would be omitted. An invalid UTF-8 name or text value raises `22021`.
Values encode the same scalar types as `JSON_ARRAY`, but objects default
to `NULL ON NULL`: use `ABSENT ON NULL` to omit SQL NULL values. Empty
input, or all omitted values, returns `{}`.

`WITHOUT UNIQUE [KEYS]` is the default and preserves repeated names in
argument order. `WITH UNIQUE [KEYS]` checks all names, including pairs
omitted by `ABSENT ON NULL`, and raises `22030` for a duplicate. UTF-8
names compare as exact bytes, retaining case and Unicode normalization
differences. Constructor values, including text from other JSON calls,
are not implicitly embedded as JSON fragments. Like `JSON_ARRAY`, the
result is TEXT and may explicitly use `RETURNING TEXT [FORMAT JSON]`.
This is a scalar constructor subset, not a claim for all of T811 or
T830. Run `make test-json-object` for independent pair-preserving JSON
decoding, API diagnostics and five resident/paged backup access modes.

## Embedding existing JSON in a constructor

```sql
SELECT JSON_ARRAY('[1]', '[1]' FORMAT JSON); -- ["[1]",[1]]
SELECT JSON_OBJECT('reading' : JSON_ARRAY(7, TRUE) FORMAT JSON);
-- {"reading":[7,true]}
```

Add `FORMAT JSON` to individual character values in either constructor,
not to object keys. DSADB validates the complete UTF-8 input as a single
JSON value. The fragment keeps the exact internal whitespace, escapes,
member order and numeric spelling; only leading and trailing JSON
whitespace is omitted. Invalid JSON or invalid UTF-8 raises `22032`.
Container depth is limited to 128 levels, including the outer constructor
itself. There is no binary input or `ENCODING` clause in this slice.

SQL NULL still follows `NULL ON NULL` or `ABSENT ON NULL`, whereas
`'null' FORMAT JSON` is a JSON value and is retained under either policy.
Object `WITH UNIQUE KEYS` applies to the constructor's pair names; to
check all nested objects too, use `IS JSON WITH UNIQUE KEYS` on the
completed document. `RETURNING TEXT FORMAT JSON` spells the output
format, not a native type or an instruction to implicitly embed that
output in a later SQL expression. Run `make test-json-format` for JSON
structure and byte checks across the API and resident/paged CLI reopens.

## Validating and exporting one JSON value

```sql
SELECT JSON_SERIALIZE(' { "amount": 1.2300e+900 } ' RETURNING TEXT);
-- { "amount": 1.2300e+900 }
SELECT HEX(JSON_SERIALIZE(' null ' FORMAT JSON RETURNING BLOB));
-- 6E756C6C
```

`JSON_SERIALIZE` takes one character expression and returns TEXT by
default, or its UTF-8 bytes as BLOB with `RETURNING BLOB`. The optional
`FORMAT JSON` on input or output is explicit syntax for these same
semantics. No binary input, encoding conversion, return length or
pretty-printing clause is implemented. DSADB validates the complete
input as a single JSON value, with the same 128-level limit as
`IS JSON`, and returns its original token bytes except for surrounding
JSON whitespace. It preserves escapes, number spelling and repeated
object names. Malformed JSON or UTF-8 raises `22032`; a SQL NULL returns
SQL NULL, not the four bytes of JSON null. This bounded SQL/JSON slice
adds no native JSON type. Run `make test-json-serialize` for the
independent TEXT/BLOB oracle and persisted CLI round trips.

## Logical backup and restore

```sh
dsadb --database source.db --dump > backup.sql
dsadb --database restored.db < backup.sql
dsadb --database restored.db --integrity-check
```

Restore into a new staging database and verify it before replacing anything.
A logical dump preserves the exact JSON text, including duplicate keys
when allowed, and the difference between SQL NULL and JSON null. Generated
columns are recomputed; persisted CHECK constraints, defaults and expression
indexes still run. If JSON_VALUE decoded a NUL into a TEXT column or a
folded DEFAULT, the dump uses a counted E-string literal so that replay
recovers the bytes without putting a raw NUL into the SQL script.

For a dump with supported expression and partial indexes, use a fresh
resident destination and turn on stop-on-error when restoring atomically:

```sh
dsadb --database restored.db -X -1 -v ON_ERROR_STOP=1 -f backup.sql
```

The dump creates expression and partial indexes after schema definitions
and before table rows. Their hidden generated columns can be appended to
a newly created, still-empty table in the same transaction. This does not
enable arbitrary layout changes after row writes.

Ordinary named UNIQUE indexes and foreign keys can also be restored in the
same transaction. The dump loads all rows, builds every ordinary index, then
adds and validates the foreign keys. That order handles a later table's
referenced UNIQUE index as well as validated cyclic references, without
disabling constraint checks. A CHECK that shares its table's ordinary
index name is also installed and validated after that index, so the dump
keeps both names and rules intact. This does not enable arbitrary post-create
constraint changes on new tables. To publish a snapshot only after a
successful replay, use
`dsadb --save restored.snap < backup.sql` and verify it separately.
For the expression-index fixture, resident live and resident/paged snapshot
reopen are verified. The paged live opener does not yet support that indexed
live schema; the paged-live test omits only the expression index.

Run `make test-json-dump` to exercise exact bytes, independent decoded
results, malformed/duplicate-key rejection and unchanged snapshots on
replay failure. Run `make test-dump-expratomic` to check two atomic CLI
restore modes with expression and partial indexes, WAL reopen and late
error rollback.
Run `make test-dump-constraints` for named UNIQUE and foreign-key CLI restores
with live replay, cycles, and failure rollback.

## Reading types and editing documents

```sql
SELECT json_type(body, '$.readings[0].score');          -- number (or object, array, string, boolean, null; NULL when missing)
SELECT json_set(body, '$.flag', 'true');                 -- the item replaced, or added with missing parent objects
SELECT json_remove(body, '$.readings');                  -- the item and one comma taken out
```

`json_set`'s third argument is JSON text; a path ending in a missing
array slot, or passing through a value that is no object, leaves the
document unchanged. These are dsadb's functions, used by the
[Document API](documents.md).

## JSONB

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, body JSONB);
INSERT INTO events VALUES (1, '{"user": "ada", "tags": ["a", "b"], "score": 1.50, "n": 1e2}');
SELECT body FROM events;      -- {"n": 100, "tags": ["a", "b"], "user": "ada", "score": 1.50}
SELECT id FROM events WHERE body = '{"score": 1.5, "n": 100, "user": "ada", "tags": ["a", "b"]}';  -- 1
SELECT JSON_VALUE(body, '$.score') FROM events;     -- 1.50, as written
```

A JSONB value is a document parsed once (`src/jsonb.c`): a version byte,
then tagged values, each container with its size and its items'
offsets, and each object with its keys' order besides the order they
were written in, so a member is found by a binary search and any value's
extent from its first bytes. The form is canonical, and checked whenever
it is read back from disk, a backup or the log before anything reads
inside it.

- **In**: JSON text (RFC 8259) in a quoted string where a JSONB value
  goes (a column, the other side of a comparison, a parameter), or
  `CAST(text AS JSONB)` and `text::jsonb`; text that is no JSON fails
  with 22P02. Whitespace goes, of members of one key the last is kept,
  and nesting stops at 128 levels. Unlike PostgreSQL, `\u0000` is taken.
- **Out**: as PostgreSQL prints jsonb, members in key order (shorter keys
  first, then bytewise) with `, ` and `: ` between, numbers as its numeric
  prints them (`1e2` as 100, `1.50` as 1.50, `-0` as 0); a number whose
  expansion would pass a thousand digits keeps its spelling.
  `CAST(j AS TEXT)` is that text.
- **Equal and ordered** as PostgreSQL's jsonb: null, then strings, numbers
  (by value), Booleans, arrays and objects (the larger first by size,
  else item by item, objects key by key in key order), so `1.0` equals
  `1` and the order members were written in does not matter. An empty
  array as a whole document sorts below every scalar document, as in
  PostgreSQL, which keeps a scalar as an array of one. Comparisons,
  `ORDER BY`, `GROUP BY`, `DISTINCT`, indexes and keys all go by it.
- **SQL/JSON** functions (`JSON_VALUE`, `JSON_QUERY`, `JSON_EXISTS`,
  `IS JSON`, `json_type`, `json_set`, `json_remove`) take a JSONB
  document and read it as written: members in their order, numbers as
  spelled.
- **Clients**: the C API's view of a JSONB value is its binary form, which
  `db_jsonb_view_text` writes as text. Python returns the text as `str`,
  and takes a `str` as JSON text, or a dict, list or number through
  `json.dumps`. PostgreSQL's protocol carries it as jsonb (OID 3802), as
  text or in binary (its version byte, then the text), so psycopg gives
  Python values. COPY, dumps (`CAST('...' AS JSONB)`), the shell and Arrow
  use the text.
- **Operators and functions**: PostgreSQL's, below, reading the binary
  form in place: a member is found by a binary search of its keys, an
  element by its offset, and no document is parsed again. A new document
  (`||`, `-`, `jsonb_set`, ...) is written once from the parts it keeps.
- **Indexes**: an index on a JSONB column (or a JSONB expression) keeps
  the documents in order for `=`, ranges and `ORDER BY`, and answers
  `@>`, `?`, `?|`, `?&`, `@?` and `@@` from an inverted index of them
  (below).
- **jsonpath**: PostgreSQL 16's, [below](#jsonpath), with `@?`, `@@` and
  the `jsonb_path_*` functions.
- **Not yet**: arrays of JSONB, casts to types other than text,
  `jsonb_each` in a select list (a record), and jsonpath's `.datetime()`.

### Operators and functions

```sql
SELECT body -> 'tags' -> 0, body ->> 'user', body #> '{tags,1}' FROM events;   -- "a" | ada | "b"
SELECT id FROM events WHERE body @> '{"tags": ["b"]}' AND body ? 'score';      -- 1
UPDATE events SET body = jsonb_set(body, '{score}', '2') - 'n' WHERE id = 1;
SELECT body || '{"seen": true}', jsonb_typeof(body -> 'score') FROM events;
```

| Operator or function | Result |
|---|---|
| `j -> 'key'`, `j -> n` | The member of a key, or the element at a position (from the end when negative), as JSONB; NULL when there is none |
| `j ->> 'key'`, `j ->> n` | The same as text: a string's own text, null as NULL |
| `j #> path`, `j #>> path` | Down a path of keys and positions (`'{a,0,b}'`, a `TEXT ARRAY`), as JSONB or text |
| `jsonb_extract_path(j, VARIADIC keys)`, `jsonb_extract_path_text` | The same, the path as arguments |
| `a @> b`, `b <@ a` | `a` contains `b`: each member of an object, each element of an array somewhere in the other, scalars equal; an array contains a scalar it holds |
| `j ? 'key'`, `j ?\| keys`, `j ?& keys` | A key of an object, or a string of an array, is there: the one, any or all of a `TEXT ARRAY` (NULLs skipped) |
| `a \|\| b` | Objects merged (`b`'s members replace `a`'s), arrays joined, any other value an element beside the other |
| `j - 'key'`, `j - keys`, `j - n` | Without a key (or an array's strings equal to it), the keys of a `TEXT ARRAY`, or the element at a position |
| `j #- path` | Without what the path leads to |
| `jsonb_set(j, path, value [, create])` | The value at the path, replaced, or added as the path's last member or element when `create` (by default) |
| `jsonb_insert(j, path, value [, after])` | The value inserted before (or after) the element at the path, or as a new member |
| `jsonb_strip_nulls(j)` | Without object members whose value is null, at any depth |
| `jsonb_pretty(j)` | Indented text, four spaces a level |
| `jsonb_typeof(j)`, `jsonb_array_length(j)` | `object`, `array`, `string`, `number`, `boolean` or `null`; an array's length |
| `jsonb_build_object(k, v, ...)`, `jsonb_build_array(v, ...)`, `to_jsonb(v)` | SQL values as JSON: numbers, Booleans, text as strings, datetimes in ISO 8601, arrays as arrays, documents as they are |
| `jsonb_array_elements(j)`, `jsonb_array_elements_text(j)` | A row for each element of an array (`value`), in FROM, laterally after other items, or in a select list |
| `jsonb_each(j)`, `jsonb_each_text(j)` | A row for each member of an object (`key`, `value`), in key order |
| `jsonb_object_keys(j)` | A row for each key of an object, in key order |
| `jsonb_to_record(j) AS x(name type, ...)`, `jsonb_to_recordset(j) AS x(...)` | One row of an object's members, or a row for each object of an array, as the columns the list defines: each member read as `jsonb_populate_record` reads it, NULL when it is missing or null; the `json_` spellings too |
| `jsonb_populate_record(base, j)`, `jsonb_populate_recordset(base, j)` | A record of `base`'s composite type (or table row type), or a row of it for each object of an array, its fields the object's members of their names, `base`'s fields where there is none; as a value or in FROM; the `json_` spellings too |
| `jsonb_agg(v [ORDER BY ...])`, `jsonb_agg(DISTINCT v)` | The group's values as an array, NULLs as null; NULL for no rows |
| `to_json(t)`, `to_jsonb(t)`, `row_to_json(t)`, `json_agg(t)`, `jsonb_agg(t)` | `t` a FROM item (a table, an alias, a derived table) with no column of that name: its row as an object of its columns, as PostgreSQL turns a row into JSON |
| `jsonb_object_agg(k, v [ORDER BY ...])` | The group's pairs as an object, a later key replacing an earlier one |

A json value (a column, a parameter, `x::json`) inside any of these
builders is the JSON it is, not a string: `jsonb_build_object('a',
'{"x": 1}'::json)` is `{"a": {"x": 1}}`, as in PostgreSQL. A value of a
composite type or a table's row type is an object of its fields, named
by the type.

```sql
SELECT e.id, t.value FROM events e, jsonb_array_elements_text(e.body -> 'tags') AS t;   -- 1 | a, 1 | b
SELECT key, value FROM jsonb_each('{"b": 1, "a": [2]}') WITH ORDINALITY;               -- a | [2], b | 1
INSERT INTO items SELECT * FROM jsonb_to_recordset($1) AS r(id INTEGER, name TEXT, tags JSONB);
INSERT INTO items SELECT * FROM json_populate_recordset(NULL::items, $1);
SELECT jsonb_object_agg(id, body -> 'user' ORDER BY id) FROM events;                  -- {"1": "ada"}
```

`json_populate_record` and its kin read each member as PostgreSQL
does: a json or jsonb field takes the JSON itself (a json one as
written), a field of a composite type an object's members (the base's
field its base) or a string's record literal, an array a JSON array's
elements or a string's array literal, and any other field the text (a
string's own) as its type's input reads it, so `1.5` is no integer
(22P02) and `"abcd"` no `varchar(3)` (22001). A domain's rules hold,
and an enumerated type's labels. The json spellings read the text as
written (a later member of a key replaces an earlier one), and an
array is read once, so a recordset of many objects costs time in
proportion to its length. The errors are PostgreSQL 17's.

Not yet: a base of no named composite type (`ROW(1, 2)`, a view's row,
an outer query's row read laterally), an array of two dimensions or
more (QL73), and `json_populate_recordset` in a select list.

### json results

PostgreSQL's json functions give json text, in the order and the layout
PostgreSQL writes it, where the jsonb ones give documents (one member a
key, sorted). The results are of type json (`pg_typeof`, the server's
type oid).

| Function | Result |
|---|---|
| `to_json(v)` | `v` as JSON: a record `{"a":1,"b":"x"}`, an array `[1,2]` |
| `row_to_json(record [, pretty])`, `array_to_json(array [, pretty])` | The same; pretty puts each top member or element on a line (`,\n `) |
| `json_build_object(k, v, ...)`, `json_build_array(v, ...)` | `{"k" : v, "k2" : v2}` and `[v, v2]`, keys in their order, repeated keys kept |
| `json_object(text[])`, `json_object(keys text[], values text[])` | `{"a" : "1", "b" : null}`: keys and values in turn, or two arrays (2202E when they differ) |
| `json_agg(v [ORDER BY ...])` | `[v, v2]`, a line for each record or array after the first (`, \n `); NULL for no rows |
| `json_object_agg(k, v [ORDER BY ...])` | `{ "k" : v, "k2" : v2 }`, every pair kept |

Inside them, records and arrays are compact (`{"a":1}`, `[1,2]`), a json
value is written as it is (its spaces too), a jsonb one as jsonb's text
(`{"a": [1, 2]}`), datetimes in ISO 8601 and strings escaped as
PostgreSQL's escape_json does. A trigger's `to_json(NEW)` and
`row_to_json(NEW)` are its table's row. A NULL or composite key fails
with PostgreSQL's 22004 or 22023, and a json value that is no JSON
with 22P02.

```sql
SELECT json_agg(t ORDER BY id) FROM t;
    -- [{"id":1,"b":"x"}, \n {"id":2,"b":null}]
SELECT json_build_object('id', 1, 'tags', ARRAY['p', 'q']);
    -- {"id" : 1, "tags" : ["p","q"]}
SELECT json_object_agg(k, v) FROM kv;      -- { "b" : 1, "a" : 2 }
```

The reads of a json value work on its text as written, as PostgreSQL's
do: `->`, `#>` and `json_extract_path` give the part's text exactly
(`'{"a" : [ 1 ,2 ]}'::json -> 'a'` is `[ 1 ,2 ]`, of type json), `->>`
and the `_text` forms a string's own text, `json_each`,
`json_array_elements` and `json_object_keys` take the members in their
order with repeated keys kept (`->` finds the last), and
`json_strip_nulls` writes the rest compactly. `json_each` and its kin
read the value's items once, into a JSONB array the query reads by
position, so a value of many items costs time in proportion to its
length. A quoted string given to
`json_typeof`, `json_array_length`, `json_extract_path[_text]` or
`json_strip_nulls` is a json value. `json_scalar` gives json. The
errors (22023 for a part of the wrong kind, 22P02 for text that is no
JSON) are PostgreSQL's.

Not yet: a json array of two dimensions or more (QL73).

### jsonpath

```sql
SELECT id FROM events WHERE body @? '$.tags[*] ? (@ == "b")';           -- 1
SELECT id FROM events WHERE body @@ '$.score > 1 && $.user starts with "a"';
SELECT jsonb_path_query_array(body, '$.tags[*] ? (@ != $skip)', '{"skip": "a"}') FROM events;  -- ["b"]
SELECT jsonb_path_match('{"a": [1, 2]}', 'strict $.a.size() == 2');      -- true
SELECT '$.a ? (@ > 1)'::jsonpath;                                      -- $."a"?(@ > 1)
SELECT e.id, t FROM events e, jsonb_path_query(e.body, '$.tags[*]') AS t;      -- 1 | "a", 1 | "b"
```

| Operator or function | Result |
|---|---|
| `j @? path` | Whether the path gives an item; NULL for an error inside |
| `j @@ path` | The path's one boolean (a predicate's answer): NULL for null, for anything else, or for an error inside |
| `jsonb_path_exists(j, path [, vars [, silent]])` | `@?` with `$variables` from the object `vars`, its errors reported unless `silent` |
| `jsonb_path_match(j, path [, vars [, silent]])` | `@@` the same way: a result that is no single boolean is 22038 unless silent |
| `jsonb_path_query_array(j, path [, vars [, silent]])` | Every item, as an array |
| `jsonb_path_query_first(j, path [, vars [, silent]])` | The first item, or NULL |
| `jsonb_path_query(j, path [, vars [, silent]])` | A row for each item (`jsonb_path_query`), in FROM, laterally after other items, or in a select list |
| `CAST(text AS jsonpath)`, `text::jsonpath` | The path checked (42601 for a syntax error) and written as PostgreSQL writes it |

The `_tz` forms (`jsonb_path_exists_tz`, ...) are the same functions here,
since no datetime is read.

The language is PostgreSQL 16's (`src/jsonpath.c`): `lax` (the default)
or `strict`; `$`, `@` in filters, `$name` variables, literals (numbers
with `1_000`, `0x1F`, `0o17` and `0b101`), `last` in subscripts; `.key`,
`."key"`, `.*`, `[*]`, `[i, j to k]`, `.**` with `{levels}`, the methods
`.size()`, `.type()`, `.double()`, `.abs()`, `.floor()`, `.ceiling()`
and `.keyvalue()`; filters `? (predicate)`; `+ - * / %` and signs;
`== != <> < <= > >=`, `&&`, `||`, `!`, `exists (...)`, `(...) is
unknown`, `starts with` and `like_regex` with its flags (`i`, `s`, `m`,
`q`; `x` is 0A000 as in PostgreSQL). Keywords may be written in any case
but `true`, `false` and `null`. A path's text is parsed once per
connection (the sixteen latest are kept).

Evaluation follows PostgreSQL's step by step, so the answers agree to
the item, the order and the error:

- Depth first, an object's members in key order (shorter keys first).
  In lax mode an array unwraps for a member accessor, a filter, a
  comparison, arithmetic and the numeric methods; a non-array takes a
  subscript as an array of one; and errors of structure (a missing key,
  an index out of bounds, a member of a non-object) give nothing, as
  they do in strict mode below `.**`.
- `@?` and a lax `exists (...)` stop at the first item, so an error
  later on does not count; strict mode reads every item first.
- A predicate's operands never throw: an error there makes it unknown.
  A comparison of items of different types is unknown, but with null
  false (true for `!=`); strings compare by code point; numbers by value.
- Silent (`@?`, `@@`, or `silent` true), `jsonb_path_match` and the
  queries keep the items found before an error, as PostgreSQL does. A
  `$variable` that is not in `vars` is always an error (42704), and the
  operators, which have no `vars`, find none.
- Arithmetic is exact at any size, as numeric: sums and differences at
  the larger scale, products at the sum of scales, quotients with at
  least sixteen significant digits rounded half away from zero, and
  remainders with the dividend's sign. `.double()` keeps a number that a
  double holds and reads a string as one (fifteen digits).
- `.keyvalue()` gives `{"id", "key", "value"}` objects whose ids are
  PostgreSQL's: the byte offset of the object in PostgreSQL's binary
  jsonb, plus ten billion times the number of the document it is in.
- `like_regex` is a PostgreSQL regular expression (newline-sensitive
  unless `s`, its anchors at lines under `m`).

`tests/jsonpath.py` checks 853 paths over 29 documents, 135,000 answers
in all, against PostgreSQL 16's (`tests/jsonpath_postgres16.txt`), and
each path's text.

### JSON_TABLE

```sql
SELECT o.id, j.* FROM orders o,
  JSON_TABLE(o.doc, '$.items[*] ? (@.qty >= $min)' PASSING 2 AS min
    COLUMNS (n FOR ORDINALITY,
             sku text,
             qty int PATH '$.qty' DEFAULT 0 ON ERROR,
             tags jsonb PATH '$.tags[*]' WITH WRAPPER,
             gift boolean EXISTS PATH '$.gift',
             NESTED PATH '$.parts[*]' COLUMNS (part text PATH '$'))) AS j;
```

`JSON_TABLE` (SQL:2023, PostgreSQL 17) is a FROM item: a row for each
item its row path finds in the document (jsonb, json or text), reading
the FROM items before it as `LATERAL` does. Its paths are the jsonpath
above (lax or strict, filters, `PASSING` values as `$name`), and its
columns read the row's item as PostgreSQL's do:

- `name FOR ORDINALITY`: the row's number, from 1 (each nested path
  numbers its own rows).
- `name type [PATH path]` reads as `JSON_VALUE`: the path's one scalar,
  its text cast to the type, JSON null as NULL. No item takes the ON EMPTY
  value; several items, an array or object, or a value the type refuses
  take the ON ERROR one. The path defaults to `$."name"`.
- With `FORMAT JSON`, `WITH [CONDITIONAL | UNCONDITIONAL] [ARRAY]
  WRAPPER`, `KEEP` or `OMIT QUOTES`, or a json, jsonb or array type, it
  reads as `JSON_QUERY`: the item's JSON, or the items' array with a
  wrapper (`CONDITIONAL` leaves one array or object as it is); `OMIT
  QUOTES` takes a string's own text.
- `name type EXISTS [PATH path]`: whether the path finds an item, cast
  to the type (text is `true` or `false`).
- `ON EMPTY` and `ON ERROR` take `NULL` (the default), `ERROR` or
  `DEFAULT expression`, and for `JSON_QUERY`'s reading `EMPTY [ARRAY]`
  and `EMPTY OBJECT`; `EXISTS` takes `FALSE` (the default), `TRUE`,
  `UNKNOWN` or `ERROR ON ERROR`. As in PostgreSQL, `ERROR ON EMPTY` gives
  the ON ERROR value unless that is `ERROR` too.
- `NESTED [PATH] path COLUMNS (...)`: the path's rows over each row's
  item, joined to that row (no item: one row, their columns NULL).
  Sibling paths give their rows one after the other, each with the
  other's columns NULL.
- After `COLUMNS`, `ERROR ON ERROR` reports the row path's errors;
  `EMPTY [ARRAY] ON ERROR`, the default, gives no rows for them.

The context, the `PASSING` values and the `DEFAULT` values are read once
per row, in the order they are written, so parameters keep their places
(`JSON_TABLE($1, ...)`). The errors are PostgreSQL's: 22035 for no item
under `ERROR ON EMPTY`, 22034 for several, 2203F for an array or object
where a scalar goes, the path's own (2203A for a missing key in strict
mode), 42701 for a column named twice. Without an alias the table is
named `json_table`. It works in views and in `UPDATE ... FROM`, `DELETE
... USING`, `MERGE ... USING` and `INSERT ... SELECT`; the `PLAN` clause
is not implemented. `tests/pg_compat.py` checks PostgreSQL's documented
examples and their tables.

### An index for `@>`, `?`, `@?` and `@@`

```sql
CREATE INDEX events_body ON events USING GIN (body);
SELECT id FROM events WHERE body @> '{"user": "ada"}';   -- JSONB SEARCH USING INDEX events_body
SELECT id FROM events WHERE body ?| ARRAY['score', 'n'];
SELECT id FROM events WHERE body @@ '$.user == "ada" && $.score > 1';
```

The first `@>`, `?`, `?|`, `?&`, `@?` or `@@` on an indexed JSONB column
builds an inverted index of its documents (`src/jsonb_index.c`, over
DSA's inverted index), as PostgreSQL's GIN over jsonb does; later writes
are folded in at the next search, and a rebuild takes over past many. A
document's terms are its top-level keys (and a top-level array's
strings), each object member's path of keys, and each scalar under its
path, numbers by value. `?`, `?|` and `?&` find exactly their rows from
the keys; `a @> b` intersects every path and scalar of `b`, and the
`WHERE` judges those candidates, since array positions are not in the
terms. A `b` with neither (`{}`, `[]`) reads the table. A jsonpath gives
the terms its true answers need, as clauses of terms joined by `||`:
each member on a path of keys (array positions and lax unwrapping left
out), each scalar compared with `==`, and for `@@` of a path its `true`
at the end; `&&` joins them, `||` takes either side. The candidates are
the rows of all the terms of a clause; past `.*`, `.**`, a method or a
variable a path names no more terms, and `!`, `is unknown` and a `@?` of
a predicate (which always has its item) name none, so they read the
table. The other side may be a parameter or any value fixed for the
statement; `EXPLAIN` shows `JSONB SEARCH USING INDEX name`, and
`dsadb_indexes.inverted_built` says whether it has been built. The
method named (`GIN`, `BTREE`, ...) does not matter.

The set-returning functions are read as a derived table over the
document's positions, the document evaluated once; a function's NULL
gives no rows, and a scalar where an array or object goes is refused as
in PostgreSQL. A `WHERE` term made of JSONB's reads (`->`, `->>`, `#>`,
`@>`, `?`, `jsonb_typeof`), which never fail, filters the rows before a
later `LATERAL` item reads them, as other comparisons do.

All of them are PostgreSQL's to the error: a path step that is no
integer where an array is (22P02), a NULL step on the way (22004), a key
`jsonb_insert` would replace, a scalar asked to lose a member, or an
array length asked of what is no array (22023). A quoted string beside a
document reads as one (`body || '{"a": 1}'`) and beside a path as a
`TEXT ARRAY`; a parameter there takes that type, so `body @> ?` takes a
dict or JSON text and `body ?| ?` a list. A `?` that follows an operand
is the operator, and a parameter anywhere else; in a function's body, a
`CHECK` with a subquery or an assertion, where parameters are refused,
write `jsonb_exists(j, 'key')`, `jsonb_exists_any` or `jsonb_exists_all`.
`tests/jsonb.py` checks every operator and function against a model of
PostgreSQL's, itself checked against PostgreSQL 16.
- `tests/test_jsonb.c` checks the codec against a model (both printed
  forms, every lookup, order and hash) and fuzzes texts and encodings;
  `tests/jsonb.py` checks the type against a model of PostgreSQL's jsonb,
  through the store, a paged reader, the archive, a dump and COPY, and
  takes text changed at random exactly as a strict JSON reader does.
