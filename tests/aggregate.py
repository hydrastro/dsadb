#!/usr/bin/env python3
"""The Document API's aggregation pipeline against a model.

Random collections of documents (numbers, strings, null and missing
fields, arrays, nested objects, keys for $lookup) and random pipelines of
the stages the API has ($match with $expr, $sort, $skip, $limit,
$project, $addFields, $unset, $replaceRoot, $count, $group with every
accumulator, $sortByCount, $unwind, $lookup, $unionWith, $facet), with
random expressions of its operators. Each pipeline's documents must be
the model's, in the model's order where the pipeline defines one, as a
multiset where it does not (a $group's groups, until a $sort with keys
of its own orders them). The expressions keep to the kinds their
operators take (arithmetic of numbers, the string operators of
strings), so the model meets no error; errors() checks those apart, and
the stages' refusals.

Usage: aggregate.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import json
import math
import os
import random
import statistics
import sys

CHECKS = [0]
CONTEXT = {}
MISSING = object()

NUMS = [0, 1, 2, 3, -1, -2, 5, 7, 10, 12, 0.5, 1.5, -2.5, 4.5]
STRS = ["", "a", "b", "ab", "Zed", "x y", "q\"t", "12", "\u00e9", "abc"]
GROUPS = ["p", "q", "r", 1, 2, 2.5, None, True, False, "1"]
ELEMS = [1, 2, 2, 3, "x", None, 1.5, [1], {"a": 1}]
KEYS = [0, 1, 2, 3, None, [1, 2], [3], "1"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def documents_model():
    """tests/document.py's model of filters, for $match."""
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "document.py")
    spec = importlib.util.spec_from_file_location("document_model", here)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


DOC = documents_model()


class ModelError(Exception):
    pass


def check(got, want, what):
    CHECKS[0] += 1
    if not same(got, want):
        raise AssertionError((CONTEXT, what, got, want))


