"""INTEGER primary keys in runs and in the map: random inserts, deletes,
key updates, upserts, savepoints, rollbacks and reopenings over key
patterns that make runs, holes, gaps and keys the map holds under a run;
after each step every key's row and every miss agree with a model."""
import glob
import importlib.util
import os
import random
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

BASES = [0, 1, 1000, 5000, 2 ** 31 - 40, 2 ** 31 + 5, -70, 10 ** 12]


def pick(rng, recent):
    r = rng.random()
    if r < 0.45 and recent:
        # Next in a run, or a little past it: runs grow, with holes.
        return recent[-1] + rng.choice([1, 1, 1, 2, 3, 40, 63, 64, 65, 200])
    if r < 0.6:
        return rng.choice(BASES) + rng.randint(0, 120)
    if r < 0.7:
        return -rng.randint(1, 300)
    return rng.randint(0, 20000)


def check(db, model, probes):
    rows = db.execute("SELECT id, v FROM t ORDER BY id")
    assert rows == sorted(model.items()), (len(rows), len(model))
    for key in probes:
        got = db.execute("SELECT v FROM t WHERE id = ?", (key,))
        assert got == ([(model[key],)] if key in model else []), (key, got, model.get(key))
    keys = list(probes)[:20]
    if keys:
        got = db.execute("SELECT id FROM t WHERE id IN (%s) ORDER BY id" % ", ".join(str(k) for k in keys))
        assert got == [(k,) for k in sorted(set(keys)) if k in model]


def run(seed, directory):
    rng = random.Random(seed)
    path = os.path.join(directory, "k%d.snap" % seed)
    live = os.path.join(directory, "live%d" % seed)
    use_live = seed % 3 == 0
    db = dsadb.connect(live=live) if use_live else dsadb.connect()
    db.execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INTEGER)")
    model, recent = {}, []
    saved = None            # model at BEGIN
    marks = []              # (name, model) savepoints
    steps = 0
    for step in range(400):
        r = rng.random()
        probes = set()
        try:
            if r < 0.4:
                rows = []
                for _ in range(rng.randint(1, 6)):
                    key = pick(rng, recent)
                    rows.append((key, rng.randint(0, 99)))
                keys = [k for k, _ in rows]
                ok = len(set(keys)) == len(keys) and not any(k in model for k in keys)
                try:
                    db.execute("INSERT INTO t VALUES " + ", ".join("(%d, %d)" % kv for kv in rows))
                    assert ok, ("insert should fail", rows)
                    for k, v in rows:
                        model[k] = v
                    recent.extend(keys)
                except dsadb.Error as e:
                    assert not ok and e.sqlstate == "23505", (rows, e.sqlstate)
                probes.update(keys)
            elif r < 0.5:
                if model:
                    key = rng.choice(list(model))
                    db.execute("DELETE FROM t WHERE id = ?", (key,))
                    del model[key]
                    probes.add(key)
            elif r < 0.58:
                lo = rng.choice(list(model)) if model else 0
                hi = lo + rng.randint(0, 50)
                db.execute("DELETE FROM t WHERE id BETWEEN ? AND ?", (lo, hi))
                for k in [k for k in model if lo <= k <= hi]:
                    del model[k]
                    probes.add(k)
            elif r < 0.68:
                if model:
                    old = rng.choice(list(model))
                    new = pick(rng, recent)
                    try:
                        db.execute("UPDATE t SET id = ? WHERE id = ?", (new, old))
                        assert new == old or new not in model
                        model[new] = model.pop(old)
                        recent.append(new)
                    except dsadb.Error as e:
                        assert new in model and new != old and e.sqlstate == "23505", (old, new, e.sqlstate)
                    probes.update([old, new])
            elif r < 0.74:
                # Shift a block of keys: the old ones leave, the new ones come.
                if model:
                    lo = rng.choice(list(model))
                    d = rng.choice([1, 2, 100, -1])
                    moving = [k for k in model if lo <= k <= lo + 10]
                    targets = {k + d for k in moving}
                    ok = not any(t in model and t not in moving for t in targets)
                    try:
                        db.execute("UPDATE t SET id = id + ? WHERE id BETWEEN ? AND ?", (d, lo, lo + 10))
                        assert ok
                        values = {k: model.pop(k) for k in moving}
                        for k, v in values.items():
                            model[k + d] = v
                    except dsadb.Error as e:
                        assert not ok and e.sqlstate == "23505", e.sqlstate
                    probes.update(moving)
                    probes.update(targets)
            elif r < 0.8:
                key = pick(rng, recent)
                v = rng.randint(0, 99)
                db.execute("INSERT INTO t VALUES (?, ?) ON CONFLICT (id) DO UPDATE SET v = excluded.v", (key, v))
                model[key] = v
                recent.append(key)
                probes.add(key)
            elif r < 0.86 and saved is None:
                db.execute("BEGIN")
                saved = dict(model)
                marks = []
            elif r < 0.89 and saved is not None:
                name = "s%d" % len(marks)
                db.execute("SAVEPOINT " + name)
                marks.append((name, dict(model)))
            elif r < 0.92 and saved is not None and marks:
                name, state = marks.pop(rng.randrange(len(marks)))
                db.execute("ROLLBACK TO SAVEPOINT " + name)
                marks = [m for m in marks if int(m[0][1:]) < int(name[1:])]
                marks.append((name, state))
                probes.update(model)
                model = dict(state)
            elif r < 0.96 and saved is not None:
                if rng.random() < 0.5:
                    db.execute("COMMIT")
                else:
                    db.execute("ROLLBACK")
                    probes.update(model)
                    model = saved
                saved = None
                marks = []
            elif saved is None:
                # Reopen: snapshot or live store, keys rebuilt from the rows.
                if use_live:
                    db.close()
                    db = dsadb.connect(live=live)
                else:
                    db.save(path)
                    db.close()
                    db = dsadb.connect(load=path)
                probes.update(rng.sample(list(model), min(10, len(model))))
        except AssertionError:
            raise
        probes.update(pick(rng, recent) for _ in range(3))
        check(db, model, probes)
        steps += 1
    if saved is not None:
        db.execute("ROLLBACK")
    db.close()
    return steps


with tempfile.TemporaryDirectory() as directory:
    total = sum(run(seed, directory) for seed in range(24))
print("primary key runs: %d steps compared with the model" % total)
