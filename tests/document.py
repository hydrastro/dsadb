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
import math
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


MISSING = object()


def path_values(doc, path):
    """MongoDB's values of a filter's path: (value, element) pairs, the
    path through objects and through arrays to their objects (a numeric
    name to an element too), MISSING where an object has no such member;
    at the end an array counts as itself and as each of its elements."""
    parts = path.split(".")
    out = []

    def walk(node, i):
        if i == len(parts):
            out.append((node, False))
            if isinstance(node, list):
                out.extend((e, True) for e in node)
            return
        part = parts[i]
        if isinstance(node, dict):
            if part in node:
                walk(node[part], i + 1)
            else:
                out.append((MISSING, False))
        elif isinstance(node, list):
            before = len(out)
            numeric = part.isdigit()
            for k, e in enumerate(node):
                if numeric and k == int(part):
                    walk(e, i + 1)
                if isinstance(e, dict):
                    walk(e, i)
            if len(out) == before:
                out.append((MISSING, False))
        else:
            out.append((MISSING, False))

    walk(doc, 0)
    return out


WRAPPERS = {"$date": "date", "$oid": "oid", "$numberDecimal": "decimal"}
OTHER_WRAPPERS = ("$binary", "$timestamp", "$regularExpression", "$minKey", "$maxKey", "$code")


def cls(v):
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "bool"
    if is_num(v):
        return "number"
    if isinstance(v, str):
        return "string"
    if isinstance(v, list):
        return "array"
    if v:
        first = next(iter(v))
        if first in WRAPPERS:
            return WRAPPERS[first]
        if first in OTHER_WRAPPERS:
            return "other"
    return "object"


def rank(v):
    if v is MISSING:
        return 0
    if v is None:
        return 1
    if isinstance(v, bool):
        return 6
    if is_num(v):
        return 2
    if isinstance(v, str):
        return 3
    return 4 if isinstance(v, dict) else 5


def cmp3(a, b):
    return (a > b) - (a < b)


def mongo_compare(a, b):
    """MongoDB's order (dsadb_doc_compare): by rank, then numbers by
    value, strings by code point, objects field by field (the value's
    rank, the name, the value), arrays element by element."""
    ra, rb = rank(a), rank(b)
    if ra != rb:
        return cmp3(ra, rb)
    if ra in (0, 1):
        return 0
    if ra == 2:
        return cmp3(float(a), float(b))
    if ra in (3, 6):
        return cmp3(a, b)
    if ra == 4:
        xs, ys = list(a.items()), list(b.items())
        for (ka, va), (kb, vb) in zip(xs, ys):
            c = cmp3(rank(va), rank(vb)) or cmp3(ka.encode(), kb.encode()) or mongo_compare(va, vb)
            if c:
                return c
        return cmp3(len(xs), len(ys))
    for x, y in zip(a, b):
        c = mongo_compare(x, y)
        if c:
            return c
    return cmp3(len(a), len(b))


def class_compare(a, b, c):
    if c in ("date", "oid"):
        return mongo_compare(next(iter(a.values())), next(iter(b.values())))
    if c == "decimal":
        return cmp3(float(a["$numberDecimal"]), float(b["$numberDecimal"]))
    return mongo_compare(a, b)


def equals(x, v):
    if x is MISSING:
        return v is None
    if cls(x) != cls(v):
        return False
    return class_compare(x, v, cls(x)) == 0


def any_equals(cands, v):
    return any(equals(x, v) for x, _ in cands)


def is_operators(v):
    return isinstance(v, dict) and bool(v) and next(iter(v)).startswith("$") and cls(v) == "object"


TYPE_CODES = {1: "double", 2: "string", 3: "object", 4: "array", 5: "binData", 7: "objectId", 8: "bool", 9: "date",
              10: "null", 11: "regex", 16: "int", 17: "timestamp", 18: "long", 19: "decimal", -1: "minKey",
              127: "maxKey"}


def type_matches(x, t):
    if is_num(t):
        t = TYPE_CODES[int(t)]
    c = cls(x)
    if t == "number":
        return c in ("number", "decimal")
    if t in ("double", "int", "long"):
        if c != "number":
            return False
        # By the stored spelling: $inc writes 5.0 as 5.
        integral = not isinstance(x, float) or x.is_integer()
        if t == "double":
            return not integral
        return integral and ((abs(x) < 2 ** 31) == (t == "int"))
    return {"string": c == "string", "object": c == "object", "array": isinstance(x, list), "bool": c == "bool",
            "null": c == "null", "date": c == "date", "objectId": c == "oid", "decimal": c == "decimal"}.get(t, False)


def truthy(v):
    if isinstance(v, bool):
        return v
    if is_num(v):
        return v != 0
    return v is not None


def elem_match(cands, spec):
    value_form = is_operators(spec) and next(iter(spec)) not in ("$and", "$or", "$nor")
    for x, element in cands:
        if element or not isinstance(x, list):
            continue
        for e in x:
            if value_form and operators_match([(e, False)], spec):
                return True
            if not value_form and isinstance(e, dict) and matches(e, spec):
                return True
    return False


