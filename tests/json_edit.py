#!/usr/bin/env python3
"""json_type, json_set and json_remove against a model in Python.

Random documents (nested objects and arrays, keys that need escapes,
odd whitespace), random paths that exist, are missing, cross arrays or
pass through scalars, and random values. Every result must parse, and
equal the model's edit of the parsed document: set replaces an item or
adds a member (and missing parent objects), never touching arrays'
missing slots or values that are no object; remove takes the item out.

Usage: json_edit.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import json
import random
import sys

CHECKS = [0]

KEYS = ["a", "b", "c", "key", "x_1", "with space", "dot.ted", 'q"uote', "back\\slash", "\u00e9"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def value(rng, depth):
    k = rng.random()
    if depth > 3 or k < 0.45:
        return rng.choice([None, True, False, 0, -7, 2.5, 1e20, "", "s", "two words", 'q"', "\u00e9t\u00e9"])
    if k < 0.75:
        return {rng.choice(KEYS): value(rng, depth + 1) for _ in range(rng.randint(0, 4))}
    return [value(rng, depth + 1) for _ in range(rng.randint(0, 4))]


def spaced(rng, doc):
    text = json.dumps(doc, ensure_ascii=rng.random() < 0.5,
                      separators=rng.choice([(",", ":"), (", ", ": "), (" ,", " : ")]))
    return (" " * rng.randint(0, 2)) + text + ("\n" * rng.randint(0, 1))


def path_of(steps):
    out = "$"
    for s in steps:
        out += "[%d]" % s if isinstance(s, int) else "." + json.dumps(s)
    return out


def random_path(rng, doc):
    steps = []
    node = doc
    for _ in range(rng.randint(1, 4)):
        if isinstance(node, dict) and node and rng.random() < 0.7:
            k = rng.choice(list(node))
            steps.append(k)
            node = node[k]
        elif isinstance(node, list) and node and rng.random() < 0.7:
            i = rng.randrange(len(node))
            steps.append(i)
            node = node[i]
        else:
            steps.append(rng.choice(KEYS) if rng.random() < 0.8 else rng.randint(0, 5))
            node = None
    return steps


def lookup(doc, steps):
    node = doc
    for s in steps:
        if isinstance(s, int):
            if not isinstance(node, list) or s >= len(node):
                return False, None
            node = node[s]
        else:
            if not isinstance(node, dict) or s not in node:
                return False, None
            node = node[s]
    return True, node


def model_set(doc, steps, new):
    found, _ = lookup(doc, steps)
    if found:
        if not steps:
            return new
        parent = lookup(doc, steps[:-1])[1]
        parent[steps[-1]] = new
        return doc
    last = steps[-1]
    if isinstance(last, int):
        return doc
    pfound, parent = lookup(doc, steps[:-1])
    if not pfound:
        if len(steps) == 1:
            return doc
        before = json.dumps(doc)
        doc = model_set(doc, steps[:-1], {})
        if json.dumps(doc) == before:
            return doc
        parent = lookup(doc, steps[:-1])[1]
    if not isinstance(parent, dict):
        return doc
    parent[last] = new
    return doc


def model_remove(doc, steps):
    found, _ = lookup(doc, steps)
    if not found or not steps:
        return doc
    parent = lookup(doc, steps[:-1])[1]
    if isinstance(steps[-1], int):
        del parent[steps[-1]]
    else:
        del parent[steps[-1]]
    return doc


def kind(v):
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "boolean"
    if isinstance(v, (int, float)):
        return "number"
    if isinstance(v, str):
        return "string"
    return "array" if isinstance(v, list) else "object"


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    db = dsadb.connect()
    rng = random.Random(7)
    for r in range(rounds):
        doc = {rng.choice(KEYS): value(rng, 1) for _ in range(rng.randint(0, 5))}
        text = spaced(rng, doc)
        steps = random_path(rng, doc)
        path = path_of(steps)
        found, item = lookup(doc, steps)
        got = db.execute("SELECT json_type(?, ?)", (text, path))[0][0]
        CHECKS[0] += 1
        assert got == (kind(item) if found else None), (r, text, path, got)
        new = value(rng, 2)
        got = db.execute("SELECT json_set(?, ?, ?)", (text, path, json.dumps(new)))[0][0]
        want = model_set(json.loads(text), steps, new)
        CHECKS[0] += 1
        assert json.loads(got) == want, (r, text, path, new, got, want)
        got = db.execute("SELECT json_remove(?, ?)", (text, path))[0][0]
        want = model_remove(json.loads(text), steps)
        CHECKS[0] += 1
        assert json.loads(got) == want, (r, text, path, got, want)
    for bad in (("SELECT json_set('{\"a\":1}', '$.a', 'nope')", "JSON value"),
                ("SELECT json_set('{', '$.a', '1')", "invalid JSON"),
                ("SELECT json_remove('[1', '$[0]')", "invalid JSON")):
        try:
            db.execute(bad[0])
        except dsadb.Error as e:
            CHECKS[0] += 1
            assert bad[1] in str(e), (bad, str(e))
        else:
            raise AssertionError(("no error", bad[0]))
    assert db.execute("SELECT json_set(NULL, '$.a', '1'), json_set('{}', '$.a', NULL), json_type('{}', NULL)") == \
        [(None, None, None)]
    print("json edits: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
