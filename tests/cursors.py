"""Cursors: DECLARE, OPEN, FETCH, MOVE, CLOSE and WHERE CURRENT OF
(SQL:2023 14.1-14.6, 14.11), against a model of the standard's positions.

Random tables and queries are declared as SCROLL cursors and walked with
random orientations (NEXT, PRIOR, FIRST, LAST, ABSOLUTE, RELATIVE, counts
FORWARD and BACKWARD, ALL); every FETCH is compared with the model's rows
and position, computed from the query's own result. Positioned UPDATE and
DELETE change the base rows the model says. Then the rules: scrolling,
cursor states and their SQLSTATEs, COMMIT and ROLLBACK, WITH HOLD,
updatability, and FETCH statements cached by the Python module.
"""
import glob
import importlib.util
import os
import random
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])


def expect_error(db, sql, status, state, fragment=""):
    try:
        db.execute(sql)
    except dsadb.Error as error:
        assert error.status == status, (sql, error.status, str(error))
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        assert fragment in str(error), (sql, str(error))
        return
    raise AssertionError("no error: " + sql)


class Model:
    """The standard's cursor positions: 0 before the first row, n + 1
    after the last."""

    def __init__(self, rows):
        self.rows = rows
        self.at = 0

    def fetch(self, kind, count):
        n = len(self.rows)
        if kind in ("FORWARD", "BACKWARD"):
            step = 1 if kind == "FORWARD" else -1
            if count == 0:
                return [self.rows[self.at - 1]] if 1 <= self.at <= n else []
            if count is None:
                count = n + 1
            target = self.at + step
            if target < 1 or target > n:
                self.at = n + 1 if step > 0 else 0
                return []
            if step > 0:
                last = min(self.at + count, n)
                out = self.rows[target - 1:last]
                self.at = n + 1 if self.at + count > n else last
            else:
                last = max(self.at - count, 1)
                out = list(reversed(self.rows[last - 1:target]))
                self.at = 0 if self.at - count < 1 else last
            return out
        target = {"NEXT": self.at + 1, "PRIOR": self.at - 1, "FIRST": 1, "LAST": n,
                  "RELATIVE": self.at + (count or 0),
                  "ABSOLUTE": (count if count is not None and count >= 0 else n + 1 + (count or 0))}[kind]
        if target < 1:
            self.at = 0
            return []
        if target > n:
            self.at = n + 1
            return []
        self.at = target
        return [self.rows[target - 1]]


def orientation(rng):
    kind = rng.choice(["NEXT", "PRIOR", "FIRST", "LAST", "ABSOLUTE", "RELATIVE", "FORWARD", "BACKWARD", "COUNT", "ALL"])
    if kind in ("NEXT", "PRIOR", "FIRST", "LAST"):
        return kind + " FROM", kind, None
    if kind in ("ABSOLUTE", "RELATIVE"):
        n = rng.randint(-6, 6)
        return "%s %d FROM" % (kind, n), kind, n
    if kind == "COUNT":
        n = rng.randint(0, 5)
        return "%d FROM" % n, "FORWARD", n
    if kind == "ALL":
        return "ALL FROM", "FORWARD", None
    if rng.random() < 0.3:
        return kind + " ALL FROM", kind, None
    n = rng.randint(0, 5)
    return "%s %d FROM" % (kind, n), kind, n


QUERIES = [
    "SELECT id, v, w FROM t ORDER BY id",
    "SELECT id, v FROM t WHERE w > 3 ORDER BY v DESC, id",
    "SELECT v, w * 2, id FROM t WHERE id % 3 <> 0 ORDER BY w, id",
    "SELECT id FROM t ORDER BY id DESC",
    "SELECT w, COUNT(*) FROM t GROUP BY w ORDER BY w",
    "SELECT DISTINCT w FROM t ORDER BY w",
    "SELECT a.id, b.id FROM t a JOIN t b ON a.w = b.w AND a.id < b.id ORDER BY 1, 2",
]


