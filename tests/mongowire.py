#!/usr/bin/env python3
"""dsadb --serve --mongo-port: MongoDB's wire protocol over the Document API.

A client of the protocol's own, message by message (a small BSON codec
of this file): OP_QUERY's handshake, OP_MSG's hello, ping and buildInfo,
insert with a document sequence, find in batches through getMore and
killCursors, update, delete, count, aggregate (a count, groups in
batches, the stages refused), distinct, the errors (an unknown command,
an operator the API has not, a duplicate _id among write errors, an
ordered insert stopping there), a message asking for no reply, and a
malformed one. With pymongo installed, the driver too: random documents
of every BSON type the tables keep, random filters, sorts, updates,
upserts, deletes and findAndModify against a model of the Document
API's rules, arrays by their elements and the array update operators,
projections, indexes, databases as schemas; random
aggregation pipelines against aggregate.py's model; and, with psycopg,
an update waiting for a PostgreSQL connection's row lock.

Usage: mongowire.py DSADB_CLI [SEED]
"""
import datetime
import os
import random
import socket
import struct
import subprocess
import sys
import tempfile
import time

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        if isinstance(got, dict) and isinstance(want, dict):
            keys = sorted(set(got) | set(want), key=repr)
            diff = [(k, got.get(k), want.get(k)) for k in keys if got.get(k) != want.get(k)]
            raise AssertionError((context, "differ at", diff[:3]))
        raise AssertionError((context, got, want))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, directory):
        self.port = free_port()
        self.mongo = free_port()
        self.log = tempfile.TemporaryFile(mode="w+")
        self.process = subprocess.Popen([program, "--database", directory, "--serve", "--host", "127.0.0.1",
                                         "--port", str(self.port), "--mongo-port", str(self.mongo), "--no-socket"],
                                        stdin=subprocess.DEVNULL, stderr=self.log, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.mongo), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def stop(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.log.seek(0)
        text = self.log.read()
        for found in ("ERROR: AddressSanitizer", "runtime error", "LeakSanitizer"):
            assert found not in text, text


# ---- a small BSON codec ---------------------------------------------------

class ObjectId(bytes):
    pass


def bson(doc):
    out = b""
    for key, value in doc.items():
        k = key.encode() + b"\0"
        if isinstance(value, bool):
            out += b"\x08" + k + (b"\x01" if value else b"\x00")
        elif isinstance(value, int):
            if -2 ** 31 <= value < 2 ** 31:
                out += b"\x10" + k + struct.pack("<i", value)
            else:
                out += b"\x12" + k + struct.pack("<q", value)
        elif isinstance(value, float):
            out += b"\x01" + k + struct.pack("<d", value)
        elif isinstance(value, str):
            v = value.encode()
            out += b"\x02" + k + struct.pack("<i", len(v) + 1) + v + b"\0"
        elif value is None:
            out += b"\x0a" + k
        elif isinstance(value, ObjectId):
            out += b"\x07" + k + bytes(value)
        elif isinstance(value, datetime.datetime):
            ms = int((value - datetime.datetime(1970, 1, 1)).total_seconds() * 1000)
            out += b"\x09" + k + struct.pack("<q", ms)
        elif isinstance(value, dict):
            out += b"\x03" + k + bson(value)
        elif isinstance(value, list):
            out += b"\x04" + k + bson({str(i): v for i, v in enumerate(value)})
        else:
            raise TypeError(value)
    return struct.pack("<i", len(out) + 5) + out + b"\0"


def unbson(data, at=0, array=False):
    size = struct.unpack_from("<i", data, at)[0]
    end = at + size - 1
    at += 4
    out = {}
    while at < end:
        kind = data[at]
        at += 1
        z = data.index(b"\0", at)
        key = data[at:z].decode()
        at = z + 1
        if kind == 0x01:
            value = struct.unpack_from("<d", data, at)[0]
            at += 8
        elif kind == 0x02:
            n = struct.unpack_from("<i", data, at)[0]
            value = data[at + 4:at + 4 + n - 1].decode()
            at += 4 + n
        elif kind in (0x03, 0x04):
            n = struct.unpack_from("<i", data, at)[0]
            value = unbson(data, at, kind == 0x04)
            at += n
        elif kind == 0x07:
            value = ObjectId(data[at:at + 12])
            at += 12
        elif kind == 0x08:
            value = data[at] == 1
            at += 1
        elif kind == 0x09:
            value = datetime.datetime(1970, 1, 1) + datetime.timedelta(
                milliseconds=struct.unpack_from("<q", data, at)[0])
            at += 8
        elif kind == 0x0a:
            value = None
        elif kind == 0x10:
            value = struct.unpack_from("<i", data, at)[0]
            at += 4
        elif kind == 0x12:
            value = struct.unpack_from("<q", data, at)[0]
            at += 8
        else:
            raise ValueError("BSON type %#x" % kind)
        out[key] = value
    assert at == end, (at, end)
    return [out[k] for k in sorted(out, key=int)] if array else out


class Wire:
    """One connection, OP_MSG by OP_MSG."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.request = 0

    def send(self, op, body):
        self.request += 1
        self.sock.sendall(struct.pack("<iiii", 16 + len(body), self.request, 0, op) + body)
        return self.request

    def read(self):
        head = self.recv(16)
        length, request, answering, op = struct.unpack("<iiii", head)
        return answering, op, self.recv(length - 16)

    def recv(self, n):
        data = b""
        while len(data) < n:
            part = self.sock.recv(n - len(data))
            if not part:
                raise EOFError
            data += part
        return data

    def command(self, doc, sequences=(), flags=0):
        body = struct.pack("<I", flags) + b"\x00" + bson(doc)
        for name, docs in sequences:
            payload = name.encode() + b"\0" + b"".join(bson(d) for d in docs)
            body += b"\x01" + struct.pack("<i", 4 + len(payload)) + payload
        request = self.send(2013, body)
        if flags & 2:
            return None
        answering, op, reply = self.read()
        check((answering, op), (request, 2013), "a reply to the request")
        assert reply[:5] == b"\0\0\0\0\0", reply[:5]
        return unbson(reply, 5)

    def close(self):
        self.sock.close()


def raw(port):
    w = Wire(port)
    # The first handshake, as drivers send it: OP_QUERY to admin.$cmd.
    q = struct.pack("<i", 0) + b"admin.$cmd\0" + struct.pack("<ii", 0, -1) + bson({"isMaster": 1, "helloOk": True})
    request = w.send(2004, q)
    answering, op, reply = w.read()
    check((answering, op), (request, 1), "OP_REPLY to OP_QUERY")
    flags, cursor, start, count = struct.unpack_from("<iqii", reply)
    check((cursor, count), (0, 1), "one document")
    hello = unbson(reply, 20)
    check((hello["ismaster"], hello["ok"], hello["maxWireVersion"] >= 7), (True, 1.0, True), "isMaster")
    check(w.command({"hello": 1, "$db": "admin"})["isWritablePrimary"], True, "hello")
    check(w.command({"ping": 1, "$db": "admin"}), {"ok": 1.0}, "ping")
    check(w.command({"buildInfo": 1, "$db": "admin"})["versionArray"][0], 7, "buildInfo")
    oid = ObjectId(bytes(range(12)))
    docs = [{"_id": oid, "a": 1, "s": "x"}] + [{"_id": i, "a": i, "s": "y%d" % i} for i in range(2, 230)]
    r = w.command({"insert": "items", "$db": "raw", "ordered": True}, [("documents", docs)])
    check((r["ok"], r["n"]), (1.0, len(docs)), "insert of a document sequence")
    r = w.command({"find": "items", "filter": {"a": {"$gte": 100}}, "sort": {"a": 1}, "batchSize": 50, "$db": "raw"})
    batch, cursor = r["cursor"]["firstBatch"], r["cursor"]["id"]
    check((len(batch), batch[0]["a"], r["cursor"]["ns"]), (50, 100, "raw.items"), "a first batch")
    seen = [d["a"] for d in batch]
    while cursor:
        r = w.command({"getMore": cursor, "collection": "items", "batchSize": 60, "$db": "raw"})
        seen += [d["a"] for d in r["cursor"]["nextBatch"]]
        cursor = r["cursor"]["id"]
    check(seen, list(range(100, 230)), "getMore to the end")
    r = w.command({"find": "items", "filter": {}, "batchSize": 2, "$db": "raw"})
    k = w.command({"killCursors": "items", "cursors": [r["cursor"]["id"]], "$db": "raw"})
    check(k["cursorsKilled"], [r["cursor"]["id"]], "killCursors")
    check(w.command({"getMore": r["cursor"]["id"], "collection": "items", "$db": "raw"})["code"], 43,
          "a killed cursor")
    check(w.command({"find": "items", "filter": {"_id": oid}, "$db": "raw"})["cursor"]["firstBatch"],
          [{"_id": oid, "a": 1, "s": "x"}], "an ObjectId filter")
    r = w.command({"update": "items", "$db": "raw"},
                  [("updates", [{"q": {"a": {"$lt": 10}}, "u": {"$inc": {"a": 1000}}, "multi": True}])])
    check((r["n"], r["nModified"]), (9, 9), "updateMany")
    r = w.command({"delete": "items", "$db": "raw"}, [("deletes", [{"q": {"a": {"$gte": 1000}}, "limit": 0}])])
    check(r["n"], 9, "deleteMany")
    check(w.command({"count": "items", "query": {"s": {"$in": ["y20", "y21", "nope"]}}, "$db": "raw"})["n"], 2,
          "count")
    r = w.command({"aggregate": "items", "pipeline": [{"$match": {"a": {"$lt": 50}}},
                                                       {"$group": {"_id": 1, "n": {"$sum": 1}}}],
                   "cursor": {}, "$db": "raw"})
    check(r["cursor"]["firstBatch"], [{"_id": 1, "n": 40}], "an aggregate count")
    r = w.command({"aggregate": "items", "pipeline": [
        {"$match": {"a": {"$lt": 40}}},
        {"$group": {"_id": {"$mod": ["$a", 3]}, "n": {"$sum": 1}, "top": {"$max": "$a"}}},
        {"$sort": {"_id": 1}}], "cursor": {"batchSize": 2}, "$db": "raw"})
    check(r["cursor"]["firstBatch"], [{"_id": 0, "n": 10, "top": 39}, {"_id": 1, "n": 10, "top": 37}],
          "an aggregate's groups")
    more = w.command({"getMore": r["cursor"]["id"], "collection": "items", "$db": "raw"})["cursor"]["nextBatch"]
    check(more, [{"_id": 2, "n": 10, "top": 38}], "the rest of them by getMore")
    for stage in ({"$out": "copy"}, {"$merge": {"into": "copy"}}, {"$bogus": 1}):
        check(w.command({"aggregate": "items", "pipeline": [stage], "cursor": {}, "$db": "raw"})["code"], 2,
              ("a stage refused", stage))
    check(w.command({"distinct": "items", "key": "s", "query": {"a": {"$lt": 13}}, "$db": "raw"})["values"],
          ["y10", "y11", "y12"], "distinct")
    # Errors.
    check(w.command({"nonsense": 1, "$db": "raw"})["code"], 59, "an unknown command")
    check(w.command({"find": "items", "filter": {"a": {"$where": "1"}}, "$db": "raw"})["code"], 2,
          "an operator the API has not")
    r = w.command({"insert": "items", "ordered": True, "$db": "raw"},
                  [("documents", [{"_id": 900}, {"_id": 150}, {"_id": 901}])])
    check((r["n"], r["writeErrors"][0]["index"], r["writeErrors"][0]["code"]), (1, 1, 11000),
          "an ordered insert stops at a duplicate")
    r = w.command({"insert": "items", "ordered": False, "$db": "raw"},
                  [("documents", [{"_id": 902}, {"_id": 150}, {"_id": 903}])])
    check((r["n"], [e["index"] for e in r["writeErrors"]]), (2, [1]), "an unordered one goes on")
    check(w.command({"count": "items", "query": {"_id": {"$in": [900, 901, 902, 903]}}, "$db": "raw"})["n"], 3,
          "what each kept")
    # moreToCome: a write with no reply, seen by the next command.
    w.command({"insert": "items", "$db": "raw"}, [("documents", [{"_id": 990, "a": -1}])], flags=2)
    check(w.command({"count": "items", "query": {"a": -1}, "$db": "raw"})["n"], 1, "a write asking no reply")
    check(w.command({"find": "nothing", "filter": {}, "$db": "nodb"})["cursor"]["firstBatch"], [],
          "a missing database's collection is empty")
    names = w.command({"listCollections": 1, "nameOnly": True, "$db": "raw"})["cursor"]["firstBatch"]
    check([n["name"] for n in names], ["items"], "listCollections")
    check("raw" in [d["name"] for d in w.command({"listDatabases": 1, "$db": "admin"})["databases"]], True,
          "listDatabases")
    check(w.command({"drop": "items", "$db": "raw"})["ok"], 1.0, "drop")
    check(w.command({"dropDatabase": 1, "$db": "raw"})["ok"], 1.0, "dropDatabase")
    # A message too short to be one closes the connection.
    w.sock.sendall(struct.pack("<iiii", 8, 1, 0, 2013))
    try:
        w.sock.settimeout(5)
        data = w.sock.recv(16)
    except (ConnectionResetError, socket.timeout):
        data = b""
    check(data, b"", "a malformed message closes the connection")
    w.close()


# ---- the driver -------------------------------------------------------------

def driver(port, rng):
    import bson as pybson
    import pymongo
    client = pymongo.MongoClient("127.0.0.1", port, serverSelectionTimeoutMS=5000)
    check(client.server_info()["ok"], 1.0, "server_info")
    db = client["model%d" % rng.randrange(1000)]
    coll = db.things
    model = {}
    base = datetime.datetime(2020, 1, 1)

    def random_doc(i):
        doc = {"_id": pybson.ObjectId(), "k": i, "a": rng.randint(-5, 5)}
        if rng.random() < 0.8:
            doc["b"] = rng.choice([rng.randint(-3, 3), rng.randint(-30, 30) / 4.0])
        if rng.random() < 0.8:
            doc["s"] = rng.choice(["ant", "bee", "cat", "dog", "", "Émile"])
        if rng.random() < 0.6:
            doc["t"] = rng.random() < 0.5
        if rng.random() < 0.3:
            doc["n"] = None
        if rng.random() < 0.6:
            doc["d"] = base + datetime.timedelta(days=rng.randint(0, 900), milliseconds=rng.randint(0, 999))
        if rng.random() < 0.5:
            doc["sub"] = {"x": rng.randint(0, 3), "y": rng.choice(["p", "q"])}
        if rng.random() < 0.3:
            doc["tags"] = rng.sample(["red", "green", "blue"], rng.randint(0, 3))
        if rng.random() < 0.2:
            doc["dec"] = pybson.Decimal128(str(rng.randint(0, 999) / 100))
        if rng.random() < 0.2:
            # Subtype 0 reads back as bytes; others as Binary of their subtype.
            data = bytes(rng.randrange(256) for _ in range(rng.randint(0, 9)))
            doc["bin"] = data if rng.random() < 0.5 else pybson.Binary(data, rng.choice([4, 5, 128]))
        return doc

    docs = [random_doc(i) for i in range(rng.randint(30, 120))]
    coll.insert_many(docs)
    for d in docs:
        model[d["_id"]] = d
    check(coll.count_documents({}), len(docs), "inserted")
    # Each document reads back as it went in.
    got = {d["_id"]: d for d in coll.find()}
    check(got, model, "every BSON type the tables keep")

    def get(doc, field):
        parts = field.split(".")
        for p in parts:
            if not isinstance(doc, dict) or p not in doc:
                return ("missing",)
            doc = doc[p]
        return doc

    def kind(v):
        if isinstance(v, bool):
            return "bool"
        if isinstance(v, (int, float)):
            return "number"
        if isinstance(v, str):
            return "string"
        if isinstance(v, datetime.datetime):
            return "date"
        return None

    def compare(v, op, c):
        if v == ("missing",) or kind(v) != kind(c) or kind(c) is None:
            return False
        if kind(c) == "bool" and op != "$eq":
            return False
        return {"$eq": v == c, "$gt": v > c, "$gte": v >= c, "$lt": v < c, "$lte": v <= c}[op]

    def matches(doc, f):
        for key, cond in f.items():
            if key in ("$and", "$or", "$nor"):
                results = [matches(doc, g) for g in cond]
                ok = all(results) if key == "$and" else any(results)
                if key == "$nor":
                    ok = not ok
                if not ok:
                    return False
                continue
            v = get(doc, key)
            if not isinstance(cond, dict):
                cond = {"$eq": cond}
            for op, c in cond.items():
                if op == "$eq":
                    ok = (v == ("missing",) or v is None) if c is None else compare(v, "$eq", c)
                elif op == "$ne":
                    ok = not ((v == ("missing",) or v is None) if c is None else compare(v, "$eq", c))
                elif op in ("$gt", "$gte", "$lt", "$lte"):
                    ok = compare(v, op, c)
                elif op == "$in":
                    ok = any(matches(doc, {key: {"$eq": x}}) for x in c)
                elif op == "$nin":
                    ok = not any(matches(doc, {key: {"$eq": x}}) for x in c)
                elif op == "$exists":
                    ok = (v != ("missing",)) == bool(c)
                elif op == "$not":
                    ok = not matches(doc, {key: c})
                else:
                    raise ValueError(op)
                if not ok:
                    return False
        return True

    def random_value(field):
        if field in ("a", "k", "sub.x"):
            return rng.randint(-4, 6)
        if field == "b":
            return rng.choice([rng.randint(-3, 3), rng.randint(-30, 30) / 4.0])
        if field == "s":
            return rng.choice(["ant", "bee", "cat", "dog", "", "Émile", "zzz"])
        if field == "t":
            return rng.random() < 0.5
        if field == "d":
            return base + datetime.timedelta(days=rng.randint(0, 900))
        return None

    def random_cond(field):
        op = rng.choice(["$eq", "$ne", "$gt", "$gte", "$lt", "$lte", "$in", "$nin", "$exists", "plain", "$not"])
        if field == "t" and op in ("$gt", "$gte", "$lt", "$lte", "$not"):
            op = "$eq"            # Booleans compare by equality only, as the API has them
        if op == "plain":
            return random_value(field)
        if op in ("$in", "$nin"):
            return {op: [random_value(field) for _ in range(rng.randint(1, 3))]}
        if op == "$exists":
            return {op: rng.random() < 0.5}
        if op == "$not":
            return {"$not": {rng.choice(["$gt", "$lt"]): random_value(field)}}
        return {op: random_value(field)}

    def random_filter(depth=0):
        f = {}
        for _ in range(rng.randint(0, 2)):
            field = rng.choice(["a", "b", "s", "t", "d", "sub.x", "n", "k"])
            if field == "n":
                f["n"] = rng.choice([None, {"$exists": rng.random() < 0.5}])
            else:
                f[field] = random_cond(field)
        if depth < 1 and rng.random() < 0.3:
            f[rng.choice(["$and", "$or", "$nor"])] = [random_filter(depth + 1) for _ in range(rng.randint(1, 3))]
        return f

    for step in range(40):
        f = random_filter()
        want = sorted((d["k"] for d in model.values() if matches(d, f)))
        got = sorted(d["k"] for d in coll.find(f, {"k": 1, "_id": 0}))
        check(got, want, ("find", f))
        check(coll.count_documents(f), len(want), ("count", f))
        # Sorted by a unique field, with skip and limit.
        skip, limit = rng.randint(0, 5), rng.randint(0, 8)
        order = rng.choice([1, -1])
        rows = list(coll.find(f).sort("k", order).skip(skip).limit(limit))
        expect = sorted(want, reverse=order < 0)[skip:skip + limit if limit else None]
        check([r["k"] for r in rows], expect, ("sorted", f, skip, limit))
    # Updates against the model.
    for step in range(25):
        f = random_filter()
        many = rng.random() < 0.5
        field = rng.choice(["a", "b", "s", "sub.x", "fresh"])
        upd = rng.choice([{"$set": {field: random_value(field.split(".")[0]) if field != "fresh" else step}},
                          {"$inc": {"a": rng.randint(1, 3)}}, {"$unset": {"s": ""}}])
        hits = sorted((d for d in model.values() if matches(d, f)), key=lambda d: d["k"])
        targets = hits if many else hits[:1]
        r = coll.update_many(f, upd) if many else coll.update_one(f, upd)
        check(r.matched_count, len(targets), ("matched", f, upd))
        for d in targets:
            for op, change in upd.items():
                for key, value in change.items():
                    parts = key.split(".")
                    holder = d
                    for p in parts[:-1]:
                        holder = holder.setdefault(p, {})
                    if op == "$set":
                        holder[parts[-1]] = value
                    elif op == "$unset":
                        holder.pop(parts[-1], None)
                    elif op == "$inc" and isinstance(holder.get(parts[-1], 0), (int, float)) and \
                            not isinstance(holder.get(parts[-1], 0), bool):
                        holder[parts[-1]] = holder.get(parts[-1], 0) + value
        if not many and targets:
            # updateOne acts on the first match by insertion order here.
            pass
        got = {d["_id"]: d for d in coll.find()}
        check(got, model, ("after update", f, upd))
    # Upserts, findAndModify, deletes.
    r = coll.update_one({"k": -1, "s": "new"}, {"$set": {"a": 7}, "$setOnInsert": {"made": True}}, upsert=True)
    model[r.upserted_id] = {"_id": r.upserted_id, "k": -1, "s": "new", "made": True, "a": 7}
    check(coll.find_one({"_id": r.upserted_id}), model[r.upserted_id], "an upsert")
    check(coll.find_one_and_update({"k": -1}, {"$inc": {"a": 1}}, return_document=pymongo.ReturnDocument.AFTER)["a"],
          8, "findAndModify, after")
    model[r.upserted_id]["a"] = 8
    old = coll.find_one_and_delete({"k": -1})
    check(old, model.pop(r.upserted_id), "findAndModify, removing")
    r = coll.replace_one({"k": -2}, {"k": -2, "z": 1}, upsert=True)
    model[r.upserted_id] = {"_id": r.upserted_id, "k": -2, "z": 1}
    for step in range(10):
        f = random_filter()
        hits = [d for d in model.values() if matches(d, f)]
        if rng.random() < 0.5:
            r = coll.delete_many(f)
            check(r.deleted_count, len(hits), ("delete_many", f))
            for d in hits:
                del model[d["_id"]]
        else:
            r = coll.delete_one(f)
            check(r.deleted_count, min(1, len(hits)), ("delete_one", f))
            if hits:
                first = min(hits, key=lambda d: (d["k"] if d["k"] >= 0 else 10 ** 9))
                left = {d["_id"]: d for d in coll.find()}
                gone = [i for i in model if i not in left]
                check(len(gone), 1, "one deleted")
                del model[gone[0]]
        check({d["_id"]: d for d in coll.find()}, model, ("after delete", f))
    # Arrays: found by their elements, changed by the array operators.
    holding = lambda f: sorted(d["k"] for d in model.values() if isinstance(d.get("tags"), list) and f(d["tags"]))
    check(sorted(d["k"] for d in coll.find({"tags": "red"})), holding(lambda t: "red" in t), "an element matched")
    check(sorted(d["k"] for d in coll.find({"tags": {"$all": ["red", "blue"]}})),
          holding(lambda t: "red" in t and "blue" in t), "$all")
    check(sorted(d["k"] for d in coll.find({"tags": {"$size": 2}})), holding(lambda t: len(t) == 2), "$size")
    coll.update_many({"tags": "red"}, {"$push": {"tags": {"$each": ["pink", "red"], "$slice": -3}}})
    for d in model.values():
        if isinstance(d.get("tags"), list) and "red" in d["tags"]:
            d["tags"] = (d["tags"] + ["pink", "red"])[-3:]
    coll.update_many({}, {"$pull": {"tags": {"$in": ["green", "pink"]}}, "$addToSet": {"seen": "x"}})
    for d in model.values():
        if isinstance(d.get("tags"), list):
            d["tags"] = [t for t in d["tags"] if t not in ("green", "pink")]
        d["seen"] = ["x"]
    check({d["_id"]: d for d in coll.find()}, model, "$push with $each and $slice, $pull, $addToSet")
    # Projections, distinct, indexes.
    doc = coll.find_one({"sub": {"$exists": True}}, {"sub.x": 1, "k": 1})
    if doc:
        check(sorted(doc), ["_id", "k", "sub"], "a projection's fields")
        check(sorted(doc["sub"]), ["x"], "a dotted projection")
    doc = coll.find_one({}, {"_id": 0, "a": 0})
    if doc:
        check("_id" in doc or "a" in doc, False, "an excluding projection")
    check(sorted(coll.distinct("s")), sorted({d["s"] for d in model.values() if "s" in d}), "distinct")
    coll.create_index([("a", pymongo.ASCENDING), ("s", pymongo.ASCENDING)])
    check("things_a_1_s_1" in [i["name"] for i in coll.list_indexes()], True, "an index made")
    check(sorted(d["k"] for d in coll.find({"a": 3})), sorted(d["k"] for d in model.values()
                                                             if matches(d, {"a": 3})), "through the index")
    # A duplicate _id through the driver, of an id that is a string.
    coll.insert_one({"_id": "same", "k": 1000})
    try:
        coll.insert_one({"_id": "same"})
        raise AssertionError("a duplicate _id was taken")
    except pymongo.errors.DuplicateKeyError:
        CHECKS[0] += 1
    check(db.name in client.list_database_names(), True, "a database is a schema")
    client.drop_database(db.name)
    check(db.name in client.list_database_names(), False, "dropped")
    client.close()


def pipelines(port):
    """aggregate.py's random pipelines through the driver, each against
    its model (the foreign collection's documents with ids of their own,
    as the driver would give them ObjectIds)."""
    import importlib.util
    import pymongo
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location("aggregate_model", os.path.join(here, "aggregate.py"))
    agg = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(agg)
    client = pymongo.MongoClient("127.0.0.1", port, serverSelectionTimeoutMS=5000)
    db = client.pipelines
    for seed in range(3):
        rng = random.Random(seed)
        db.c.drop()
        db.f.drop()
        rows = [agg.document(rng, i) for i in range(1, rng.randint(20, 60))]
        foreign = [dict(agg.foreign_document(rng), _id=1000 + i) for i in range(rng.randint(5, 15))]
        agg.FOREIGN[0] = foreign
        db.c.insert_many([dict(r) for r in rows])
        db.f.insert_many([dict(f) for f in foreign])
        for step in range(60):
            gen = agg.Gen(rng, agg.FIELDS)
            stages = []
            model_rows, ordered = rows, True
            for _ in range(rng.randint(1, 4)):
                stage = agg.gen_stage(gen, ordered, model_rows)
                stages.append(stage)
                model_rows, ordered = agg.run(model_rows, [stage], foreign, ordered)
                if "$facet" in stage:
                    break
            got = list(db.c.aggregate(stages))
            env = gen.env
            if "$facet" in stages[-1]:
                env = {}
                for name, sub in stages[-1]["$facet"].items():
                    before, before_ordered = agg.run(rows, stages[:-1], foreign, True)
                    env[name] = "list" if agg.run(before, sub, foreign, before_ordered)[1] else "facet"
            sets = getattr(gen, "facet_sets", ())
            CHECKS[0] += 1
            if not agg.same(agg.normalized(got, env, ordered, sets), agg.normalized(model_rows, env, ordered, sets)):
                raise AssertionError(("a pipeline through the driver", seed, step, stages, got, model_rows))
    client.drop_database("pipelines")
    client.close()


def waits(server):
    """An update waits for a PostgreSQL connection's lock on its row."""
    try:
        import psycopg
        import pymongo
    except ImportError:
        return
    client = pymongo.MongoClient("127.0.0.1", server.mongo, serverSelectionTimeoutMS=5000)
    coll = client.waits.c
    coll.insert_one({"_id": 1, "v": 0})
    pg = psycopg.connect(host="127.0.0.1", port=server.port, user="dsadb", dbname="dsadb", autocommit=True)
    cur = pg.cursor()
    cur.execute("BEGIN")
    cur.execute("SET SCHEMA 'waits'")
    cur.execute("UPDATE c SET doc = json_set(doc, '$.v', '1') WHERE id = 1")
    import threading
    done = []
    t = threading.Thread(target=lambda: done.append(coll.update_one({"_id": 1}, {"$inc": {"v": 10}}).matched_count))
    t.start()
    time.sleep(0.5)
    check(done, [], "the update waits")
    cur.execute("COMMIT")
    t.join(10)
    check(done, [1], "then runs")
    check(coll.find_one({"_id": 1})["v"], 11, "after the other's change")
    pg.close()
    client.close()


def main():
    program = sys.argv[1]
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    with tempfile.TemporaryDirectory() as work:
        server = Server(program, os.path.join(work, "db"))
        try:
            raw(server.mongo)
            try:
                import pymongo  # noqa: F401
                have = True
            except ImportError:
                have = False
            if have:
                for s in range(seed, seed + 4):
                    driver(server.mongo, random.Random(s))
                pipelines(server.mongo)
                waits(server)
        finally:
            server.stop()
    print("mongo wire: %d checks passed%s" % (CHECKS[0], "" if have else " (no pymongo: the driver's part skipped)"))


main()
