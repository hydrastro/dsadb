"""Deterministic failure simulation of the change stream.

One process drives a primary and two replicas through the C API, as
replication.py does, under a schedule drawn from a seed: statements on the
primary (alone, and in blocks committed or rolled back), and a network
between it and each replica that drops, duplicates and swaps the records
it carries, is cut off for a while (a partition), and a replica or the
primary that crashes, closed and opened again from its directory at any
step. A replica applies only the next serial: a gap is refused (55000),
after which the replica asks again from its own serial, as a reconnected
one does; a duplicate is passed over.

After every event: each replica holds exactly what the primary held at
the replica's serial, and refuses writes (25006); a crashed one opens
with the serial and rows it had. Once the network heals, every replica
holds what the primary holds.

The schedule is made as the run goes, from the seed, and kept: a failing
seed writes its events to a file, which --replay runs again exactly, and
--shrink first removes events (halves, quarters, ... single ones) for as
long as the same kind of failure stays, down to a minimal history.

    python3 tests/simulation.py LIBDSADB.so [SEEDS] [FIRST]
    python3 tests/simulation.py LIBDSADB.so --replay FILE [--shrink]
"""
import bisect
import ctypes
import json
import os
import random
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402
from replication import Record, STREAM_FN, Workload, bind, contents  # noqa: E402

REPLICAS = 2
CHECKS = [0]
SEEN = {"records": 0, "applied": 0, "gaps": 0, "duplicates": 0, "crashes": 0, "rows": 0}


class Broken(Exception):
    """An invariant failed: the event and what was seen."""


def require(ok, what):
    CHECKS[0] += 1
    if not ok:
        raise Broken(what)


class World:
    def __init__(self, engine, root):
        self.engine, self.root = engine, root
        self.lib = engine.lib
        self.records = []           # (kind, serial, seconds, micros, bytes), every one the primary made
        self.serials = []
        self.history = {0: {}}      # the primary's contents at each serial it reached
        self.callback = STREAM_FN(self.on_record)
        self.primary = None
        self.open_primary()
        self.replicas = [None] * REPLICAS
        self.queues = [[] for _ in range(REPLICAS)]
        self.cursors = [0] * REPLICAS
        self.cut = [False] * REPLICAS
        for i in range(REPLICAS):
            self.open_replica(i)

    def on_record(self, user, rp):
        r = rp.contents
        data = ctypes.string_at(r.bytes, r.size) if r.size else b""
        if self.serials and r.serial <= self.serials[-1]:
            return
        self.records.append((r.kind, r.serial, r.seconds, r.micros, data))
        self.serials.append(r.serial)

    def open_primary(self):
        self.primary = Database(self.engine, os.path.join(self.root, "primary"))
        self.lib.db_set_change_stream(self.primary.handle, self.callback, None)

    def open_replica(self, i):
        self.replicas[i] = Database(self.engine, os.path.join(self.root, "replica%d" % i))
        self.lib.db_set_standby(self.replicas[i].handle, 1)

    def serial(self, db):
        return self.lib.db_stream_serial(db.handle)

    def note(self):
        self.history[self.serial(self.primary)] = contents(self.primary)

    def held_at(self, serial):
        known = sorted(self.history)
        at = known[bisect.bisect_right(known, serial) - 1]
        return self.history[at]

    # ---- events ----------------------------------------------------------

    def sql(self, text):
        try:
            self.primary.run(text)
        except Failure:
            pass
        self.note()

    def block(self, texts, end):
        db = self.primary
        db.run("BEGIN")
        for text in texts:
            try:
                db.run(text)
            except Failure:
                pass
        try:
            db.run(end)
        except Failure:
            db.run("ROLLBACK")
        self.note()

    def send(self, i, n, faults):
        """Up to n records from the replica's cursor onto its wire, each
        passed, dropped, doubled or swapped with the one before it."""
        if self.cut[i]:
            return
        queue = self.queues[i]
        for k in range(n):
            if self.cursors[i] >= len(self.records):
                break
            record = self.records[self.cursors[i]]
            self.cursors[i] += 1
            fault = faults[k] if k < len(faults) else "ok"
            if fault == "drop":
                continue
            queue.append(record)
            if fault == "dup":
                queue.append(record)
            elif fault == "swap" and len(queue) > 1:
                queue[-1], queue[-2] = queue[-2], queue[-1]

    def reconnect(self, i):
        """As a replica that reconnects: from its own serial on."""
        self.queues[i] = []
        self.cursors[i] = bisect.bisect_right(self.serials, self.serial(self.replicas[i]))

    def deliver(self, i, n):
        queue = self.queues[i]
        db = self.replicas[i]
        for _ in range(n):
            if not queue:
                return
            kind, serial, seconds, micros, data = queue.pop(0)
            buf = ctypes.create_string_buffer(data, len(data)) if data else None
            rec = Record(kind, serial, seconds, micros, ctypes.cast(buf, ctypes.c_void_p) if buf else None, len(data))
            before = self.serial(db)
            status = self.lib.db_stream_apply(db.handle, ctypes.byref(rec))
            if status == 0:
                SEEN["applied" if self.serial(db) > before else "duplicates"] += 1
                continue
            SEEN["gaps"] += 1
            failure = db.failure()
            require(failure.state == "55000", ("apply", i, chr(kind), serial, failure.state, failure.message))
            self.reconnect(i)
            return

    def crash_replica(self, i):
        SEEN["crashes"] += 1
        before = (self.serial(self.replicas[i]), contents(self.replicas[i]))
        self.replicas[i].close()
        self.open_replica(i)
        require((self.serial(self.replicas[i]), contents(self.replicas[i])) == before, ("reopened replica", i))
        self.reconnect(i)

    def crash_primary(self):
        SEEN["crashes"] += 1
        before = contents(self.primary)
        self.primary.close()
        self.open_primary()
        require(contents(self.primary) == before, "reopened primary")
        self.note()

    def check(self):
        for i, db in enumerate(self.replicas):
            serial = self.serial(db)
            require(serial <= self.serial(self.primary), ("a replica ahead", i))
            require(contents(db) == self.held_at(serial), ("replica %d at serial %d" % (i, serial)))
            names = sorted(contents(db))
            if names:
                try:
                    db.run("INSERT INTO %s (id) VALUES (999999)" % names[0])
                    require(False, ("a replica wrote", i))
                except Failure as f:
                    require(f.state == "25006", ("a replica's refusal", i, f.state))

    def heal(self):
        for i in range(REPLICAS):
            self.cut[i] = False
            self.reconnect(i)
            while self.cursors[i] < len(self.records) or self.queues[i]:
                self.send(i, 64, [])
                self.deliver(i, 64)
            require(self.serial(self.replicas[i]) == self.serial(self.primary), ("healed serial", i))
            require(contents(self.replicas[i]) == contents(self.primary), ("healed rows", i))
        SEEN["records"] += len(self.records)
        SEEN["rows"] += sum(len(rows) for _, rows in contents(self.primary).values())

    def close(self):
        for db in self.replicas:
            db.close()
        self.primary.close()