def walks(rng, rounds):
    fetches = positioned = 0
    for _ in range(rounds):
        db = dsadb.connect()
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, w INTEGER)")
        size = rng.randint(0, 25)
        for i in range(size):
            db.execute("INSERT INTO t VALUES (?, ?, ?)", (i, rng.choice(["a", "b", "c", None]), rng.randrange(8)))
        query = rng.choice(QUERIES)
        db.execute("DECLARE c SCROLL CURSOR FOR " + query)
        db.execute("OPEN c")
        model = Model(db.execute(query))
        deleted = set()
        updatable = query.startswith("SELECT id, v, w FROM t") or query.startswith("SELECT id, v FROM") or \
            query.startswith("SELECT v, w * 2, id") or query.startswith("SELECT id FROM t")
        for _ in range(rng.randint(5, 25)):
            text, kind, count = orientation(rng)
            if rng.random() < 0.15:
                db.execute("MOVE " + text.replace(" FROM", "") + " IN c")
                model.fetch(kind, count)
                continue
            got = db.execute("FETCH " + text + " c")
            expected = model.fetch(kind, count)
            assert got == expected, (query, text, got, expected, model.at)
            fetches += 1
            on_row = 1 <= model.at <= len(model.rows)
            if updatable and rng.random() < 0.2:
                if on_row:
                    row = model.rows[model.at - 1]
                    key = row[0] if query.startswith("SELECT id") else row[2]
                    # The cursor still shows a row deleted since: changing it changes nothing.
                    if rng.random() < 0.5:
                        db.execute("UPDATE t SET w = w + 100 WHERE CURRENT OF c")
                        assert db.execute("SELECT w >= 100 FROM t WHERE id = ?", (key,)) == \
                            ([] if key in deleted else [(True,)])
                    else:
                        db.execute("DELETE FROM t WHERE CURRENT OF c")
                        assert db.execute("SELECT COUNT(*) FROM t WHERE id = ?", (key,)) == [(0,)]
                        deleted.add(key)
                    positioned += 1
                else:
                    expect_error(db, "UPDATE t SET w = 0 WHERE CURRENT OF c", "STATE", "24000", "not on a row")
        if not updatable:
            expect_error(db, "DELETE FROM t WHERE CURRENT OF c", "STATE", "24000", "not updatable")
        db.execute("CLOSE c")
        db.close()
    return fetches, positioned