def operator_match(cands, op, v):
    if op == "$eq":
        return any_equals(cands, v)
    if op == "$ne":
        return not any_equals(cands, v)
    if op in ("$gt", "$gte", "$lt", "$lte"):
        if v is None:
            return False if op in ("$gt", "$lt") else any_equals(cands, v)
        for x, _ in cands:
            if x is MISSING or cls(x) != cls(v):
                continue
            c = class_compare(x, v, cls(v))
            if {"$gt": c > 0, "$gte": c >= 0, "$lt": c < 0, "$lte": c <= 0}[op]:
                return True
        return False
    if op == "$in":
        return any(any_equals(cands, i) for i in v)
    if op == "$nin":
        return not any(any_equals(cands, i) for i in v)
    if op == "$all":
        if not v:
            return False
        return all(elem_match(cands, i["$elemMatch"]) if is_operators(i) else any_equals(cands, i) for i in v)
    if op == "$exists":
        there = any(x is not MISSING for x, _ in cands)
        want = truthy(v) or isinstance(v, (str, dict, list))
        return there == want
    if op == "$type":
        ts = v if isinstance(v, list) else [v]
        return any(x is not MISSING and any(type_matches(x, t) for t in ts) for x, _ in cands)
    if op == "$size":
        return any(not element and isinstance(x, list) and len(x) == v for x, element in cands)
    if op == "$elemMatch":
        return elem_match(cands, v)
    if op == "$not":
        return not operators_match(cands, v)
    if op == "$mod":
        d, r = math.trunc(v[0]), math.trunc(v[1])
        return any(is_num(x) and math.fmod(math.trunc(x), d) == r for x, _ in cands)
    raise AssertionError(op)


def operators_match(cands, ops):
    return all(operator_match(cands, op, v) for op, v in ops.items())


def field_matches(doc, path, cond):
    cands = path_values(doc, path)
    return operators_match(cands, cond) if is_operators(cond) else any_equals(cands, cond)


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


def spelling(x):
    # A number as the table spells it: $inc writes 5.0 as 5.
    if isinstance(x, float) and x.is_integer():
        return str(int(x))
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


class ModelError(Exception):
    pass


def new_array(op, old, operand):
    """The array an array update operator makes (dsadb_doc_array_update)."""
    if old is not MISSING and not isinstance(old, list):
        raise ModelError(op)
    old = [] if old is MISSING else list(old)
    if op in ("$push", "$addToSet"):
        values = operand["$each"] if isinstance(operand, dict) and "$each" in operand else [operand]
        if op == "$addToSet":
            added = []
            for v in values:
                if not any(mongo_compare(v, x) == 0 for x in old + added):
                    added.append(v)
            return old + added
        position = operand.get("$position") if isinstance(operand, dict) and "$each" in operand else None
        at = len(old) if position is None else max(0, len(old) + position) if position < 0 else min(position, len(old))
        out = old[:at] + list(values) + old[at:]
        slice_ = operand.get("$slice") if isinstance(operand, dict) and "$each" in operand else None
        if slice_ is not None:
            out = out[:slice_] if slice_ >= 0 else out[len(out) + slice_:] if -slice_ < len(out) else out
        return out
    if op == "$pull":
        if is_operators(operand):
            return [e for e in old if not operators_match([(e, False)], operand)]
        if isinstance(operand, dict) and cls(operand) == "object":
            return [e for e in old if not (isinstance(e, dict) and matches(e, operand))]
        return [e for e in old if mongo_compare(e, operand) != 0]
    if op == "$pullAll":
        return [e for e in old if not any(mongo_compare(e, x) == 0 for x in operand)]
    return old[:-1] if operand == 1 else old[1:]


def array_update(doc, op, path, operand):
    """An array update at a dotted path: missing objects made for $push
    and $addToSet; a path through a value that is no object, or an
    array's missing element, leaves the document as it was."""
    parts = path.split(".")
    node = doc
    for i, part in enumerate(parts):
        last = i == len(parts) - 1
        if isinstance(node, dict):
            if part not in node:
                if op in ("$push", "$addToSet"):
                    cur = node
                    for name in parts[i:-1]:
                        cur[name] = {}
                        cur = cur[name]
                    cur[parts[-1]] = new_array(op, MISSING, operand)
                return
            if last:
                node[part] = new_array(op, node[part], operand)
                return
            node = node[part]
        elif isinstance(node, list):
            if not part.isdigit() or int(part) >= len(node):
                return
            if last:
                node[int(part)] = new_array(op, node[int(part)], operand)
                return
            node = node[int(part)]
        else:
            return


def apply_update(doc, update):
    for op, fields in update.items():
        for path, v in fields.items():
            if op == "$set":
                set_path(doc, path, json.loads(json.dumps(v)))
            elif op == "$unset":
                unset_path(doc, path)
            elif op == "$inc":
                found, x = get(doc, path)
                if not found or is_num(x):
                    set_path(doc, path, float((x if found else 0) + v))
            else:
                array_update(doc, op, path, json.loads(json.dumps(v)))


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