def perform(world, event):
    op = event["op"]
    if op == "sql":
        world.sql(event["sql"])
    elif op == "block":
        world.block(event["sqls"], event["end"])
    elif op == "send":
        world.send(event["to"], event["n"], event["faults"])
    elif op == "deliver":
        world.deliver(event["to"], event["n"])
    elif op == "cut":
        world.cut[event["to"]] = event["on"]
    elif op == "crash":
        if event["who"] == "primary":
            world.crash_primary()
        else:
            world.crash_replica(event["who"])
    world.check()


def next_event(rng, work):
    r = rng.random()
    if r < 0.30:
        return {"op": "sql", "sql": work.statement()}
    if r < 0.38:
        texts = [t for t in (work.statement() for _ in range(rng.randrange(1, 4)))
                 if t != "VACUUM" and not t.startswith("CREATE ROLE") and not t.startswith("GRANT")]
        return {"op": "block", "sqls": texts, "end": "COMMIT" if rng.random() < 0.7 else "ROLLBACK"}
    if r < 0.62:
        n = rng.randrange(1, 8)
        faults = [rng.choice(("ok", "ok", "ok", "ok", "ok", "drop", "dup", "swap")) for _ in range(n)]
        return {"op": "send", "to": rng.randrange(REPLICAS), "n": n, "faults": faults}
    if r < 0.86:
        return {"op": "deliver", "to": rng.randrange(REPLICAS), "n": rng.randrange(1, 10)}
    if r < 0.92:
        return {"op": "cut", "to": rng.randrange(REPLICAS), "on": rng.random() < 0.5}
    if r < 0.97:
        return {"op": "crash", "who": rng.randrange(REPLICAS)}
    return {"op": "crash", "who": "primary"}


def run(engine, events=None, seed=None, length=160):
    """Runs a seed's schedule (made as it goes) or a given one; returns
    the events run and the failure, or None."""
    root = tempfile.mkdtemp(prefix="dsadb-sim-")
    made = []
    world = None
    try:
        world = World(engine, root)
        if events is None:
            rng = random.Random(seed)
            work = Workload(rng)
            for _ in range(length):
                event = next_event(rng, work)
                made.append(event)
                perform(world, event)
        else:
            for event in events:
                made.append(event)
                perform(world, event)
        world.heal()
        return made, None
    except (Broken, Failure, AssertionError) as e:
        return made, repr(e)
    finally:
        if world is not None:
            try:
                world.close()
            except Exception:  # noqa: BLE001
                pass
        shutil.rmtree(root, ignore_errors=True)


def kind(failure):
    return failure.split("(")[0] if failure else None


def shrink(engine, events):
    """Removes events while the same kind of failure stays: halves first,
    then smaller."""
    _, failure = run(engine, events)
    if failure is None:
        return events
    size = len(events) // 2
    while size >= 1:
        at = 0
        changed = False
        while at < len(events):
            trial = events[:at] + events[at + size:]
            _, now = run(engine, trial)
            if kind(now) == kind(failure):
                events = trial
                changed = True
            else:
                at += size
        if not changed:
            size //= 2
    return events


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    engine = Engine(args[0])
    bind(engine.lib)
    if "--replay" in sys.argv:
        events = json.load(open(sys.argv[sys.argv.index("--replay") + 1]))
        if "--shrink" in sys.argv:
            events = shrink(engine, events)
            print(json.dumps(events, indent=1))
        _, failure = run(engine, events)
        print("replayed %d events: %s" % (len(events), failure or "no failure"))
        sys.exit(1 if failure else 0)
    seeds = int(args[1]) if len(args) > 1 else 8
    first = int(args[2]) if len(args) > 2 else 1
    for seed in range(first, first + seeds):
        events, failure = run(engine, seed=seed)
        if failure:
            path = os.path.join(tempfile.gettempdir(), "dsadb-simulation-%d.json" % seed)
            with open(path, "w") as f:
                json.dump(events, f)
            print("seed %d failed after %d events: %s\n  replay: %s %s --replay %s --shrink" %
                  (seed, len(events), failure, sys.executable, sys.argv[0], args[0], path))
            sys.exit(1)
    print("simulation: %d checks passed over %d seeds (%s)" %
          (CHECKS[0], seeds, ", ".join("%d %s" % (SEEN[k], k) for k in sorted(SEEN))))


if __name__ == "__main__":
    main()
