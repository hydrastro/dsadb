# Documents

dsadb speaks the MongoDB shell's collection calls as statements. Each
call is compiled into SQL when it is prepared, so documents live in the
same transactions, log, snapshots, indexes and planner as every other
table, and any client that sends SQL (the shell, the server, the Python
module, the C library) sends these too.

```js
db.createCollection("users");
db.users.insertOne({name: "Ada", age: 36, address: {city: "London"}, tags: ["math"]});
db.users.insertMany([{name: "Bob", age: "30"}, {name: "Cy", age: 30}]);

db.users.find({age: {$gte: 30}, "address.city": "London"}).sort({age: -1}).skip(0).limit(10);
db.users.findOne({name: "Cy"});
db.users.countDocuments({age: {$exists: true}});

db.users.updateMany({name: "Ada"}, {$set: {"address.city": "Paris"}, $inc: {visits: 1}, $unset: {tags: ""}});
db.users.updateOne({name: "Cy"}, {$set: {age: 31}});
db.users.replaceOne({name: "Bob"}, {name: "Bob", age: 30});
db.users.deleteOne({age: {$lt: 18}});
db.users.deleteMany({});

db.users.createIndex({name: 1});                      // strings and Booleans
db.users.createIndex({age: 1}, {kind: "number"});     // numbers and their ranges

db.users.aggregate([
  {$match: {age: {$gte: 18}}},
  {$group: {_id: "$address.city", people: {$sum: 1}, oldest: {$max: "$age"}, names: {$push: "$name"}}},
  {$sort: {people: -1, _id: 1}},
  {$limit: 5}
]);
db.users.drop();
```

Values are written as the shell writes them: member names may go
unquoted, strings in single or double quotes. `db.getCollection("name")`
reaches a collection whose name is no identifier.

## Collections are tables

`createCollection` makes a table `(id INTEGER identity primary key, doc
TEXT)` whose `doc` must be a JSON object. `find` returns `id` and
`doc`; plain SQL reads the same rows:

```sql
SELECT id, JSON_VALUE(doc, '$.name') FROM users WHERE json_type(doc, '$.age') = 'number';
```

Documents are stored as strict JSON with their numbers spelled as given.

## Filters

| | |
| --- | --- |
| `{field: value}`, `$eq`, `$ne` | equality of the same JSON type: `{age: 30}` matches the number 30, not the string `"30"`; `{x: null}` matches a null or a missing `x`; `$ne` matches a missing field |
| `$gt`, `$gte`, `$lt`, `$lte` | numbers with numbers, strings with strings (by code point) |
| `$in`, `$nin` | any of the values, as `$eq` (and `$nin` as `$ne`) |
| `$exists` | the field is there (a null counts) |
| `$type` | `number` (and `int`, `long`, `double`, `decimal`), `string`, `object`, `array`, `bool`, `null` |
| `$not` | the field's operators, negated |
| `$and`, `$or`, `$nor` | at the top of a filter or nested |

Dotted names reach into objects (`"address.city"`) and arrays by
position (`"tags.0"`). Arrays are matched as values: `{tags: "math"}`
does not look inside an array `tags`, and comparing a field with a
whole object or array is an error, as are `$regex`, `$elemMatch` and the
other operators not listed.

`sort` orders across types as MongoDB does (null or missing, numbers,
strings, objects, arrays, Booleans), then within the type, then by `id`.

## Updates

`$set` replaces a member or adds it, with any missing parent objects;
`$unset` removes it; `$inc` adds to a number, counting a missing field as
0, and leaves a value of another type as it is. A path that ends in a
missing array slot, or passes through a value that is no object, leaves
the document unchanged. `updateOne`, `replaceOne` and `deleteOne` act on
the first matching document by `id`.

The SQL functions behind them are usable directly:

```sql
SELECT json_type('{"a":[1,"x"]}', '$.a[1]');                -- string
SELECT json_set('{"a":1}', '$.b.c', '[true]');              -- {"a":1,"b":{"c":[true]}}
SELECT json_remove('{"a":1,"b":2}', '$.a');                 -- {"b":2}
```

## The aggregation pipeline