def same(a, b):
    if isinstance(a, bool) or isinstance(b, bool):
        return isinstance(a, bool) and isinstance(b, bool) and a == b
    if is_num(a) and is_num(b):
        return a == b or abs(a - b) <= 1e-9 * max(1.0, abs(a), abs(b))
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(same(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return type(a) == type(b) and a == b


# ---- values -------------------------------------------------------------------

def is_num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def get(doc, path):
    node = doc
    for part in path.split("."):
        if not isinstance(node, dict) or part not in node:
            return MISSING
        node = node[part]
    return node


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


def jeq(a, b):
    """jsonb's equality: by value, 1 and 1.0 one number."""
    if isinstance(a, bool) or isinstance(b, bool):
        return isinstance(a, bool) and isinstance(b, bool) and a == b
    if is_num(a) and is_num(b):
        return a == b
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(jeq(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(jeq(x, y) for x, y in zip(a, b))
    return type(a) == type(b) and a == b


def truth(v):
    if v is MISSING or v is None:
        return False
    if isinstance(v, bool):
        return v
    if is_num(v):
        return v != 0
    return True


def compare(op, a, b):
    if op in ("$eq", "$ne"):
        r = (a is MISSING and b is MISSING) if a is MISSING or b is MISSING else jeq(a, b)
        return r if op == "$eq" else not r
    ra, rb = rank(a), rank(b)
    if ra != rb:
        x, y = ra, rb
    elif ra < 2:
        x, y = 0, 0
    elif ra in (2, 3, 6):
        x, y = a, b
    else:
        raise AssertionError(("containers compared", a, b))
    return {"$gt": x > y, "$gte": x >= y, "$lt": x < y, "$lte": x <= y}[op]


def c_round(v):
    """C's round(): half away from zero."""
    r = math.floor(abs(v))
    if abs(v) - r >= 0.5:
        r += 1
    return math.copysign(r, v)


def number(v):
    if v is MISSING or v is None:
        return None
    if is_num(v):
        return float(v)
    raise ModelError("an arithmetic operator takes numbers")


def text(v):
    if v is MISSING or v is None:
        return None
    if isinstance(v, str):
        return v
    raise ModelError("a string operator takes strings")


def coerced(v):
    if v is MISSING or v is None:
        return ""
    if isinstance(v, str):
        return v
    raise ModelError("coerced")


def type_name(v):
    if v is MISSING:
        return "missing"
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "bool"
    if is_num(v):
        if isinstance(v, float) and not v.is_integer():
            return "double"
        return "int" if abs(v) < 2 ** 31 else "long"
    if isinstance(v, str):
        return "string"
    return "object" if isinstance(v, dict) else "array"


def ev(e, doc):
    """An expression's value of doc (MISSING for missing)."""
    if isinstance(e, str):
        if e == "$$ROOT":
            return doc
        if e == "$$REMOVE":
            return MISSING
        if e.startswith("$"):
            return get(doc, e[1:])
        return e
    if isinstance(e, list):
        return [None if x is MISSING else x for x in (ev(i, doc) for i in e)]
    if not isinstance(e, dict):
        return e
    if not e:
        return {}
    op = next(iter(e))
    if not op.startswith("$"):
        out = {}
        for k, x in e.items():
            v = ev(x, doc)
            if v is not MISSING:
                out[k] = v
        return out
    arg = e[op]
    if op == "$literal":
        return arg
    a = arg if isinstance(arg, list) else [arg]
    if op in ("$add", "$multiply", "$subtract", "$divide", "$mod", "$pow"):
        xs = [number(ev(x, doc)) for x in a]
        if any(x is None for x in xs):
            return None
        if op == "$add":
            r = 0.0
            for x in xs:
                r += x
            return r
        if op == "$multiply":
            r = 1.0
            for x in xs:
                r *= x
            return r
        x, y = xs
        if op == "$subtract":
            return x - y
        if op in ("$divide", "$mod") and y == 0:
            raise ModelError(op)
        if op == "$divide":
            return x / y
        if op == "$mod":
            return math.fmod(x, y)
        return x ** y
    if op in ("$abs", "$ceil", "$floor", "$sqrt", "$ln", "$exp"):
        x = number(ev(a[0], doc))
        if x is None:
            return None
        if (op == "$sqrt" and x < 0) or (op == "$ln" and x <= 0):
            raise ModelError(op)
        return {"$abs": abs, "$ceil": math.ceil, "$floor": math.floor, "$sqrt": math.sqrt, "$ln": math.log,
                "$exp": math.exp}[op](x)
    if op in ("$round", "$trunc"):
        x = number(ev(a[0], doc))
        scale = 10.0 ** number(ev(a[1], doc)) if len(a) > 1 else 1
        if x is None:
            return None
        y = x * scale
        if op == "$trunc":
            return math.trunc(y) / scale
        r = 2 * c_round(y / 2) if abs(y - math.trunc(y)) == 0.5 else c_round(y)
        return r / scale
    if op == "$concat":
        xs = [text(ev(x, doc)) for x in a]
        return None if any(x is None for x in xs) else "".join(xs)
    if op in ("$toUpper", "$toLower"):
        x = coerced(ev(a[0], doc))
        return x.upper() if op == "$toUpper" else x.lower()
    if op == "$strLenCP":
        x = text(ev(a[0], doc))
        if x is None:
            raise ModelError(op)
        return len(x)
    if op == "$substrCP":
        s = coerced(ev(a[0], doc))
        start, length = number(ev(a[1], doc)), number(ev(a[2], doc))
        if start is None or length is None or start < 0 or length < 0 or start != int(start) or \
                length != int(length):
            raise ModelError(op)
        return s[int(start):int(start) + int(length)]
    if op in ("$eq", "$ne", "$gt", "$gte", "$lt", "$lte"):
        return compare(op, ev(a[0], doc), ev(a[1], doc))
    if op == "$cmp":
        x, y = ev(a[0], doc), ev(a[1], doc)
        return 0 if compare("$eq", x, y) else -1 if compare("$lt", x, y) else 1
    if op == "$and":
        return all(truth(ev(x, doc)) for x in a)
    if op == "$or":
        return any(truth(ev(x, doc)) for x in a)
    if op == "$not":
        return not truth(ev(a[0], doc))
    if op == "$cond":
        c = [arg["if"], arg["then"], arg["else"]] if isinstance(arg, dict) else a
        return ev(c[1], doc) if truth(ev(c[0], doc)) else ev(c[2], doc)
    if op == "$switch":
        for branch in arg["branches"]:
            if truth(ev(branch["case"], doc)):
                return ev(branch["then"], doc)
        if "default" not in arg:
            raise ModelError(op)
        return ev(arg["default"], doc)
    if op == "$ifNull":
        for x in a[:-1]:
            v = ev(x, doc)
            if v is not MISSING and v is not None:
                return v
        return ev(a[-1], doc)
    if op == "$size":
        x = ev(a[0], doc)
        if not isinstance(x, list):
            raise ModelError(op)
        return len(x)
    if op == "$isArray":
        return isinstance(ev(a[0], doc), list)
    if op == "$arrayElemAt":
        x, i = ev(a[0], doc), number(ev(a[1], doc))
        if x is MISSING or x is None or i is None:
            return None
        if not isinstance(x, list) or i != int(i):
            raise ModelError(op)
        i = int(i)
        return x[i] if -len(x) <= i < len(x) else MISSING
    if op == "$in":
        x, arr = ev(a[0], doc), ev(a[1], doc)
        if not isinstance(arr, list):
            raise ModelError(op)
        return x is not MISSING and any(jeq(x, y) for y in arr)
    if op == "$concatArrays":
        xs = [ev(x, doc) for x in a]
        if any(x is MISSING or x is None for x in xs):
            return None
        if not all(isinstance(x, list) for x in xs):
            raise ModelError(op)
        return [y for x in xs for y in x]
    if op == "$type":
        return type_name(ev(a[0], doc))
    if op == "$toString":
        x = ev(a[0], doc)
        if x is MISSING or x is None:
            return None
        if isinstance(x, bool):
            return "true" if x else "false"
        if isinstance(x, str):
            return x
        raise ModelError(op)
    if op in ("$toDouble", "$toInt", "$toLong"):
        x = ev(a[0], doc)
        if x is MISSING or x is None:
            return None
        if isinstance(x, bool):
            return 1 if x else 0
        if is_num(x):
            return float(x) if op == "$toDouble" else float(math.trunc(x))
        raise ModelError(op)
    if op == "$toBool":
        x = ev(a[0], doc)
        return None if x is MISSING or x is None else truth(x)
    raise AssertionError(op)


# ---- the stages ---------------------------------------------------------------

def nested(parts, value):
    out = {}
    if len(parts) == 1:
        if value is not MISSING:
            out[parts[0]] = value
        return out
    out[parts[0]] = nested(parts[1:], value)
    return out


def set_field(doc, path, value):
    """MongoDB's way through objects; anything else on the way replaced
    by one, an array left as it is (as this API does)."""
    parts = path.split(".")
    node = doc
    for i, part in enumerate(parts[:-1]):
        child = node.get(part, MISSING)
        if isinstance(child, list):
            return
        if not isinstance(child, dict):
            node[part] = nested(parts[i + 1:], value)
            return
        node = child
    if value is MISSING:
        node.pop(parts[-1], None)
    else:
        node[parts[-1]] = value


def unset_field(doc, path):
    parts = path.split(".")
    node = doc
    for part in parts[:-1]:
        node = node.get(part) if isinstance(node, dict) else None
    if isinstance(node, dict):
        node.pop(parts[-1], None)


def flat(spec, prefix=""):
    """A specification's leaves as (path, value): nested objects of
    fields into their members."""
    out = []
    for k, v in spec.items():
        p = prefix + "." + k if prefix else k
        if isinstance(v, dict) and v and not next(iter(v)).startswith("$"):
            out.extend(flat(v, p))
        else:
            out.append((p, v))
    return out


def is_flag(v):
    return isinstance(v, (bool, int, float))


def project_inclusion(doc, root, leaves, top, keep_id):
    out = {}
    if top and keep_id and not any(p.split(".")[0] == "_id" for p, _ in leaves) and "_id" in doc:
        out["_id"] = doc["_id"]
    heads = []
    for p, _ in leaves:
        h = p.split(".")[0]
        if h not in heads:
            heads.append(h)
    for h in heads:
        below = [(p[len(h) + 1:], v) for p, v in leaves if p.startswith(h + ".")]
        leaf = [v for p, v in leaves if p == h]
        if leaf:
            v = leaf[0]
            if top and h == "_id" and is_flag(v) and not v:
                continue
            if is_flag(v):
                if h in doc:
                    out[h] = doc[h]
            else:
                r = ev(v, root)
                if r is not MISSING:
                    out[h] = r
            continue
        computed = any(not is_flag(v) for _, v in below)
        child = doc.get(h, MISSING)
        if computed:
            out[h] = project_inclusion(child if isinstance(child, dict) else {}, root, below, False, True)
        elif isinstance(child, dict):
            out[h] = project_inclusion(child, root, below, False, True)
    return out


def project(doc, spec):
    leaves = flat(spec)
    zeros = [p for p, v in leaves if is_flag(v) and not v and p != "_id"]
    keep_id = not any(p == "_id" and is_flag(v) and not v for p, v in leaves)
    rest = [p for p, v in leaves if p != "_id"]
    if zeros or (not rest and not keep_id):
        out = json.loads(json.dumps(doc))
        for p, v in leaves:
            if is_flag(v) and not v:
                unset_field(out, p)
        return out
    return project_inclusion(doc, doc, leaves, True, keep_id)


def add_fields(doc, spec):
    out = json.loads(json.dumps(doc))
    values = [(p, ev(v, doc)) for p, v in flat(spec)]
    for p, v in values:
        set_field(out, p, v)
    return out


def sort_key(doc, spec):
    key = []
    for field, direction in spec.items():
        x = get(doc, field)
        r = {2: 1, 3: 2, 4: 3, 5: 4, 6: 5}.get(rank(x), 0)
        num = float(x) if r == 1 else 0.0
        t = x if r == 2 else ("true" if x else "false") if r == 5 else ""
        for part in ((r,), (num,), (t,)):
            key.append(DOC.Desc(part) if direction < 0 else part)
    return key


def plain_key(doc, spec):
    return [k.k if isinstance(k, DOC.Desc) else k for k in sort_key(doc, spec)]


def lookup_match(local, foreign):
    local = None if local is MISSING else local
    foreign = None if foreign is MISSING else foreign
    for e in (local if isinstance(local, list) else [local]):
        if jeq(e, foreign) or (isinstance(foreign, list) and any(jeq(e, y) for y in foreign)):
            return True
    return False


def accumulate(name, arg, rows):
    if name == "$sum" and is_num(arg):
        return len(rows) * arg
    if name == "$count":
        return len(rows)
    values = [ev(arg, d) for d in rows]
    nums = [float(v) for v in values if is_num(v)]
    total = 0.0
    for x in nums:
        # Left to right, as SQL's SUM adds (Python's sum compensates).
        total += x
    if name == "$sum":
        return total
    if name == "$avg":
        return total / len(nums) if nums else None
    if name == "$stdDevPop":
        return statistics.pstdev(nums) if nums else None
    if name == "$stdDevSamp":
        return statistics.stdev(nums) if len(nums) > 1 else None
    if name in ("$min", "$max"):
        present = [v for v in values if v is not MISSING and v is not None]
        if not present:
            return None
        best = present[0]
        for v in present[1:]:
            if compare("$lt" if name == "$min" else "$gt", v, best):
                best = v
        return best
    if name in ("$first", "$last"):
        v = values[0] if name == "$first" else values[-1]
        return None if v is MISSING else v
    if name == "$push":
        return [v for v in values if v is not MISSING]
    if name == "$addToSet":
        out = []
        for v in values:
            if v is not MISSING and not any(jeq(v, y) for y in out):
                out.append(v)
        return out
    raise AssertionError(name)


def group(rows, spec):
    keys, groups = [], []
    for d in rows:
        k = ev(spec["_id"], d)
        k = None if k is MISSING else k
        for i, have in enumerate(keys):
            if jeq(have, k):
                groups[i].append(d)
                break
        else:
            keys.append(k)
            groups.append([d])
    out = []
    for k, g in zip(keys, groups):
        doc = {"_id": k}
        for field, acc in spec.items():
            if field != "_id":
                name, arg = next(iter(acc.items()))
                doc[field] = accumulate(name, arg, g)
        out.append(doc)
    return out


def unwind(rows, spec):
    if isinstance(spec, str):
        spec = {"path": spec}
    path = spec["path"][1:]
    index = spec.get("includeArrayIndex")
    preserve = spec.get("preserveNullAndEmptyArrays", False)
    out = []
    for d in rows:
        v = get(d, path)
        if isinstance(v, list) and v:
            for i, x in enumerate(v):
                n = json.loads(json.dumps(d))
                set_field(n, path, x)
                if index:
                    set_field(n, index, i)
                out.append(n)
        elif v is not MISSING and v is not None and not isinstance(v, list):
            n = json.loads(json.dumps(d))
            if index:
                set_field(n, index, None)
            out.append(n)
        elif preserve:
            n = json.loads(json.dumps(d))
            if isinstance(v, list):
                unset_field(n, path)
            if index:
                set_field(n, index, None)
            out.append(n)
    return out


def run(rows, stages, foreign, ordered):
    """The pipeline's documents and whether their order is defined."""
    for stage in stages:
        name, arg = next(iter(stage.items()))
        if name == "$match":
            expr = arg.get("$expr", MISSING)
            rest = {k: v for k, v in arg.items() if k != "$expr"}
            rows = [d for d in rows if DOC.matches(d, rest) and (expr is MISSING or truth(ev(expr, d)))]
        elif name == "$sort":
            keys = [plain_key(d, arg) for d in rows]
            if not ordered:
                ordered = len(set(json.dumps(k) for k in keys)) == len(keys)
            rows = sorted(rows, key=lambda d: sort_key(d, arg))
        elif name == "$skip":
            rows = rows[arg:]
        elif name == "$limit":
            rows = rows[:arg]
        elif name == "$project":
            rows = [project(d, arg) for d in rows]
        elif name in ("$addFields", "$set"):
            rows = [add_fields(d, arg) for d in rows]
        elif name == "$unset":
            names = [arg] if isinstance(arg, str) else arg
            out = []
            for d in rows:
                n = json.loads(json.dumps(d))
                for p in names:
                    unset_field(n, p)
                out.append(n)
            rows = out
        elif name in ("$replaceRoot", "$replaceWith"):
            out = []
            for d in rows:
                v = ev(arg["newRoot"] if name == "$replaceRoot" else arg, d)
                if not isinstance(v, dict):
                    raise ModelError(name)
                out.append(v)
            rows = out
        elif name == "$count":
            rows = [{arg: len(rows)}] if rows else []
            ordered = True
        elif name == "$group":
            rows = group(rows, arg)
            ordered = False
        elif name == "$sortByCount":
            rows = group(rows, {"_id": arg, "count": {"$sum": 1}})
            counts = [d["count"] for d in rows]
            ordered = len(set(counts)) == len(counts)
            rows.sort(key=lambda d: -d["count"])
        elif name == "$unwind":
            rows = unwind(rows, arg)
        elif name == "$lookup":
            out = []
            for d in rows:
                n = json.loads(json.dumps(d))
                local = get(d, arg["localField"])
                set_field(n, arg["as"], [f for f in foreign if lookup_match(local, get(f, arg["foreignField"]))])
                out.append(n)
            rows = out
        elif name == "$unionWith":
            other, other_ordered = run(list(foreign), arg.get("pipeline", []) if isinstance(arg, dict) else [],
                                       foreign, True)
            rows = rows + other
            ordered = ordered and other_ordered
        elif name == "$facet":
            doc = {}
            for k, sub in arg.items():
                got, sub_ordered = run(rows, sub, foreign, ordered)
                doc[k] = got
            rows = [doc]
        else:
            raise AssertionError(name)
    return rows, ordered


# ---- random pipelines -----------------------------------------------------------

FIELDS = {"_id": "num", "n": "num", "m": "num", "s": "str", "g": "scalar", "t": "any", "o": "obj", "o.x": "num",
          "o.y": "str", "b": "scalar", "k": "any"}


def document(rng, i):
    d = {"_id": i}
    if rng.random() < 0.85:
        d["n"] = rng.choice(NUMS + [None])
    if rng.random() < 0.85:
        d["m"] = rng.choice(NUMS + [None])
    if rng.random() < 0.85:
        d["s"] = rng.choice(STRS + [None])
    if rng.random() < 0.85:
        d["g"] = rng.choice(GROUPS)
    if rng.random() < 0.8:
        d["t"] = rng.choice([[], None, 3, "x", [rng.choice(ELEMS) for _ in range(rng.randint(1, 4))],
                             [rng.choice(ELEMS) for _ in range(rng.randint(1, 3))]])
    if rng.random() < 0.7:
        d["o"] = rng.choice([{"x": rng.choice(NUMS), "y": rng.choice(STRS)}, {"x": rng.choice(NUMS)}, {}, 5, "o",
                             None, {"x": rng.choice(NUMS), "z": {"w": 1}}])
    if rng.random() < 0.6:
        d["b"] = rng.choice([True, False])
    if rng.random() < 0.85:
        d["k"] = rng.choice(KEYS)
    return d


def foreign_document(rng):
    d = {}
    if rng.random() < 0.85:
        d["fk"] = rng.choice(KEYS + [[1, 3]])
    d["w"] = rng.choice(STRS)
    return d


def one(e):
    """A unary operator's operand: an array literal in an array of one."""
    return [e] if isinstance(e, list) else e


class Gen:
    def __init__(self, rng, env, sets=True):
        self.rng = rng
        self.env = dict(env)
        self.sets = sets

    def fields(self, *kinds):
        return sorted(f for f, k in self.env.items() if k in kinds)

    def field(self, *kinds):
        names = self.fields(*kinds)
        return "$" + self.rng.choice(names) if names else None

    def num(self, d=0):
        rng = self.rng
        f = self.field("num")
        k = rng.random()
        if d > 2 or k < 0.3:
            return f if f and rng.random() < 0.75 else rng.choice(NUMS)
        choice = rng.choice(["add", "sub", "mul", "div", "abs", "floor", "ceil", "trunc", "round", "mod", "size",
                             "len", "cmp", "cond", "ifnull", "toint", "todouble", "sqrt", "pow", "ln"])
        n = lambda: self.num(d + 1)
        if choice == "add":
            return {"$add": [n() for _ in range(rng.randint(1, 3))]}
        if choice == "sub":
            return {"$subtract": [n(), n()]}
        if choice == "mul":
            return {"$multiply": [n(), rng.choice([2, -1, 0.5, 3])]}
        if choice == "div":
            return {"$divide": [n(), rng.choice([2, -4, 0.5, 8])]}
        if choice in ("abs", "floor", "ceil", "trunc"):
            return {"$" + choice: n()}
        if choice == "round":
            return {"$round": [n()] + ([rng.choice([0, 1])] if rng.random() < 0.5 else [])}
        if choice == "mod":
            return {"$mod": [n(), rng.choice([2, 3, -4])]}
        if choice == "size":
            return {"$size": {"$cond": [{"$isArray": "$t"}, "$t", []]}}
        if choice == "len":
            return {"$strLenCP": {"$ifNull": [self.str(d + 1), ""]}}
        if choice == "cmp":
            return {"$cmp": [self.scalar(d + 1), rng.choice(GROUPS + NUMS)]}
        if choice == "cond":
            return {"$cond": [self.bool(d + 1), n(), n()]}
        if choice == "ifnull":
            return {"$ifNull": [n(), rng.choice(NUMS)]}
        if choice == "toint":
            return {"$toInt": n()}
        if choice == "todouble":
            return {"$toDouble": n()}
        if choice == "sqrt":
            return {"$sqrt": {"$abs": n()}}
        if choice == "pow":
            return {"$pow": [n(), rng.choice([0, 1, 2])]}
        return {"$ln": {"$add": [{"$abs": n()}, 1]}}

    def str(self, d=0):
        rng = self.rng
        f = self.field("str")
        if d > 2 or rng.random() < 0.35:
            return f if f and rng.random() < 0.75 else rng.choice(STRS)
        choice = rng.choice(["concat", "upper", "lower", "substr", "type", "tostring", "cond", "ifnull"])
        s = lambda: self.str(d + 1)
        if choice == "concat":
            return {"$concat": [s() for _ in range(rng.randint(1, 3))]}
        if choice == "upper":
            return {"$toUpper": s()}
        if choice == "lower":
            return {"$toLower": s()}
        if choice == "substr":
            return {"$substrCP": [s(), rng.randint(0, 3), rng.randint(0, 3)]}
        if choice == "type":
            return {"$type": one(self.any(d + 1))}
        if choice == "tostring":
            return {"$toString": rng.choice([s(), "$b"])}
        if choice == "cond":
            return {"$cond": {"if": self.bool(d + 1), "then": s(), "else": s()}}
        return {"$ifNull": [s(), rng.choice(STRS)]}

    def scalar(self, d=0):
        rng = self.rng
        k = rng.random()
        if k < 0.4:
            return self.field("scalar", "num", "str") or rng.choice(GROUPS)
        if k < 0.6:
            return self.num(d + 1)
        if k < 0.8:
            return self.str(d + 1)
        return self.bool(d + 1)

    def bool(self, d=0):
        rng = self.rng
        if d > 2:
            return rng.choice([True, False])
        choice = rng.choice(["eq", "ne", "order", "order", "and", "or", "not", "in", "isarray", "truth"])
        if choice in ("eq", "ne"):
            return {"$" + choice: [self.any(d + 1), rng.choice([self.any(d + 1)] + GROUPS)]}
        if choice == "order":
            return {rng.choice(["$gt", "$gte", "$lt", "$lte"]): [self.any(d + 1), rng.choice(GROUPS + NUMS + STRS)]}
        if choice in ("and", "or"):
            return {"$" + choice: [self.bool(d + 1) for _ in range(rng.randint(1, 3))]}
        if choice == "not":
            return {"$not": [self.bool(d + 1)]}
        if choice == "in":
            return {"$in": [self.any(d + 1), [rng.choice(GROUPS + NUMS + ELEMS) for _ in range(rng.randint(0, 3))]]}
        if choice == "isarray":
            return {"$isArray": one(self.any(d + 1))}
        return self.num(d + 1)

    def any(self, d=0):
        rng = self.rng
        k = rng.random()
        if d > 2 or k < 0.35:
            return self.field("num", "str", "scalar", "any", "obj") or rng.choice(GROUPS)
        choice = rng.choice(["num", "str", "bool", "object", "array", "elem", "literal", "concat", "tobool",
                             "switch", "root"])
        if choice == "num":
            return self.num(d + 1)
        if choice == "str":
            return self.str(d + 1)
        if choice == "bool":
            return self.bool(d + 1)
        if choice == "object":
            return {"a": self.num(d + 1), "b": self.str(d + 1)}
        if choice == "array":
            return [self.num(d + 1), self.scalar(d + 1)]
        if choice == "elem":
            return {"$arrayElemAt": [{"$cond": [{"$isArray": "$t"}, "$t", []]}, rng.randint(-2, 3)]}
        if choice == "literal":
            return {"$literal": rng.choice(GROUPS + [[1, 2], {"$x": 1}])}
        if choice == "concat":
            return {"$concatArrays": [{"$cond": [{"$isArray": "$t"}, "$t", []]}, [1, "y"]]}
        if choice == "tobool":
            return {"$toBool": one(self.scalar(d + 1))}
        if choice == "switch":
            spec = {"branches": [{"case": self.bool(d + 1), "then": self.scalar(d + 1)}
                                 for _ in range(rng.randint(1, 2))]}
            spec["default"] = rng.choice(GROUPS)
            return {"$switch": spec}
        return "$$ROOT" if d > 0 else self.num(d + 1)


def expr_kind(gen, kind):
    if kind == "num":
        return gen.num(), "num"
    if kind == "str":
        return gen.str(), "str"
    if kind == "bool":
        return gen.bool(), "scalar"
    return gen.any(), "any"


NEW = ["x", "y", "z", "w2", "v"]


def gen_stage(gen, ordered, rows, depth=0):
    """A random stage, kept to what is defined of the input's order."""
    rng = gen.rng
    names = ["$match", "$sort", "$project", "$addFields", "$set", "$unset", "$group", "$unwind", "$lookup",
             "$count", "$replaceRoot", "$sortByCount"]
    if ordered:
        names += ["$skip", "$limit", "$skip", "$limit"]
    if depth == 0:
        names += ["$facet", "$unionWith"]
    name = rng.choice(names)
    env = gen.env
    if name == "$match":
        f = {}
        for _ in range(rng.randint(0, 2)):
            fields = gen.fields("num", "str", "scalar", "any", "obj")
            if fields:
                f[rng.choice(fields)] = DOC.condition(rng)
        if rng.random() < 0.4 or not f:
            f["$expr"] = gen.bool()
        return {"$match": f}
    if name == "$sort":
        fields = gen.fields("num", "str", "scalar", "any", "obj")
        spec = {}
        for f in rng.sample(fields, min(len(fields), rng.randint(1, 2))):
            spec[f] = rng.choice([1, -1])
        return {"$sort": spec or {"_id": 1}}
    if name == "$skip":
        return {"$skip": rng.randint(0, 4)}
    if name == "$limit":
        return {"$limit": rng.randint(1, 8)}
    if name == "$project":
        fields = [f for f in gen.fields("num", "str", "scalar", "any", "obj") if f != "_id"]
        if rng.random() < 0.35 and fields:
            spec = {}
            for f in rng.sample(fields, min(len(fields), rng.randint(1, 3))):
                if not any(f.startswith(t + ".") or t.startswith(f + ".") for t in spec):
                    spec[f] = 0
            if rng.random() < 0.3:
                spec["_id"] = 0
            for f in spec:
                env.pop(f, None)
                for other in list(env):
                    if other.startswith(f + "."):
                        env.pop(other)
            return {"$project": spec}
        spec, new_env = {}, {}
        keep_id = rng.random() < 0.8
        if not keep_id:
            spec["_id"] = 0
        elif "_id" in env:
            new_env["_id"] = env["_id"]
        for f in rng.sample(fields, min(len(fields), rng.randint(0, 3))):
            head = f.split(".")[0]
            if any(t == head or t.startswith(f + ".") for t in spec if not isinstance(spec[t], dict)) or \
                    ("." not in f and (isinstance(spec.get(f), dict) or any(t.startswith(f + ".") for t in spec))):
                continue
            if "." in f and rng.random() < 0.5:
                head, rest = f.split(".", 1)
                spec.setdefault(head, {})
                if isinstance(spec[head], dict):
                    spec[head][rest] = rng.choice([1, True])
                    new_env[f] = env[f]
            elif f not in spec:
                spec[f] = 1
                new_env[f] = env[f]
        for _ in range(rng.randint(0 if spec else 1, 2)):
            name2 = rng.choice(NEW)
            e, kind = expr_kind(gen, rng.choice(["num", "str", "bool", "any"]))
            if isinstance(e, (bool, int, float)):
                e = {"$literal": e}
            if isinstance(e, dict) and e and not next(iter(e)).startswith("$"):
                # An object of fields in $project is a projection of its own.
                e = {"$ifNull": [e, None]}
            if name2 not in spec:
                spec[name2] = e
                new_env[name2] = kind
        if rng.random() < 0.2 and not any(t == "q" or t.startswith("q.") for t in spec):
            e, kind = expr_kind(gen, "num")
            if isinstance(e, (bool, int, float)):
                e = {"$literal": e}
            spec.setdefault("q", {})["r"] = e
            new_env["q.r"] = kind
        # A dotted path's object kept: its head stays an object field.
        for f in list(new_env):
            if "." in f:
                new_env.setdefault(f.split(".")[0], "obj")
        gen.env = new_env
        return {"$project": spec}
    if name in ("$addFields", "$set"):
        spec, kinds = {}, {}
        for _ in range(rng.randint(1, 3)):
            target = rng.choice(NEW + ["n", "s", "o.x", "o.n2"])
            if any(target == t or target.startswith(t + ".") or t.startswith(target + ".") for t in spec):
                continue
            e, k = expr_kind(gen, rng.choice(["num", "str", "bool", "any"]))
            if rng.random() < 0.1:
                e, k = "$$REMOVE", None
            spec[target] = e
            kinds[target] = k
        for target, k in kinds.items():
            if "." in target:
                head = target.split(".")[0]
                env[head] = "obj"
            if k is None:
                env.pop(target, None)
            else:
                env[target] = k
        return {name: spec}
    if name == "$unset":
        fields = [f for f in gen.fields("num", "str", "scalar", "any", "obj") if f != "_id"]
        if not fields:
            return {"$count": "c"}
        names = rng.sample(fields, min(len(fields), rng.randint(1, 2)))
        for f in names:
            env.pop(f, None)
            for other in list(env):
                if other.startswith(f + "."):
                    env.pop(other)
        return {"$unset": names[0] if len(names) == 1 and rng.random() < 0.5 else names}
    if name == "$group":
        k = rng.random()
        if k < 0.4:
            key = gen.field("scalar", "num", "str") or "$g"
        elif k < 0.55:
            key = {"a": gen.field("scalar", "num", "str") or "$g", "b": gen.field("scalar") or "$b"}
        elif k < 0.65:
            key = None
        else:
            key = gen.scalar()
        spec = {"_id": key}
        new_env = {"_id": "any"}
        accs = ["$sum", "$sum", "$avg", "$min", "$max", "$count", "$addToSet", "$stdDevPop", "$stdDevSamp"]
        if ordered:
            accs += ["$first", "$last", "$push", "$push"]
        for i in range(rng.randint(1, 4)):
            acc = rng.choice(accs)
            field = "a%d" % i
            if acc == "$count":
                spec[field] = {"$count": {}}
                new_env[field] = "num"
            elif acc == "$sum" and rng.random() < 0.4:
                spec[field] = {"$sum": rng.choice([1, 2, 0.5])}
                new_env[field] = "num"
            elif acc in ("$sum", "$avg"):
                spec[field] = {acc: gen.num()}
                new_env[field] = "num"
            elif acc in ("$stdDevPop", "$stdDevSamp"):
                spec[field] = {acc: gen.field("num") or "$n"}
                new_env[field] = "num"
            elif acc in ("$min", "$max"):
                spec[field] = {acc: gen.scalar()}
                new_env[field] = "scalar"
            elif acc in ("$first", "$last"):
                spec[field] = {acc: gen.scalar()}
                new_env[field] = "scalar"
            elif acc == "$push":
                e = gen.any()
                while isinstance(e, list):
                    e = gen.any()
                spec[field] = {acc: e}
                new_env[field] = "any"
            elif gen.sets:
                spec[field] = {acc: gen.scalar()}
                new_env[field] = "set"
        gen.env = new_env
        return {"$group": spec}
    if name == "$sortByCount":
        key = gen.field("scalar", "num", "str") or "$g"
        gen.env = {"_id": "any", "count": "num"}
        return {"$sortByCount": key}
    if name == "$unwind":
        fields = gen.fields("any")
        path = "$" + (rng.choice(fields) if fields else "t")
        spec = {"path": path}
        if rng.random() < 0.4:
            spec["includeArrayIndex"] = rng.choice(["i", "idx"])
            env[spec["includeArrayIndex"]] = "num"
        if rng.random() < 0.4:
            spec["preserveNullAndEmptyArrays"] = rng.choice([True, False])
        env[path[1:]] = "any"
        return {"$unwind": spec if len(spec) > 1 or rng.random() < 0.5 else path}
    if name == "$lookup":
        local = rng.choice(gen.fields("any", "scalar", "num") or ["k"])
        target = rng.choice(["m", "j", "o.l"])
        env[target] = "any"
        if "." in target:
            env["o"] = "obj"
        return {"$lookup": {"from": "f", "localField": local, "foreignField": rng.choice(["fk", "w", "fk", "zz"]),
                            "as": target}}
    if name == "$count":
        gen.env = {"c": "num"}
        return {"$count": "c"}
    if name == "$replaceRoot":
        e = {"a": gen.num(), "b": gen.str(), "c": gen.field("any", "scalar") or "$g"}
        gen.env = {"a": "num", "b": "str", "c": "any"}
        return rng.choice([{"$replaceRoot": {"newRoot": e}}, {"$replaceWith": e}])
    if name == "$unionWith":
        sub = []
        if rng.random() < 0.5:
            sub.append({"$match": {"fk": DOC.condition(rng)}})
        if rng.random() < 0.5:
            sub.append({"$project": {"w": 1, "fk": 1, "n": {"$literal": 1}}})
        for f in ("w", "fk"):
            env.setdefault(f, "any")
        return {"$unionWith": {"coll": "f", "pipeline": sub}} if sub or rng.random() < 0.5 else {"$unionWith": "f"}
    # $facet: two sub-pipelines over the same input, the last stage.
    facets = {}
    for name2 in ("one", "two"):
        sub_gen = Gen(rng, env, sets=False)
        stages = []
        sub_rows, sub_ordered = rows, ordered
        for _ in range(rng.randint(1, 3)):
            stage = gen_stage(sub_gen, sub_ordered, sub_rows, depth + 1)
            stages.append(stage)
            sub_rows, sub_ordered = run(sub_rows, [stage], FOREIGN[0], sub_ordered)
        facets[name2] = stages
    gen.facet_sets = [f for f, k in env.items() if k == "set"]
    gen.env = {"one": "facet", "two": "facet"}
    return {"$facet": facets}


FOREIGN = [[]]


def canonical(v):
    if isinstance(v, bool) or v is None or isinstance(v, str):
        return v
    if is_num(v):
        # To sort by: floats as far as the comparison tells them apart.
        return int(v) if float(v).is_integer() else float("%.9g" % v)
    if isinstance(v, list):
        return [canonical(x) for x in v]
    return {k: canonical(x) for k, x in v.items()}


def normalized(docs, env, ordered, inner_sets=()):
    """Docs as compared: sets' elements in one order; the documents too
    where their order is not defined (a facet's, of sets inner_sets)."""
    out = []
    for d in docs:
        d = json.loads(json.dumps(d))
        for f, kind in env.items():
            if kind == "set" and isinstance(d.get(f), list):
                d[f] = sorted(d[f], key=lambda x: json.dumps(canonical(x), sort_keys=True))
            if kind in ("facet", "list") and isinstance(d.get(f), list):
                d[f] = normalized(d[f], {k: "set" for k in inner_sets}, kind == "list")
        out.append(d)
    if not ordered:
        out.sort(key=lambda x: json.dumps(canonical(x), sort_keys=True))
    return out


def shell(v):
    return json.dumps(v)


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    for seed in range(rounds):
        rng = random.Random(seed)
        CONTEXT.clear()
        CONTEXT["seed"] = seed
        db = dsadb.connect()
        db.execute("db.createCollection('c')")
        db.execute("db.createCollection('f')")
        rows = [document(rng, i) for i in range(1, rng.randint(20, 60))]
        foreign = [foreign_document(rng) for _ in range(rng.randint(5, 15))]
        FOREIGN[0] = foreign
        db.execute("db.c.insertMany(%s)" % shell(rows))
        db.execute("db.f.insertMany(%s)" % shell(foreign))
        for step in range(150):
            CONTEXT["step"] = step
            gen = Gen(rng, FIELDS)
            stages = []
            model_rows, ordered = rows, True
            for _ in range(rng.randint(1, 5)):
                stage = gen_stage(gen, ordered, model_rows)
                stages.append(stage)
                model_rows, ordered = run(model_rows, [stage], foreign, ordered)
                if "$facet" in stage:
                    break
            q = "db.c.aggregate(%s)" % shell(stages)
            CONTEXT["query"] = q
            got = [json.loads(d) for (d,) in db.execute(q)]
            env = gen.env
            facet_env = {}
            if "$facet" in stages[-1]:
                # Each facet's documents: their order as its pipeline left it.
                for name, sub in stages[-1]["$facet"].items():
                    before, before_ordered = run(rows, stages[:-1], foreign, True)
                    _, sub_ordered = run(before, sub, foreign, before_ordered)
                    facet_env[name] = "list" if sub_ordered else "facet"
                env = facet_env
            sets = getattr(gen, "facet_sets", ())
            check(normalized(got, env, ordered, sets), normalized(model_rows, env, ordered, sets), "pipeline")
        db.close()
    samples(dsadb)
    errors(dsadb)
    print("aggregate: %d checks passed" % CHECKS[0])


def samples(dsadb):
    """$sample: as many as asked (or all), each one of the input's."""
    db = dsadb.connect()
    db.execute("db.createCollection('c')")
    db.execute("db.c.insertMany(%s)" % json.dumps([{"_id": i, "v": i * i} for i in range(30)]))
    for size in (0, 1, 5, 30, 40):
        got = [json.loads(d) for (d,) in db.execute("db.c.aggregate([{$sample: {size: %d}}])" % size)]
        check(len(got), min(size, 30), ("sample size", size))
        check(len({d["_id"] for d in got}), len(got), "a sample's documents once each")
        for d in got:
            check(d["v"], d["_id"] ** 2, "a sample's document whole")
    db.close()


def errors(dsadb):
    db = dsadb.connect()
    db.execute("db.createCollection('c')")
    db.execute("db.c.insertMany([{a: 1, s: 'x', t: [1]}, {a: 'two', s: 3, t: 5}])")
    for bad, fragment in (
            ("db.c.aggregate([{$project: {x: {$add: ['$a', 1]}}}])", "takes numbers"),
            ("db.c.aggregate([{$project: {x: {$concat: ['$s', 'y']}}}])", "takes strings"),
            ("db.c.aggregate([{$project: {x: {$divide: [1, 0]}}}])", "by zero"),
            ("db.c.aggregate([{$project: {x: {$mod: [1, 0]}}}])", "by zero"),
            ("db.c.aggregate([{$project: {x: {$size: '$t'}}}])", "takes an array"),
            ("db.c.aggregate([{$project: {x: {$sqrt: -1}}}])", "negative"),
            ("db.c.aggregate([{$project: {x: {$strLenCP: '$nothing'}}}])", "string is wanted"),
            ("db.c.aggregate([{$project: {x: {$in: [1, '$s']}}}])", "takes an array"),
            ("db.c.aggregate([{$project: {x: {$toInt: 'abc'}}}])", "that is no"),
            ("db.c.aggregate([{$project: {x: {$switch: {branches: [{case: false, then: 1}]}}}}])", "no default"),
            ("db.c.aggregate([{$replaceRoot: {newRoot: '$a'}}])", "no document"),
            ("db.c.aggregate([{$project: {a: 1, s: 0}}])", "not both"),
            ("db.c.aggregate([{$project: {}}])", "object of fields"),
            ("db.c.aggregate([{$group: {n: {$sum: 1}}}])", "needs an _id"),
            ("db.c.aggregate([{$group: {_id: null, n: {$median: '$a'}}}])", "accumulator"),
            ("db.c.aggregate([{$group: {_id: null, n: {$sum: ['$a', 1]}}}])", "one expression"),
            ("db.c.aggregate([{$group: {_id: null, 'a.b': {$sum: 1}}}])", "no dot"),
            ("db.c.aggregate([{$project: {x: {$bogus: 1}}}])", "does not support"),
            ("db.c.aggregate([{$out: 'other'}])", "does not support"),
            ("db.c.aggregate([{$match: {a: 1}, $limit: 1}])", "one $stage"),
            ("db.c.aggregate([{$limit: 0}])", "above 0"),
            ("db.c.aggregate([{$skip: -1}])", "count"),
            ("db.c.aggregate([{$unwind: 't'}])", "field path"),
            ("db.c.aggregate([{$addFields: {a: 1, 'a.b': 2}}])", "twice"),
            ("db.c.aggregate([{$project: {x: '$$NOW'}}])", "unknown variable"),
            ("db.c.aggregate([{$project: {x: '$a..b'}}])", "field path"),
            ("db.c.aggregate([{$facet: {a: [{$facet: {b: []}}]}}])", "$facet does not take"),
            ("db.c.aggregate([{$lookup: {from: 'c', as: 'x', pipeline: []}}])", "not a pipeline"),
            ("db.c.aggregate({$match: {}})", "array of stages"),
            ("db.c.find({$expr: {$add: ['$s', 1]}})", "takes numbers")):
        try:
            db.execute(bad)
        except dsadb.Error as e:
            CHECKS[0] += 1
            assert fragment in str(e), (bad, str(e))
        else:
            raise AssertionError(("no error", bad))
    # And the values the random pipelines leave aside: numbers coerced to
    # text, conversions of strings, ObjectIds and dates.
    db.execute("db.c.insertOne({_id: {$oid: '65a1b2c3d4e5f60718293a01'}, d: {$date: '2024-01-02T03:04:05.678Z'}, "
               "n: 2.5, i: 7, big: 3000000000, str: '12.5'})")
    q = ("db.c.aggregate([{$match: {i: 7}}, {$project: {_id: 0, id: {$toString: '$_id'}, d: {$toString: '$d'}, "
         "u: {$toUpper: '$n'}, ti: {$type: '$i'}, tb: {$type: '$big'}, td: {$type: '$n'}, to: {$type: '$_id'}, "
         "tdate: {$type: '$d'}, dbl: {$toDouble: '$str'}, int: {$toInt: '$n'}, r: [{$round: [2.5]}, "
         "{$round: [3.5]}, {$round: [-2.5]}, {$round: [2.25, 1]}, {$trunc: [-2.7]}], idx: {$arrayElemAt: "
         "[[1, 2, 3], -1]}, out: {$arrayElemAt: [[1], 5]}, cat: {$concatArrays: [[1], [2, 3]]}, "
         "sw: {$switch: {branches: [{case: {$gt: ['$i', 5]}, then: 'big'}], default: 'small'}}}}])")
    got = [json.loads(d) for (d,) in db.execute(q)]
    check(got, [{"id": "65a1b2c3d4e5f60718293a01", "d": "2024-01-02T03:04:05.678Z", "u": "2.5", "ti": "int",
                 "tb": "long", "td": "double", "to": "objectId", "tdate": "date", "dbl": 12.5, "int": 2,
                 "r": [2, 4, -2, 2.2, -2], "idx": 3, "cat": [1, 2, 3], "sw": "big"}], "the values apart")
    db.close()


if __name__ == "__main__":
    main()