def array_operand(rng, op):
    if op == "$pop":
        return rng.choice([1, -1])
    if op == "$pullAll":
        return [scalar(rng) for _ in range(rng.randint(0, 2))]
    if op == "$pull":
        k = rng.random()
        if k < 0.5:
            return scalar(rng)
        if k < 0.8:
            return {rng.choice(["$gte", "$lt", "$ne"]): comparable(rng)}
        return {rng.choice(FIELDS): scalar(rng)}
    if rng.random() < 0.6:
        return doc_value(rng)
    each = {"$each": [doc_value(rng) for _ in range(rng.randint(0, 3))]}
    if op == "$push" and rng.random() < 0.5:
        each["$position"] = rng.randint(-2, 3)
    if op == "$push" and rng.random() < 0.4:
        each["$slice"] = rng.randint(-3, 3)
    return each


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
    if k < 0.36:
        # A whole object or array, equal as MongoDB compares them.
        return rng.choice([{"a": 1}, {"b": "x"}, [], [1, "a"], [0, 1], ["a", "b"], {}])
    ops = {}
    for _ in range(rng.randint(1, 2)):
        op = rng.choice(["$eq", "$ne", "$gt", "$gte", "$lt", "$lte", "$in", "$nin", "$exists", "$type", "$not",
                         "$size", "$all", "$elemMatch", "$mod", "$type"])
        if op == "$size":
            ops[op] = rng.randint(0, 3)
            continue
        if op == "$all":
            ops[op] = [scalar(rng) for _ in range(rng.randint(0, 2))]
            if rng.random() < 0.2:
                ops[op].append({"$elemMatch": {"$gte": comparable(rng)}})
            continue
        if op == "$elemMatch":
            if depth > 1:
                continue
            if rng.random() < 0.5:
                ops[op] = {rng.choice(["$gt", "$lt", "$eq", "$ne"]): comparable(rng)}
            else:
                ops[op] = filt(rng, depth + 2) or {"a": scalar(rng)}
            continue
        if op == "$mod":
            ops[op] = [rng.choice([2, 3, -2]), rng.choice([0, 1])]
            continue
        if op in ("$eq", "$ne"):
            ops[op] = scalar(rng)
        elif op in ("$in", "$nin"):
            ops[op] = [scalar(rng) for _ in range(rng.randint(0, 3))]
        elif op == "$exists":
            ops[op] = rng.choice([True, False, 1, 0])
        elif op == "$type":
            ops[op] = rng.choice(["number", "string", "object", "array", "bool", "null", "int", "double", "long", 2,
                                  ["string", "null"]])
        elif op == "$not":
            if depth > 1:
                continue
            inner = condition(rng, depth + 1)
            if not is_operators(inner):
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
                    for op in rng.sample(["$set", "$unset", "$inc", "$push", "$addToSet", "$pull", "$pullAll",
                                          "$pop"], rng.randint(1, 2)):
                        update[op] = {path(rng): array_operand(rng, op) if op not in ("$set", "$unset", "$inc") else
                                      doc_value(rng) if op == "$set" else
                                      rng.choice([1, 2.5, -4]) if op == "$inc" else ""}
                    one = rng.random() < 0.4
                    q = "db.c.%s(%s, %s)" % ("updateOne" if one else "updateMany", shell(f), shell(update))
                    CONTEXT["query"] = q
                    hit = [i for i in sorted(docs) if matches(docs[i], f)]
                    after = json.loads(json.dumps(docs))
                    after = {int(i): d for i, d in after.items()}
                    try:
                        for i in hit[:1] if one else hit:
                            apply_update(after[i], update)
                        failing = False
                    except ModelError:
                        failing = True
                    try:
                        db.execute(q)
                        refused = False
                    except dsadb.Error:
                        refused = True
                    check(refused, failing, "an array update of a value that is no array is refused")
                    if not failing:
                        docs = after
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
                          ("db.c.find({a: {$size: -1}})", "whole number"),
                          ("db.c.find({a: {$mod: [0, 1]}})", "by zero"),
                          ("db.c.find({a: {$type: 'nothing'}})", "type's name"),
                          ("db.c.find({a: {$not: 1}})", "object of operators"),
                          ("db.c.find({a: {$elemMatch: 1}})", "takes an object"),
                          ("db.c.find({a: {$all: 1}})", "take an array"),
                          ("db.c.find({a: 1}).foo(1)", "sort"),
                          ("db.c.insertOne([1])", "object"),
                          ("db.c.insertOne({a: 'x\\q'})", "escape"),
                          ("db.c.updateMany({}, {$rename: {a: 'b'}})", "does not support"),
                          ("db.c.updateMany({}, {$pop: {a: 2}})", "1 or -1"),
                          ("db.c.updateMany({}, {$pullAll: {a: 1}})", "takes an array"),
                          ("db.c.updateMany({}, {$push: {a: {$each: [1], $sort: 1}}})", "$each"),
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