`aggregate([stage, ...])` compiles a pipeline into one SQL query: each
stage a query over the one before, the documents in the order the
stages leave them (the table's at first). It returns one column,
`doc`.

| stage | |
| --- | --- |
| `$match` | a filter, as `find`'s, and `{$expr: expression}` for an expression's truth (`find` takes `$expr` too) |
| `$sort`, `$skip`, `$limit`, `$sample` | as `find`'s; `$sample: {size: n}` in a random order |
| `$project` | fields included (`1`, `true`, dotted names or nested objects of them, computed fields) or excluded (`0`); `_id` kept unless excluded |
| `$addFields`, `$set` | computed fields, dotted ones through objects; a missing value removes the field |
| `$unset` | a name or names |
| `$replaceRoot`, `$replaceWith` | the document an expression makes (an error for anything else) |
| `$group` | `_id` an expression (missing as null), accumulators `$sum` `$avg` `$min` `$max` `$first` `$last` `$push` `$addToSet` `$count` `$stdDevPop` `$stdDevSamp` |
| `$sortByCount` | the groups of an expression, the largest first |
| `$count` | one document of the count (none for no documents) |
| `$unwind` | an array's elements, with `includeArrayIndex` and `preserveNullAndEmptyArrays` |
| `$lookup` | `from`, `localField`, `foreignField`, `as`: an array on either side matches by its elements, null and missing match each other |
| `$unionWith` | another collection's documents after these, through a pipeline of its own |
| `$facet` | one document of each sub-pipeline's documents, every one over the same input |

Expressions are field paths (`"$a.b"`, `"$$ROOT"`, `"$$REMOVE"`),
literals (`$literal` for a value that would read as an operator or a
flag), objects and arrays of expressions, and these operators:

| | |
| --- | --- |
| arithmetic | `$add` `$subtract` `$multiply` `$divide` `$mod` `$pow` `$abs` `$ceil` `$floor` `$sqrt` `$exp` `$ln` `$trunc` `$round` (half to even) |
| strings | `$concat` `$toUpper` `$toLower` `$strLenCP` `$substrCP` |
| comparison | `$eq` `$ne` `$gt` `$gte` `$lt` `$lte` `$cmp`, in MongoDB's order across types |
| logic | `$and` `$or` `$not` `$cond` `$switch` `$ifNull` |
| arrays | `$size` `$arrayElemAt` `$in` `$isArray` `$concatArrays` |
| types | `$type` `$toString` `$toDouble` `$toInt` `$toLong` `$toBool` |

They follow MongoDB's rules: arithmetic of null or a missing field is
null and of a string an error, as is a division by zero; `$concat` of a
number is an error, `$toUpper` of null is `""`; truth is false for
`null`, `false`, `0` and missing values. Comparisons order missing
before null, then numbers, strings, objects, arrays and Booleans, and
compare objects field by field and arrays element by element, as
MongoDB does; equality is the same comparison, so `1` equals `1.0` and
missing equals only missing.

Field paths follow objects, not arrays: `"$items.price"` of an array
`items` is missing, as in this API's filters, where MongoDB would
collect each element's price. A dotted `$addFields` or `$project` field
under an array leaves the array as it is. `$out`, `$merge`,
`$graphLookup`, `$bucket`, `$setWindowFields`, a `$lookup` with a
pipeline, `$map`, `$filter`, `$reduce` and variables other than those
above are not supported, and are errors.

The values are read by SQL functions that take a document value's JSON
text (NULL for a missing one) and give MongoDB's answer: usable in plain
SQL too.

```sql
SELECT dsadb_doc_compare('{"a": 1}', '{"a": 1.0}');        -- 0
SELECT dsadb_doc_compare('[2]', '[10]');                    -- -1
SELECT dsadb_doc_type('{"$oid": "65a1b2c3d4e5f60718293a01"}');  -- objectId
SELECT dsadb_doc_round(2.5, 0), dsadb_doc_round(3.5, 0);   -- 2, 4
SELECT dsadb_doc_matches('[1, 2]', '[2, 3]');               -- true
```

| function | |
| --- | --- |
| `dsadb_doc_rank(j)` | 0 missing, 1 null, 2 numbers, 3 strings, 4 objects, 5 arrays, 6 Booleans |
| `dsadb_doc_compare(a, b)` | -1, 0 or 1 in MongoDB's order |
| `dsadb_doc_number(j, strict)`, `dsadb_doc_string(j, mode)` | a number's value, a string's text: NULL for another type, or an error when strict (`mode` 2 coerces null to `""` and a number to its text, 3 refuses null) |
| `dsadb_doc_truth(j)`, `dsadb_doc_type(j)` | MongoDB's truth, and `$type`'s name |
| `dsadb_doc_size(j)`, `dsadb_doc_element(a, i)`, `dsadb_doc_in(v, a)`, `dsadb_doc_concat(a, b)` | `$size`, `$arrayElemAt`, `$in`, `$concatArrays` |
| `dsadb_doc_if_null(a, b)`, `dsadb_doc_to_string(j)`, `dsadb_doc_to_number(j, whole)` | `$ifNull`, `$toString`, `$toDouble` and `$toInt` |
| `dsadb_doc_round(x, places)`, `dsadb_doc_check(x, code)` | rounding half to even; `x` if a whole number (1) or a whole number not below 0 (2) |
| `dsadb_doc_matches(local, foreign)` | `$lookup`'s equality |

## Indexes

`createIndex({field: 1})` indexes the field's text, which serves
equality with strings and Booleans and `$in` of strings;
`createIndex({field: 1}, {kind: "number"})` indexes its number, which
serves numeric equality and ranges. Both are expression indexes the
planner picks like any other; `EXPLAIN` on the equivalent SQL shows them.

100,000 documents `{name, age, city}` through the Python module (which
keeps a call prepared, rewrite included, by its text), before and after
`createIndex({name: 1})`, `createIndex({age: 1}, {kind: "number"})` and
`createIndex({city: 1})`:

| call | no index | indexed |
| --- | --- | --- |
| `find({name: 'user777'})` | 79.9 ms | 1 µs |
| `find({age: {$gte: 88}}).limit(10)` | 403 µs | 241 µs |
| `countDocuments({city: 'c7', age: {$lt: 10}})` | 109.7 ms | 2.2 ms |

## MongoDB's drivers

```sh
dsadb --database ./data --serve --mongo-port 27017
```

```python
import datetime, pymongo
client = pymongo.MongoClient("localhost", 27017)
users = client.shop.users                          # schema shop, table users
users.insert_one({"name": "Ada", "age": 36, "joined": datetime.datetime(2024, 1, 2)})
users.find_one({"name": "Ada"})
list(users.find({"joined": {"$gte": datetime.datetime(2023, 1, 1)}}).sort("age", -1).limit(10))
users.update_one({"name": "Bob"}, {"$set": {"age": 31}, "$setOnInsert": {"new": True}}, upsert=True)
users.find_one_and_update({"name": "Ada"}, {"$inc": {"visits": 1}}, return_document=pymongo.ReturnDocument.AFTER)
users.count_documents({"age": {"$lt": 40}})
users.create_index([("name", 1)])
```

The server speaks MongoDB's wire protocol on `--mongo-port`. Each
command becomes the Document API's calls, compiled into SQL as the
shell's are: a MongoDB database is a schema (made by its first write;
reading one that is not there finds nothing), a collection is a table of
the API's (made by its first insert, with a unique index on `_id`), and
`insert`, `find` (filter, sort, projection, skip, limit, batches through
`getMore`), `update` (operators or a replacement, `multi`, `upsert` with
`$setOnInsert`), `delete`, `findAndModify`, `count`, `distinct`,
`aggregate` (the [pipeline](#the-aggregation-pipeline), its documents
in batches), `create`, `drop`, `dropDatabase`, `listDatabases`,
`listCollections`, `createIndexes`, `listIndexes` and `dropIndexes` run,
with the handshake and session commands a driver sends.

Documents are kept as JSON, BSON's other types as MongoDB's Extended
JSON wrappers (`{"$oid": ...}`, `{"$date": "2024-01-02T00:00:00.000Z"}`,
`{"$numberDecimal": "9.50"}`, `{"$binary": ...}` and the rest), and read
back as their BSON types: doubles stay doubles and integers integers
(int32 when they fit). In filters an ObjectId and a date compare by
their text (a date's in time order) and a decimal by its number, each
with values of its own kind, so `{_id: oid}`, `$in` of ObjectIds and date
ranges work, as do the filter rules above.

Each write command is one transaction: a document that fails (a
duplicate `_id`: code 11000) rolls back to its own savepoint and is a
write error, and an ordered command stops there as MongoDB's does. A
command that waits for another transaction's row lock runs again, whole,
once that one ends. `nModified` counts the documents matched. A
transaction of MongoDB's (`startTransaction`) is refused as a standalone
server refuses it; so are update pipelines, `$out` and `$merge` (the
pipeline only reads), `explain`, SCRAM logins and compressed messages.

## Tests

`tests/aggregate.py` runs random pipelines of every stage, with random
expressions of every operator, over random collections (numbers,
strings, nulls, missing fields, arrays, nested objects, `$lookup` keys
of each kind), against a model of these rules: each pipeline's
documents, in order where the pipeline defines one; and each error.

`tests/mongowire.py` speaks the protocol with a codec of its own
(handshakes, sequences of documents, batches and cursors, every command
above, write errors, a message asking no reply, a malformed one) and,
with pymongo, runs random documents of every BSON type through the
driver's calls against a model of these rules, aggregate.py's random
pipelines through the driver against its model, and an update waiting
for a PostgreSQL connection's row lock.
`tests/document.py` runs random collections, filters of every operator
nested under `$and`, `$or`, `$nor` and `$not`, sorts with skip and limit,
updates, replaces and deletes against a model of these rules, through
reopened live directories and a restored dump. `tests/json_edit.py`
checks `json_type`, `json_set` and `json_remove` against Python's JSON.
