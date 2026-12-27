#!/usr/bin/env python3
"""The Document API (db.<collection>.<method>(...)) against a model.

Random collections of nested documents with values of every JSON type
(numbers and numeric-looking strings, null and missing fields, arrays,
objects, keys that need escapes), random filters of every operator,
nested under $and, $or, $nor and $not, random sorts with skip and limit,
and random updates ($set, $unset, $inc), replaceOne and deletes. Each
find must return the model's documents in the model's order; each
update and delete must leave the model's documents. A live directory is
reopened between rounds, and a dump restored, to keep the collections.

Usage: document.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import json
import os
import random
import sys
import tempfile

CHECKS = [0]
CONTEXT = {}
FIELDS = ["a", "b", "c", "n", "s"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, what):
    CHECKS[0] += 1
    assert got == want, (CONTEXT, what, got, want)


# ---- the model --------------------------------------------------------------

def is_num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def get(doc, path):
    node = doc
    for part in path.split("."):
        if part.isdigit():
            if not isinstance(node, list) or int(part) >= len(node):
                return False, None
            node = node[int(part)]
        else:
            if not isinstance(node, dict) or part not in node:
                return False, None
            node = node[part]
    return True, node


def eq(found, x, v):
    if v is None:
        return not found or x is None
    if not found:
        return False
    if isinstance(v, bool):
        return isinstance(x, bool) and x == v
    if is_num(v):
        return is_num(x) and x == v
    return isinstance(x, str) and x == v


def compare(found, x, op, v):
    if not found:
        return False
    if is_num(v):
        if not is_num(x):
            return False
    elif not isinstance(x, str):
        return False
    return {"$gt": x > v, "$gte": x >= v, "$lt": x < v, "$lte": x <= v}[op]


def jtype(found, x):
    if not found:
        return None
    if x is None:
        return "null"
    if isinstance(x, bool):
        return "boolean"
    if is_num(x):
        return "number"
    if isinstance(x, str):
        return "string"
    return "array" if isinstance(x, list) else "object"


def field_matches(doc, path, cond):
    found, x = get(doc, path)
    if not (isinstance(cond, dict) and cond and next(iter(cond)).startswith("$")):
        return eq(found, x, cond)
    for op, v in cond.items():
        if op == "$eq":
            ok = eq(found, x, v)
        elif op == "$ne":
            ok = not eq(found, x, v)
        elif op in ("$gt", "$gte", "$lt", "$lte"):
            ok = compare(found, x, op, v)
        elif op == "$in":
            ok = any(eq(found, x, i) for i in v)
        elif op == "$nin":
            ok = not any(eq(found, x, i) for i in v)
        elif op == "$exists":
            ok = (jtype(found, x) is not None) == (v not in (False, 0, None))
        elif op == "$type":
            ok = jtype(found, x) == {"int": "number", "double": "number", "bool": "boolean"}.get(v, v)
        elif op == "$not":
            ok = not field_matches(doc, path, v)
        else:
            raise AssertionError(op)
        if not ok:
            return False
    return True


def matches(doc, f):
    for k, v in f.items():
        if k == "$and":
            ok = all(matches(doc, c) for c in v)
        elif k == "$or":
            ok = any(matches(doc, c) for c in v)
        elif k == "$nor":
            ok = not any(matches(doc, c) for c in v)
        else:
            ok = field_matches(doc, k, v)
        if not ok:
            return False
    return True


def spelling(x):
    return json.dumps(x)


def sort_key(doc, spec):
    key = []
    for field, direction in spec:
        found, x = get(doc, field)
        t = jtype(found, x)
        rank = {"number": 1, "string": 2, "object": 3, "array": 4, "boolean": 5}.get(t, 0)
        num = float(x) if t == "number" else None
        text = x if t == "string" else spelling(x) if t == "number" else ("true" if x else "false") \
            if t == "boolean" else None
        parts = [rank, num, text]
        for p in parts:
            k = (0,) if p is None else (1, p)
            key.append(Desc(k) if direction < 0 else k)
    return key


class Desc:
    def __init__(self, k):
        self.k = k

    def __lt__(self, other):
        return other.k < self.k

    def __eq__(self, other):
        return self.k == other.k


def model_find(docs, f, spec, skip, limit):
    rows = [(i, d) for i, d in sorted(docs.items()) if matches(d, f)]
    rows.sort(key=lambda r: sort_key(r[1], spec) + [r[0]])
    rows = rows[skip:]
    if limit is not None:
        rows = rows[:limit]
    return rows


def set_path(doc, path, value):
    """Sets on a copy; commits only when the value lands (a missing array
    slot, or a value that is no object on the way, leaves the document
    as it was, parents included)."""
    trial = json.loads(json.dumps(doc))
    if place(trial, path, value):
        doc.clear()
        doc.update(trial)


def place(doc, path, value):
    parts = path.split(".")
    node = doc
    for i, part in enumerate(parts):
        last = i == len(parts) - 1
        if part.isdigit():
            if not isinstance(node, list) or int(part) >= len(node):
                return False
            if last:
                node[int(part)] = value
                return True
            node = node[int(part)]
        else:
            if not isinstance(node, dict):
                return False
            if last:
                node[part] = value
                return True
            if part not in node:
                node[part] = {}
            node = node[part]


def unset_path(doc, path):
    found, _ = get(doc, path)
    if not found:
        return
    parts = path.split(".")
    parent = get(doc, ".".join(parts[:-1]))[1] if len(parts) > 1 else doc
    if parts[-1].isdigit():
        del parent[int(parts[-1])]
    else:
        del parent[parts[-1]]


def apply_update(doc, update):
    for op, fields in update.items():
        for path, v in fields.items():
            if op == "$set":
                set_path(doc, path, json.loads(json.dumps(v)))
            elif op == "$unset":
                unset_path(doc, path)
            else:
                found, x = get(doc, path)
                if not found or is_num(x):
                    set_path(doc, path, float((x if found else 0) + v))


# ---- random data -------------------------------------------------------------

def scalar(rng):
    return rng.choice([None, True, False, 0, 1, -3, 7, 2.5, 12, "", "12", "a", "b", "ab", "Zed", 'q"t', "\u00e9"])


def doc_value(rng, depth=0):
    k = rng.random()
    if depth > 1 or k < 0.75:
        return scalar(rng)
    if k < 0.88:
        return {f: doc_value(rng, depth + 1) for f in rng.sample(FIELDS, rng.randint(0, 3))}
    return [doc_value(rng, depth + 1) for _ in range(rng.randint(0, 3))]


def document(rng):
    return {f: doc_value(rng) for f in rng.sample(FIELDS, rng.randint(1, 5))}


def path(rng):
    p = rng.choice(FIELDS)
    if rng.random() < 0.25:
        p += "." + (rng.choice(FIELDS) if rng.random() < 0.7 else str(rng.randint(0, 2)))
    return p


def comparable(rng):
    return rng.choice([0, 1, -3, 2.5, 7, 12, "", "12", "a", "ab", "b", "Zed"])


def condition(rng, depth=0):
    k = rng.random()
    if k < 0.3:
        return scalar(rng)
    ops = {}
    for _ in range(rng.randint(1, 2)):
        op = rng.choice(["$eq", "$ne", "$gt", "$gte", "$lt", "$lte", "$in", "$nin", "$exists", "$type", "$not"])
        if op in ("$eq", "$ne"):
            ops[op] = scalar(rng)
        elif op in ("$in", "$nin"):
            ops[op] = [scalar(rng) for _ in range(rng.randint(0, 3))]
        elif op == "$exists":
            ops[op] = rng.choice([True, False, 1, 0])
        elif op == "$type":
            ops[op] = rng.choice(["number", "string", "object", "array", "bool", "null", "int", "double"])
        elif op == "$not":
            if depth > 1:
                continue
            inner = condition(rng, depth + 1)
            if not isinstance(inner, dict):
                inner = {"$eq": inner}
            ops[op] = inner
        else:
            ops[op] = comparable(rng)
    return ops or {"$exists": True}


def filt(rng, depth=0):
    f = {}
    for _ in range(rng.randint(0, 2)):
        f[path(rng)] = condition(rng)
    if depth < 2 and rng.random() < 0.3:
        f[rng.choice(["$and", "$or", "$nor"])] = [filt(rng, depth + 1) for _ in range(rng.randint(1, 3))]
    return f


def shell(v):
    """A value in the shell's spelling: names unquoted where they can be,
    some strings in single quotes."""
    if isinstance(v, dict):
        parts = []
        for k, x in v.items():
            name = k if k.replace("_", "a").replace("$", "a").replace(".", "a").isalnum() and not k[0].isdigit() \
                else json.dumps(k)
            parts.append("%s: %s" % (name, shell(x)))
        return "{" + ", ".join(parts) + "}"
    if isinstance(v, list):
        return "[" + ", ".join(shell(x) for x in v) + "]"
    if isinstance(v, str) and "'" not in v and v.isalnum():
        return "'%s'" % v
    return json.dumps(v)


# ---- the rounds ------------------------------------------------------------

def read_all(db):
    return {i: json.loads(d) for i, d in db.execute("db.c.find({})")}


def find_rows(db, f, spec, skip, limit):
    q = "db.c.find(%s)" % shell(f)
    if spec:
        q += ".sort({%s})" % ", ".join("%s: %d" % (json.dumps(k), d) for k, d in spec)
    if skip:
        q += ".skip(%d)" % skip
    if limit is not None:
        q += ".limit(%d)" % limit
    return q, [(i, json.loads(d)) for i, d in db.execute(q)]


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    with tempfile.TemporaryDirectory() as work:
        for seed in range(rounds):
            rng = random.Random(seed)
            CONTEXT.clear()
            CONTEXT["seed"] = seed
            live = os.path.join(work, "live%d" % seed)
            db = dsadb.connect(live=live)
            db.execute("db.createCollection('c')")
            docs = {}
            batch = [document(rng) for _ in range(rng.randint(30, 80))]
            db.execute("db.c.insertMany(%s)" % shell(batch))
            for i, d in enumerate(batch, 1):
                docs[i] = d
            nxt = len(batch) + 1
            if rng.random() < 0.5:
                db.execute("db.c.createIndex({a: 1})")
                db.execute("db.c.createIndex({n: 1}, {kind: 'number'})")
            for step in range(120):
                CONTEXT["step"] = step
                k = rng.random()
                if k < 0.45:
                    f = filt(rng)
                    spec = [(path(rng), rng.choice([1, -1])) for _ in range(rng.randint(0, 2))]
                    spec = list(dict(spec).items())
                    skip = rng.choice([0, 0, 2])
                    limit = rng.choice([None, None, 3, 10])
                    q, got = find_rows(db, f, spec, skip, limit)
                    CONTEXT["query"] = q
                    check(got, model_find(docs, f, spec, skip, limit), "find")
                    check(db.execute("db.c.countDocuments(%s)" % shell(f))[0][0],
                          len([d for d in docs.values() if matches(d, f)]), "count")
                elif k < 0.6:
                    d = document(rng)
                    db.execute("db.c.insertOne(%s)" % shell(d))
                    docs[nxt] = d
                    nxt += 1
                elif k < 0.78:
                    f = filt(rng)
                    update = {}
                    for op in rng.sample(["$set", "$unset", "$inc"], rng.randint(1, 2)):
                        update[op] = {path(rng): (doc_value(rng) if op == "$set" else
                                                  rng.choice([1, 2.5, -4]) if op == "$inc" else "")}
                    one = rng.random() < 0.4
                    q = "db.c.%s(%s, %s)" % ("updateOne" if one else "updateMany", shell(f), shell(update))
                    CONTEXT["query"] = q
                    db.execute(q)
                    hit = [i for i in sorted(docs) if matches(docs[i], f)]
                    for i in hit[:1] if one else hit:
                        apply_update(docs[i], update)
                    check(read_all(db), docs, "update")
                elif k < 0.85:
                    f = filt(rng)
                    d = document(rng)
                    db.execute("db.c.replaceOne(%s, %s)" % (shell(f), shell(d)))
                    hit = [i for i in sorted(docs) if matches(docs[i], f)]
                    if hit:
                        docs[hit[0]] = d
                    check(read_all(db), docs, "replace")
                else:
                    f = filt(rng)
                    one = rng.random() < 0.5
                    q = "db.c.%s(%s)" % ("deleteOne" if one else "deleteMany", shell(f))
                    CONTEXT["query"] = q
                    db.execute(q)
                    hit = [i for i in sorted(docs) if matches(docs[i], f)]
                    for i in hit[:1] if one else hit:
                        del docs[i]
                    check(read_all(db), docs, "delete")
                if rng.random() < 0.02:
                    db.close()
                    db = dsadb.connect(live=live)
            text = db.dump()
            db.close()
            restored = dsadb.connect()
            restored.execute("SELECT 1")
            for stmt in [s for s in text.split(";\n") if s.strip()]:
                restored.execute(stmt)
            check(read_all(restored), docs, "restored")
            restored.close()
    errors(dsadb)
    wrappers(dsadb)
    print("documents: %d checks passed" % CHECKS[0])


def wrappers(dsadb):
    """Extended JSON's scalars, as MongoDB's protocol keeps them: an
    ObjectId and a date compare by their text, a decimal by its number,
    each only with its own kind."""
    db = dsadb.connect()
    db.execute("db.createCollection('w')")
    rows = [("a", "65a1b2c3d4e5f60718293a01", "2024-01-02T03:04:05.678Z", "10.50"),
            ("b", "65a1b2c3d4e5f60718293a02", "2025-06-30T00:00:00.000Z", "9.5"),
            ("c", "65a1b2c3d4e5f60718293a03", "2023-12-31T23:59:59.999Z", "-1E+2")]
    for name, oid, date, dec in rows:
        db.execute("db.w.insertOne({_id: {$oid: '%s'}, name: '%s', d: {$date: '%s'}, p: {$numberDecimal: '%s'}, "
                   "plain: '%s'})" % (oid, name, date, dec, oid))
    names = lambda q: sorted(json.loads(doc)["name"] for _, doc in db.execute(q))
    check(names("db.w.find({_id: {$oid: '65a1b2c3d4e5f60718293a02'}})"), ["b"], "an ObjectId")
    check(names("db.w.find({_id: {$in: [{$oid: '65a1b2c3d4e5f60718293a01'}, {$oid: '65a1b2c3d4e5f60718293a03'}]}})"),
          ["a", "c"], "ObjectIds in $in")
    check(names("db.w.find({_id: {$ne: {$oid: '65a1b2c3d4e5f60718293a01'}}})"), ["b", "c"], "$ne of an ObjectId")
    check(names("db.w.find({plain: {$oid: '65a1b2c3d4e5f60718293a01'}})"), [], "an ObjectId is no string")
    check(names("db.w.find({d: {$gte: {$date: '2024-01-01T00:00:00.000Z'}}})"), ["a", "b"], "dates in order")
    check(names("db.w.find({d: {$lt: {$date: '2024-01-01T00:00:00.000Z'}}})"), ["c"], "a date before")
    check(names("db.w.find({p: {$gt: {$numberDecimal: '9.6'}}})"), ["a"], "decimals by their number")
    check(names("db.w.find({p: {$lte: {$numberDecimal: '9.5'}}})"), ["b", "c"], "a decimal's exponent")
    check(names("db.w.find({p: 10.5})"), [], "a decimal is no double")
    db.close()


def errors(dsadb):
    db = dsadb.connect()
    db.execute("db.createCollection('c')")
    for bad, fragment in (("db.c.find({a: {$regex: 'x'}})", "does not support"),
                          ("db.c.find({a: {b: 1}})", "whole object"),
                          ("db.c.find({a: 1}).foo(1)", "sort"),
                          ("db.c.insertOne([1])", "object"),
                          ("db.c.insertOne({a: 'x\\q'})", "escape"),
                          ("db.c.updateMany({}, {$push: {a: 1}})", "does not support"),
                          ("db.c.bogus()", "unknown method"),
                          ("db.c.find({a: 1}) junk", "extra text"),
                          ("db.c.insertOne({a: 1} ", "expected"),
                          ("db.nothing.find({})", "")):
        try:
            db.execute(bad)
        except dsadb.Error as e:
            CHECKS[0] += 1
            assert fragment in str(e), (bad, str(e))
        else:
            raise AssertionError(("no error", bad))
    try:
        db.execute("db.c.insertOne({a: 1, a2: 'x'})")
        db.execute("INSERT INTO c (doc) VALUES ('[1, 2]')")
    except dsadb.Error:
        CHECKS[0] += 1
    else:
        raise AssertionError("a collection took an array")
    db.close()


if __name__ == "__main__":
    main()