def rules():
    db = dsadb.connect()
    checks = 0
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
    db.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')")
    db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY)")
    # Names and states.
    expect_error(db, "OPEN nope", "NOT_FOUND", "34000", "unknown cursor")
    expect_error(db, "FETCH NEXT FROM nope", "NOT_FOUND", "34000")
    db.execute("DECLARE c CURSOR FOR SELECT id, v FROM t ORDER BY id")
    expect_error(db, "DECLARE c CURSOR FOR SELECT 1", "CONSTRAINT", "42P03")
    expect_error(db, "FETCH c", "STATE", "24000", "not open")
    expect_error(db, "CLOSE c", "STATE", "24000", "not open")
    db.execute("OPEN c")
    expect_error(db, "OPEN c", "STATE", "24000", "already open")
    expect_error(db, "DECLARE bad CURSOR FOR SELECT * FROM missing", "NOT_FOUND", "42P01")
    checks += 7
    # NO SCROLL (the default) reads forward only.
    assert db.execute("FETCH c") == [(1, "a")]
    expect_error(db, "FETCH PRIOR FROM c", "STATE", "24000", "not scrollable")
    expect_error(db, "MOVE FIRST IN c", "STATE", "24000", "not scrollable")
    assert db.execute("FETCH FORWARD 5 FROM c") == [(2, "b"), (3, "c")]
    assert db.execute("FETCH NEXT FROM c") == []
    checks += 5
    # The Python module caches a FETCH; each execution moves on.
    db.execute("CLOSE c")
    db.execute("OPEN c")
    assert [db.execute("FETCH NEXT FROM c") for _ in range(4)] == [[(1, "a")], [(2, "b")], [(3, "c")], []]
    # A reopened cursor starts again, and its FETCH prepares again.
    db.execute("CLOSE c")
    db.execute("INSERT INTO t VALUES (4, 'd')")
    db.execute("OPEN c")
    assert db.execute("FETCH NEXT FROM c") == [(1, "a")]
    assert db.execute("FETCH ALL FROM c") == [(2, "b"), (3, "c"), (4, "d")]
    checks += 3
    # Cursors are insensitive: OPEN reads the rows; later changes do not show.
    db.execute("CLOSE c")
    db.execute("OPEN c")
    db.execute("UPDATE t SET v = 'z'")
    assert db.execute("FETCH ALL FROM c") == [(1, "a"), (2, "b"), (3, "c"), (4, "d")]
    db.execute("CLOSE ALL")
    expect_error(db, "FETCH c", "STATE", "24000")
    checks += 2
    # COMMIT closes cursors without HOLD, ROLLBACK closes all.
    db.execute("DECLARE h CURSOR WITH HOLD FOR SELECT id FROM t ORDER BY id")
    db.execute("BEGIN")
    db.execute("OPEN c")
    db.execute("OPEN h")
    db.execute("COMMIT")
    expect_error(db, "FETCH c", "STATE", "24000")
    assert db.execute("FETCH h") == [(1,)]
    db.execute("BEGIN")
    db.execute("OPEN c")
    assert db.execute("FETCH c") == [(1, "z")]
    db.execute("ROLLBACK")
    expect_error(db, "FETCH c", "STATE", "24000")
    expect_error(db, "FETCH h", "STATE", "24000")
    db.execute("OPEN c")
    assert db.execute("FETCH c") == [(1, "z")]
    checks += 6
    # Updatability: one table's rows; FOR UPDATE insists.
    db.execute("DECLARE j CURSOR FOR SELECT t.id, u.id FROM t JOIN u ON t.id = u.id")
    db.execute("DECLARE g CURSOR FOR SELECT v, COUNT(*) FROM t GROUP BY v FOR UPDATE")
    db.execute("OPEN j")
    expect_error(db, "DELETE FROM t WHERE CURRENT OF j", "STATE", "24000", "not updatable")
    expect_error(db, "OPEN g", "STATE", "24000", "FOR UPDATE")
    db.execute("DECLARE s SCROLL CURSOR FOR SELECT v, id FROM t WHERE id > 1 ORDER BY id DESC FOR UPDATE OF v")
    db.execute("OPEN s")
    assert db.execute("FETCH LAST FROM s") == [("z", 2)]
    expect_error(db, "UPDATE u SET id = 0 WHERE CURRENT OF s", "STATE", "24000", "does not read that table")
    db.execute("UPDATE t SET v = 'two' WHERE CURRENT OF s")
    assert db.execute("FETCH PRIOR FROM s") == [("z", 3)]
    db.execute("DELETE FROM t WHERE CURRENT OF s")
    assert db.execute("SELECT id, v FROM t ORDER BY id") == [(1, "z"), (2, "two"), (4, "z")]
    checks += 6
    # A dynamic cursor: DECLARE ... CURSOR FOR a prepared statement's name.
    db.execute("PREPARE listing FROM 'SELECT id FROM t ORDER BY id DESC'")
    db.execute("DECLARE d SCROLL CURSOR FOR listing")
    db.execute("OPEN d")
    assert db.execute("FETCH LAST FROM d") == [(1,)]
    checks += 1
    # WHERE CURRENT OF binds a hidden parameter; the caller binds the others.
    assert db.execute("FETCH FIRST FROM s") == [("z", 4)]
    db.execute("UPDATE t SET v = ? WHERE CURRENT OF s", ("again",))
    assert db.execute("SELECT v FROM t WHERE id = 4") == [("again",)]
    checks += 2
    db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "1616")))
    rounds = int(os.environ.get("DSADB_CURSOR_ROUNDS", "300"))
    fetches, positioned = walks(rng, rounds)
    checks = rules()
    print("cursors: %d FETCHes over %d cursors compared with the model, %d positioned changes, %d rule checks"
          % (fetches, rounds, positioned, checks))


if __name__ == "__main__":
    main()
