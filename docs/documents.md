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

db.users.find({tags: "math"});                        // an array holding "math"
db.users.find({tags: {$all: ["math", "art"]}, scores: {$elemMatch: {$gte: 80, $lt: 90}}});

db.users.updateMany({name: "Ada"}, {$set: {"address.city": "Paris"}, $inc: {visits: 1}, $unset: {tags: ""}});
db.users.updateOne({name: "Cy"}, {$set: {age: 31}, $push: {tags: {$each: ["chess", "go"], $slice: -5}}});
db.users.updateMany({}, {$pull: {tags: "go"}, $addToSet: {roles: "user"}});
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

Filters read documents as MongoDB's do. A field's value is found through
objects, and through an array to each of its objects (`"items.price"` of
`{items: [{price: 5}, {price: 9}]}` is 5 and 9; a number names an
element too: `"items.0.price"`), and a value that is an array counts as
itself and as each of its elements: `{tags: "math"}` matches
`["math", "art"]`, `{tags: ["math", "art"]}` the array itself.

| | |
| --- | --- |
| `{field: value}`, `$eq`, `$ne` | equality of the same kind: `{age: 30}` matches the number 30 (or 30.0), not the string `"30"`; `{x: null}` matches a null or a missing `x`; an object or an array equals one with the same fields in the same order, or the same elements; `$ne` matches what `$eq` does not |
| `$gt`, `$gte`, `$lt`, `$lte` | values of the same kind: numbers with numbers, strings with strings (by code point), dates, ObjectIds and decimals each with their own, objects, arrays and Booleans with theirs |
| `$in`, `$nin` | any of the values, as `$eq` (and `$nin` as `$ne`) |
| `$all` | every value (or `{$elemMatch: ...}`) |
| `$size` | an array of that length |
| `$elemMatch` | an element meeting every condition: operators of its value (`{$gte: 80, $lt: 90}`), or a filter of an object element |
| `$exists` | the field is there (a null counts) |
| `$type` | `double`, `int`, `long`, `decimal`, `number`, `string`, `object`, `array`, `bool`, `null`, `date`, `objectId`, `binData`, `regex`, `timestamp`, their numbers, or an array of them |
| `$not` | the field's operators, negated |
| `$mod` | `[divisor, remainder]` of the number's whole part |
| `$and`, `$or`, `$nor` | at the top of a filter or nested |
| `$expr` | an [aggregation expression](#the-aggregation-pipeline)'s truth, at the top of a filter |

`$regex`, `$text`, `$where` and the geospatial operators are errors.

`sort` orders across types as MongoDB does (null or missing, numbers,
strings, objects, arrays, Booleans), then within the type, then by `id`;
an array sorts as an array, not by its least or greatest element.

## Updates

`$set` replaces a member or adds it, with any missing parent objects;
`$unset` removes it; `$inc` adds to a number, counting a missing field as
0, and leaves a value of another type as it is. A path that ends in a
missing array slot, or passes through a value that is no object, leaves
the document unchanged. `updateOne`, `replaceOne` and `deleteOne` act on
the first matching document by `id`.

The array operators change an array, or make one where the field is
missing:

| | |
| --- | --- |
| `$push` | appends a value, or `{$each: [...]}` with `$position` (where, from the end when negative) and `$slice` (the first n, or the last when negative) |
| `$addToSet` | appends a value, or each of `$each`, not equal to an element already there |
| `$pull` | removes the elements equal to a value, meeting operators (`{$gte: 6}`), or, for an object of fields, the object elements that filter matches |
| `$pullAll` | removes the elements equal to any of the values |
| `$pop` | removes the last element (1) or the first (-1) |

One of them on a field that holds anything but an array (null
too) is an error, and the update changes no document. The operators run
in the order written, each on the result of the one before.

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
| `dsadb_doc_filter(doc, filter)` | a filter's truth of a document, MongoDB's way (find's filters of fields that may hold arrays) |
| `dsadb_doc_push(a, values [, position, slice])`, `dsadb_doc_add_to_set(a, values)`, `dsadb_doc_pull(a, condition)`, `dsadb_doc_pull_all(a, values)`, `dsadb_doc_pop(a, end)` | the array an array update operator makes |
| `dsadb_doc_array_update(doc, op, path, operand [, position, slice])` | the document with one of them applied at a path |

## Indexes

`createIndex({field: 1})` indexes the field's text, which serves
equality with strings and Booleans and `$in` of strings;
`createIndex({field: 1}, {kind: "number"})` indexes its number, which
serves numeric equality and ranges. Both are expression indexes the
planner picks like any other; `EXPLAIN` on the equivalent SQL shows them.

An index of a field's value answers a filter only while the field holds
no arrays. So `createIndex`, when no document holds an array on the
field's path, adds a CHECK named `"<collection>.<field> scalar"` that
keeps it so, and filters of that field read it as the index does. A
write of this API that puts an array there (`$push`, an array `$set`, a
document inserted with one) drops the CHECK first: from then on the
field is read MongoDB's way, its elements matched, and the index no
longer answers those filters (MongoDB's multikey indexes, which index
each element, are not here). A plain SQL write of such an array fails
on the CHECK while it is there.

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

`tests/document.py` runs random documents (arrays and nested objects
among them) through random filters of every operator, sorts, updates of
every operator (an array one on a field that holds no array refused),
deletes, indexes made and dropped, reopenings and a dump, against a model
of these rules.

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
