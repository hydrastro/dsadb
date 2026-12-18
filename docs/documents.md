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

## Tests

`tests/document.py` runs random collections, filters of every operator
nested under `$and`, `$or`, `$nor` and `$not`, sorts with skip and limit,
updates, replaces and deletes against a model of these rules, through
reopened live directories and a restored dump. `tests/json_edit.py`
checks `json_type`, `json_set` and `json_remove` against Python's JSON.
