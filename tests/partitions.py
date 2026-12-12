#!/usr/bin/env python3
"""Partitioned tables, against a Python model.

Random rounds over a RANGE-partitioned table: partitions made, attached,
detached, dropped and truncated at random, a DEFAULT partition at times,
and rows inserted, updated (moving between partitions) and deleted through
the partitioned table and through the partitions; after each step every
partition's rows, the table's rows and the refused writes (23514) are
compared with the model. Then fixed cases: LIST and HASH partitions,
overlapping and empty bounds, MySQL's PARTITION BY clauses, a column added
to a partitioned table, renames, DROP TABLE, ROLLBACK, SHOW CREATE TABLE.

Usage: partitions.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import random
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def raises(dsadb, db, sql, state=None, params=()):
    try:
        db.execute(sql, params)
    except dsadb.Error as e:
        assert state is None or e.sqlstate == state, (sql, str(e), e.sqlstate, state)
        return
    raise AssertionError("expected an error: " + sql)


class Model:
    def __init__(self):
        self.rows = {}                 # id -> key
        self.parts = {}                # name -> (low, high) or "default"
        self.detached = {}             # name -> {id: key}

    def where(self, key):
        for name, bound in self.parts.items():
            if bound != "default" and bound[0] <= key < bound[1]:
                return name
        if "default" in self.parts.values():
            return [n for n, b in self.parts.items() if b == "default"][0]
        return None

    def members(self, name):
        bound = self.parts[name]
        if bound == "default":
            return sorted(i for i, k in self.rows.items()
                          if not any(b != "default" and b[0] <= k < b[1] for b in self.parts.values()))
        return sorted(i for i, k in self.rows.items() if bound[0] <= k < bound[1])

    def overlaps(self, low, high):
        return any(b != "default" and low < b[1] and b[0] < high for b in self.parts.values())


def compare(db, model, context):
    got = sorted(db.execute("SELECT id, k FROM pt"))
    assert got == sorted(model.rows.items()), (context, got, sorted(model.rows.items()))
    for name in model.parts:
        got = [r[0] for r in db.execute("SELECT id FROM %s ORDER BY id" % name)]
        assert got == model.members(name), (context, name, got, model.members(name), model.parts)
    for name, rows in model.detached.items():
        got = sorted(db.execute("SELECT id, k FROM %s" % name))
        assert got == sorted(rows.items()), (context, name, got)


def rounds(dsadb, count):
    rng = random.Random(31)
    checks = 0
    for round_number in range(count):
        db = dsadb.connect()
        model = Model()
        db.execute("CREATE TABLE pt (id INTEGER NOT NULL, k INTEGER NOT NULL, note TEXT) PARTITION BY RANGE (k)")
        next_id = 1
        names = 0
        for step in range(40):
            context = (round_number, step)
            kind = rng.randrange(10)
            if kind == 0 or not model.parts:
                low = rng.randrange(0, 90)
                high = low + rng.randint(1, 30)
                name = "p%d" % names
                names += 1
                if rng.random() < 0.15 and "default" not in model.parts.values():
                    db.execute("CREATE TABLE %s PARTITION OF pt DEFAULT" % name)
                    model.parts[name] = "default"
                elif model.overlaps(low, high):
                    raises(dsadb, db, "CREATE TABLE %s PARTITION OF pt FOR VALUES FROM (%d) TO (%d)" % (name, low, high),
                           "42P17")
                else:
                    db.execute("CREATE TABLE %s PARTITION OF pt FOR VALUES FROM (%d) TO (%d)" % (name, low, high))
                    model.parts[name] = (low, high)
            elif kind in (1, 2, 3):
                rows = [(next_id + i, rng.randrange(-5, 125)) for i in range(rng.randint(1, 4))]
                next_id += len(rows)
                target = None
                if kind == 3 and model.parts:
                    target = rng.choice(sorted(model.parts))
                values = ", ".join("(%d, %d, 'n')" % r for r in rows)
                if target:
                    ok = all(model.where(k) == target for _, k in rows)
                    sql = "INSERT INTO %s VALUES %s" % (target, values)
                else:
                    ok = all(model.where(k) is not None for _, k in rows)
                    sql = "INSERT INTO pt VALUES %s" % values
                if ok:
                    db.execute(sql)
                    model.rows.update(dict(rows))
                else:
                    raises(dsadb, db, sql, "23514")
            elif kind == 4 and model.rows:
                i = rng.choice(sorted(model.rows))
                key = rng.randrange(-5, 125)
                if model.where(key) is not None:
                    db.execute("UPDATE pt SET k = ? WHERE id = ?", (key, i))
                    model.rows[i] = key
                else:
                    raises(dsadb, db, "UPDATE pt SET k = %d WHERE id = %d" % (key, i), "23514")
            elif kind == 5 and model.rows:
                bound = rng.randrange(0, 120)
                db.execute("DELETE FROM pt WHERE k < ?", (bound,))
                model.rows = {i: k for i, k in model.rows.items() if k >= bound}
            elif kind == 6 and model.parts:
                name = rng.choice(sorted(model.parts))
                gone = model.members(name)
                if rng.random() < 0.5:
                    db.execute("TRUNCATE %s" % name)
                else:
                    db.execute("DROP TABLE %s" % name)
                    del model.parts[name]
                for i in gone:
                    del model.rows[i]
            elif kind == 7 and model.parts:
                name = rng.choice(sorted(model.parts))
                members = model.members(name)
                db.execute("ALTER TABLE pt DETACH PARTITION %s" % name)
                model.detached[name] = {i: model.rows.pop(i) for i in members}
                del model.parts[name]
            elif kind == 8 and model.detached:
                name = rng.choice(sorted(model.detached))
                low = rng.randrange(0, 90)
                high = low + rng.randint(1, 30)
                rows = model.detached[name]
                sql = "ALTER TABLE pt ATTACH PARTITION %s FOR VALUES FROM (%d) TO (%d)" % (name, low, high)
                if model.overlaps(low, high):
                    raises(dsadb, db, sql, "42P17")
                elif not all(low <= k < high for k in rows.values()):
                    raises(dsadb, db, sql, "23514")
                else:
                    db.execute(sql)
                    model.parts[name] = (low, high)
                    model.rows.update(rows)
                    del model.detached[name]
            else:
                # Writes through a partition must stay inside it.
                if model.parts and model.rows:
                    name = rng.choice(sorted(model.parts))
                    members = model.members(name)
                    if members:
                        i = rng.choice(members)
                        key = rng.randrange(-5, 125)
                        if model.where(key) == name or (model.parts[name] == "default" and model.where(key) == name):
                            db.execute("UPDATE %s SET k = %d WHERE id = %d" % (name, key, i))
                            model.rows[i] = key
                        else:
                            raises(dsadb, db, "UPDATE %s SET k = %d WHERE id = %d" % (name, key, i), "23514")
            compare(db, model, context)
            checks += 1
        db.close()
    return checks


def fixed(dsadb):
    db = dsadb.connect()
    checks = 0
    # LIST, with NULL; HASH; a key of two columns.
    db.execute("CREATE TABLE l (id INT, region TEXT) PARTITION BY LIST (region)")
    db.execute("CREATE TABLE l_eu PARTITION OF l FOR VALUES IN ('it', 'fr', NULL)")
    db.execute("CREATE TABLE l_us PARTITION OF l FOR VALUES IN ('us')")
    raises(dsadb, db, "CREATE TABLE l_bad PARTITION OF l FOR VALUES IN ('us', 'ca')", "42P17")
    raises(dsadb, db, "CREATE TABLE l_bad PARTITION OF l FOR VALUES FROM (1) TO (2)", "42P16")
    db.execute("INSERT INTO l VALUES (1, 'it'), (2, NULL), (3, 'us')")
    raises(dsadb, db, "INSERT INTO l VALUES (4, 'jp')", "23514")
    assert db.execute("SELECT id FROM l_eu ORDER BY id") == [(1,), (2,)]
    db.execute("CREATE TABLE h (id INT, x INT) PARTITION BY HASH (id)")
    for r in range(3):
        db.execute("CREATE TABLE h%d PARTITION OF h FOR VALUES WITH (MODULUS 3, REMAINDER %d)" % (r, r))
    raises(dsadb, db, "CREATE TABLE hx PARTITION OF h FOR VALUES WITH (MODULUS 6, REMAINDER 4)", "42P17")
    raises(dsadb, db, "CREATE TABLE hx PARTITION OF h FOR VALUES WITH (MODULUS 4, REMAINDER 0)", "42P17")
    raises(dsadb, db, "CREATE TABLE hx PARTITION OF h FOR VALUES WITH (MODULUS 3, REMAINDER 3)", "42P16")
    db.execute("INSERT INTO h SELECT g, g FROM GENERATE_SERIES(1, 300) AS t(g)")
    counts = [db.execute("SELECT count(*) FROM h%d" % r)[0][0] for r in range(3)]
    assert sum(counts) == 300 and min(counts) > 50, counts
    db.execute("CREATE TABLE r2 (a INT, b INT) PARTITION BY RANGE (a, b)")
    db.execute("CREATE TABLE r2_low PARTITION OF r2 FOR VALUES FROM (MINVALUE, MINVALUE) TO (10, 5)")
    db.execute("CREATE TABLE r2_high PARTITION OF r2 FOR VALUES FROM (10, 5) TO (MAXVALUE, MAXVALUE)")
    db.execute("INSERT INTO r2 VALUES (1, 100), (10, 4), (10, 5), (11, 0)")
    assert db.execute("SELECT a, b FROM r2_low ORDER BY a, b") == [(1, 100), (10, 4)]
    assert db.execute("SELECT a, b FROM r2_high ORDER BY a, b") == [(10, 5), (11, 0)]
    raises(dsadb, db, "INSERT INTO r2 VALUES (NULL, 1)", "23514")
    checks += 12
    # Dates as quoted strings, a DEFAULT taking the rest, then a partition
    # for some of the rest: those rows are the new partition's.
    db.execute("CREATE TABLE ev (id INT, d DATE) PARTITION BY RANGE (d)")
    db.execute("CREATE TABLE ev2024 PARTITION OF ev FOR VALUES FROM ('2024-01-01') TO ('2025-01-01')")
    db.execute("CREATE TABLE ev_rest PARTITION OF ev DEFAULT")
    raises(dsadb, db, "CREATE TABLE ev_more PARTITION OF ev DEFAULT", "42P17")
    db.execute("INSERT INTO ev VALUES (1, '2024-05-05'), (2, '2025-05-05'), (3, '1999-01-01'), (4, NULL)")
    assert db.execute("SELECT id FROM ev_rest ORDER BY id") == [(2,), (3,), (4,)]
    db.execute("CREATE TABLE ev2025 PARTITION OF ev FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')")
    assert db.execute("SELECT id FROM ev2025") == [(2,)]
    assert db.execute("SELECT id FROM ev_rest ORDER BY id") == [(3,), (4,)]
    # A column added: the partitions read it.
    db.execute("ALTER TABLE ev ADD COLUMN note TEXT DEFAULT 'x'")
    assert db.execute("SELECT id, note FROM ev2024") == [(1, "x")]
    db.execute("INSERT INTO ev2025 VALUES (5, '2025-06-06', 'y')")
    assert db.execute("SELECT note FROM ev WHERE id = 5") == [("y",)]
    # Renames: the partitioned table and a partition.
    db.execute("ALTER TABLE ev RENAME TO events")
    assert db.execute("SELECT count(*) FROM ev2024") == [(1,)]
    db.execute("INSERT INTO events VALUES (6, '2024-01-01', NULL), (7, '2030-01-01', NULL)")
    assert db.execute("SELECT id FROM ev_rest ORDER BY id") == [(3,), (4,), (7,)]
    db.execute("DROP TABLE ev_rest")
    assert db.execute("SELECT id FROM events ORDER BY id") == [(1,), (2,), (5,), (6,)]
    raises(dsadb, db, "INSERT INTO events VALUES (7, '2030-01-01', NULL)", "23514")
    # SHOW CREATE TABLE names the partitioning.
    text = db.execute("SHOW CREATE TABLE events")[0][1]
    assert 'PARTITION BY RANGE ("d")' in text, text
    text = db.execute("SHOW CREATE TABLE ev2024")[0][1]
    assert text == "CREATE TABLE \"ev2024\" PARTITION OF \"events\" FOR VALUES FROM ('2024-01-01') TO ('2025-01-01')", text
    # ROLLBACK takes a partition back.
    db.execute("START TRANSACTION")
    db.execute("CREATE TABLE ev2026 PARTITION OF events FOR VALUES FROM ('2026-01-01') TO ('2027-01-01')")
    db.execute("INSERT INTO events VALUES (8, '2026-02-02', NULL)")
    db.execute("ROLLBACK")
    raises(dsadb, db, "SELECT * FROM ev2026", "42P01")
    raises(dsadb, db, "INSERT INTO events VALUES (8, '2026-02-02', NULL)", "23514")
    # DROP TABLE of the partitioned table drops its partitions.
    db.execute("DROP TABLE events")
    raises(dsadb, db, "SELECT * FROM ev2024", "42P01")
    db.execute("CREATE TABLE ev2024 (x INT)")
    checks += 16
    # Errors.
    db.execute("CREATE TABLE plain (a INT)")
    raises(dsadb, db, "CREATE TABLE p PARTITION OF plain FOR VALUES FROM (1) TO (2)", "42809")
    raises(dsadb, db, "CREATE TABLE bad (a INT) PARTITION BY RANGE (nope)", "42703")
    raises(dsadb, db, "CREATE TEMPORARY TABLE bad (a INT) PARTITION BY RANGE (a)")
    db.execute("CREATE TABLE q (a INT) PARTITION BY RANGE (a)")
    raises(dsadb, db, "CREATE TABLE q1 PARTITION OF q FOR VALUES FROM (5) TO (1)", "42P17")
    raises(dsadb, db, "CREATE TABLE q1 PARTITION OF q FOR VALUES FROM (1, 2) TO (3, 4)", "42P16")
    raises(dsadb, db, "ALTER TABLE q DETACH PARTITION plain")
    checks += 6
    # MySQL's partitions: bounds kept, no views.
    db.execute("CREATE TABLE my (id INT, y INT) PARTITION BY RANGE (y) (PARTITION p0 VALUES LESS THAN (10), "
               "PARTITION p1 VALUES LESS THAN (20), PARTITION pmax VALUES LESS THAN MAXVALUE)")
    db.execute("INSERT INTO my VALUES (1, 5), (2, 15), (3, 999)")
    db.execute("ALTER TABLE my TRUNCATE PARTITION p1")
    assert db.execute("SELECT id FROM my ORDER BY id") == [(1,), (3,)]
    db.execute("ALTER TABLE my DROP PARTITION pmax")
    assert db.execute("SELECT id FROM my ORDER BY id") == [(1,)]
    raises(dsadb, db, "INSERT INTO my VALUES (4, 50)", "23514")
    db.execute("CREATE TABLE my2 (id INT, d DATE) ENGINE=InnoDB PARTITION BY RANGE (YEAR(d)) "
               "(PARTITION p0 VALUES LESS THAN (2020) ENGINE = InnoDB, PARTITION p1 VALUES LESS THAN (2025))")
    db.execute("INSERT INTO my2 VALUES (1, '2019-05-05'), (2, '2024-01-01')")
    raises(dsadb, db, "INSERT INTO my2 VALUES (3, '2026-01-01')", "23514")
    db.execute("CREATE TABLE my3 (id INT PRIMARY KEY) PARTITION BY HASH (id) PARTITIONS 4")
    db.execute("CREATE TABLE my4 (id INT PRIMARY KEY) PARTITION BY KEY () PARTITIONS 2")
    db.execute("CREATE TABLE my5 (id INT, c CHAR(2)) PARTITION BY LIST COLUMNS (c) "
               "(PARTITION pa VALUES IN ('aa', 'ab'), PARTITION pb VALUES IN ('ba'))")
    db.execute("INSERT INTO my3 VALUES (1), (2)")
    db.execute("INSERT INTO my5 VALUES (1, 'ab'), (2, 'ba')")
    raises(dsadb, db, "INSERT INTO my5 VALUES (3, 'zz')", "23514")
    db.execute("/*!50100 CREATE TABLE my6 (id INT, y INT) */ /*!50100 PARTITION BY RANGE (y) "
               "(PARTITION p0 VALUES LESS THAN (100)) */")
    raises(dsadb, db, "INSERT INTO my6 VALUES (1, 100)", "23514")
    checks += 11
    return checks


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    checks = fixed(dsadb) + rounds(dsadb, count)
    print("partition checks passed: %d" % checks)


if __name__ == "__main__":
    main()
