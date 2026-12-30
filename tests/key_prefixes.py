"""A composite PRIMARY KEY or UNIQUE key serves a prefix of its columns
(WHERE a = ?, a IN (...), a range, a = ? AND b > ?, ORDER BY a, b)
through a companion index made the first time a statement wants one,
which writes keep as they keep the table's indexes. Random prefix queries
over a table with keys are compared with the same queries over a copy
without them, as rows change between them: in transactions kept and
rolled back, under savepoints, with TRUNCATE, VACUUM, columns added and
dropped, keys dropped, added again and renamed, and on a live database
closed and opened again. Every round ends with an integrity check, which
checks the companions too.

Usage: key_prefixes.py MODULE"""
import importlib.util
import os
import random
import shutil
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]
COLUMNS = "a INTEGER, b TEXT, c INTEGER, d DATE, e INTEGER"


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def run(db, sql, ordered=False):
    try:
        rows = [tuple("\x00" if v is None else str(v) for v in row) for row in db.execute(sql)]
        return ("ok", rows if ordered else sorted(rows))
    except dsadb.Error as e:
        return ("error", e.sqlstate)


def literal(rng, column):
    if column == "a":
        return str(rng.randint(-2, 22))
    if column == "b":
        return "'%s'" % rng.choice(["p", "q", "r", "pq", "s", ""])
    if column == "c":
        return rng.choice(["NULL", str(rng.randint(0, 15))])
    if column == "d":
        return rng.choice(["NULL", "DATE '2022-03-%02d'" % rng.randint(1, 9)])
    return str(rng.randint(-50, 50))


def row(rng):
    return "(%s)" % ", ".join(literal(rng, c) for c in "abcde")


def setup(db, rng):
    db.execute("CREATE TABLE k (%s, PRIMARY KEY (a, b), CONSTRAINT k_cd UNIQUE (c, d))" % COLUMNS)
    db.execute("CREATE TABLE k0 (%s)" % COLUMNS)
    # The table joins read k from.
    db.execute("CREATE TABLE j (x INTEGER, y TEXT, z BIGINT)")
    db.execute("INSERT INTO j VALUES %s" % ", ".join("(%s, %s, %s)" % (rng.choice(["NULL", literal(rng, "a")]),
                                                                      literal(rng, "b"), literal(rng, "c"))
                                                    for _ in range(rng.randint(1, 15))))


def write(rng, db):
    """One change to k and, when it took, the same to k0."""
    kind = rng.randint(0, 5)
    if kind <= 1:
        sql = "INSERT INTO {t} VALUES %s" % row(rng)
    elif kind == 2:
        sql = "UPDATE {t} SET b = %s, e = e + 1 WHERE a = %s" % (literal(rng, "b"), literal(rng, "a"))
    elif kind == 3:
        sql = "UPDATE {t} SET a = a + 1 WHERE b = %s AND a > %s" % (literal(rng, "b"), literal(rng, "a"))
    elif kind == 4:
        sql = "UPDATE {t} SET c = %s, d = %s WHERE a = %s" % (literal(rng, "c"), literal(rng, "d"), literal(rng, "a"))
    else:
        sql = "DELETE FROM {t} WHERE a = %s OR e > %d" % (literal(rng, "a"), rng.randint(45, 60))
    try:
        db.execute(sql.replace("{t}", "k"))
    except dsadb.Error as e:
        check(e.sqlstate, "23505", sql)
        return
    db.execute(sql.replace("{t}", "k0"))


def query(rng):
    """A query of {t}, and whether its rows come in a set order."""
    shape = rng.randint(0, 15)
    a = literal(rng, "a")
    if shape == 0:
        return "SELECT * FROM {t} WHERE a = %s" % a, False
    if shape == 1:
        return "SELECT a, b, e FROM {t} WHERE a IN (%s, %s, %s)" % (a, literal(rng, "a"), literal(rng, "a")), False
    if shape == 2:
        low = rng.randint(-2, 20)
        return "SELECT * FROM {t} WHERE a BETWEEN %d AND %d" % (low, low + rng.randint(0, 5)), False
    if shape == 3:
        return "SELECT * FROM {t} WHERE a = %s AND b > %s" % (a, literal(rng, "b")), False
    if shape == 4:
        return "SELECT count(*), sum(e) FROM {t} WHERE a %s %s" % (rng.choice(["<", "<=", ">", ">="]), a), False
    if shape == 5:
        return ("SELECT a, b FROM {t} ORDER BY a %s, b %s LIMIT %d" %
                ((rng.choice(["", "DESC"]),) * 2 + (rng.randint(0, 12),))), True
    if shape == 6:
        return "SELECT a, b, c FROM {t} WHERE a > %s ORDER BY a, b LIMIT %d" % (a, rng.randint(1, 8)), True
    if shape == 7:
        return "SELECT * FROM {t} WHERE c = %s" % literal(rng, "c"), False
    if shape == 8:
        return "SELECT c, d, a FROM {t} WHERE c BETWEEN 3 AND %d AND d IS NOT NULL" % rng.randint(3, 12), False
    if shape == 9:
        return "SELECT * FROM {t} WHERE a = %s AND e < %d" % (a, rng.randint(-50, 50)), False
    if shape == 10:
        return "SELECT b, count(*) FROM {t} WHERE a < %s GROUP BY b" % a, False
    if shape == 11:
        return "SELECT a, b FROM {t} WHERE b LIKE 'p%%' AND a >= %s" % a, False
    # Joins on a prefix of the keys, read through their companions.
    on = rng.choice(["{t}.a = j.x", "{t}.a = j.x AND {t}.b > j.y", "{t}.a = j.x + 1", "{t}.c = j.z",
                     "{t}.a = j.z AND {t}.e > 0", "{t}.c = j.x AND {t}.d IS NOT NULL", "{t}.a = j.x AND {t}.b = j.y"])
    kind = rng.choice(["JOIN", "LEFT JOIN", "SEMI JOIN", "ANTI JOIN", ","])
    if kind == ",":
        return "SELECT j.x, {t}.a, {t}.b, {t}.e FROM j, {t} WHERE %s" % on, False
    if kind in ("SEMI JOIN", "ANTI JOIN"):
        return "SELECT j.x, j.y FROM j %s {t} ON %s" % (kind, on), False
    return "SELECT j.x, j.y, {t}.a, {t}.b, {t}.c FROM j %s {t} ON %s" % (kind, on), False


def compare(rng, db, read):
    sql, ordered = query(rng)
    plan = db.execute("EXPLAIN " + sql.replace("{t}", "k"))[0][0]
    check(run(db, sql.replace("{t}", "k"), ordered), run(db, sql.replace("{t}", "k0"), ordered), (sql, plan))
    read[0] += "k_pkey" in plan or "k_cd" in plan or "k_key2" in plan or "JOIN USING INDEX" in plan


def structural(rng, db, state):
    """TRUNCATE, VACUUM, columns, the keys' removal, return and renames."""
    kind = rng.randint(0, 6)
    if kind == 0:
        db.execute("BEGIN")
        db.execute("TRUNCATE k")
        db.execute("TRUNCATE k0")
        for _ in range(rng.randint(0, 5)):
            write(rng, db)
        compare(rng, db, [0])
        db.execute("ROLLBACK")
    elif kind == 1:
        db.execute("VACUUM")
    elif kind == 2:
        if state["extra"]:
            for t in ("k", "k0"):
                db.execute("ALTER TABLE %s DROP COLUMN f" % t)
        else:
            for t in ("k", "k0"):
                db.execute("ALTER TABLE %s ADD COLUMN f INTEGER DEFAULT 7" % t)
        state["extra"] = not state["extra"]
    elif kind == 3:
        db.execute("BEGIN")
        db.execute("ALTER TABLE k DROP CONSTRAINT %s" % state["cd"])
        for _ in range(rng.randint(0, 4)):
            write(rng, db)
            compare(rng, db, [0])
        db.execute(rng.choice(["ROLLBACK", "COMMIT"]))
        if not db.execute("SELECT count(*) FROM information_schema.table_constraints WHERE table_name = 'k' AND "
                          "constraint_type = 'UNIQUE'")[0][0]:
            try:
                db.execute("ALTER TABLE k ADD CONSTRAINT %s UNIQUE (c, d)" % state["cd"])
            except dsadb.Error as e:
                check(e.sqlstate, "23505", "the key added again")
                db.execute("DELETE FROM k WHERE c IS NOT NULL")
                db.execute("DELETE FROM k0 WHERE c IS NOT NULL")
                db.execute("ALTER TABLE k ADD CONSTRAINT %s UNIQUE (c, d)" % state["cd"])
    elif kind == 4:
        other = "k_key2" if state["cd"] == "k_cd" else "k_cd"
        db.execute("ALTER TABLE k RENAME CONSTRAINT %s TO %s" % (state["cd"], other))
        state["cd"] = other
    elif kind == 5:
        db.execute("BEGIN")
        db.execute("SAVEPOINT s")
        for _ in range(rng.randint(1, 4)):
            write(rng, db)
        compare(rng, db, [0])
        db.execute("ROLLBACK TO SAVEPOINT s")
        compare(rng, db, [0])
        db.execute("COMMIT")
    else:
        db.execute("BEGIN")
        for _ in range(rng.randint(1, 5)):
            write(rng, db)
            compare(rng, db, [0])
        db.execute("ROLLBACK")


def rounds(seed, count, db, rng, state):
    read = [0]
    for n in range(count):
        for _ in range(rng.randint(0, 4)):
            write(rng, db)
        for _ in range(3):
            compare(rng, db, read)
        if rng.random() < 0.3:
            structural(rng, db, state)
        check(db.integrity_check(), None, ("integrity", seed, n))
    return read[0]


def resident(seed):
    rng = random.Random(seed)
    db = dsadb.connect()
    setup(db, rng)
    for _ in range(150):
        write(rng, db)
    state = {"extra": False, "cd": "k_cd"}
    read = rounds(seed, 60, db, rng, state)
    db.close()
    return read


def live(seed):
    """Companions are never stored: a database opened again makes them
    again when a statement wants them."""
    rng = random.Random(seed)
    folder = tempfile.mkdtemp(prefix="dsadb-key-prefixes-")
    path = os.path.join(folder, "db")
    state = {"extra": False, "cd": "k_cd"}
    read = 0
    try:
        db = dsadb.connect(live=path)
        setup(db, rng)
        for _ in range(150):
            write(rng, db)
        for _ in range(3):
            read += rounds(seed, 15, db, rng, state)
            db.close()
            db = dsadb.connect(live=path)
        db.close()
    finally:
        shutil.rmtree(folder)
    return read


def plans():
    db = dsadb.connect(memory_limit=256 << 20)
    db.execute("CREATE TABLE msgs (room INTEGER, seq INTEGER, body TEXT, PRIMARY KEY (room, seq))")
    db.execute("INSERT INTO msgs SELECT n % 500, n, 'm' || n FROM generate_series(1, 100000) AS s(n)")
    sql = "SELECT count(*) FROM msgs WHERE room = 7"
    check(db.execute("EXPLAIN " + sql)[0][0], "RANGE USING INDEX msgs_pkey | AGGREGATE", "a prefix's range")
    check(db.execute(sql), [(200,)], "its rows")
    db.execute("CREATE TABLE rooms (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("INSERT INTO rooms SELECT n, 'r' || n FROM generate_series(0, 499) AS s(n)")
    sql = "SELECT count(*) FROM rooms r JOIN msgs m ON m.room = r.id WHERE r.id = 9"
    check(db.execute("EXPLAIN " + sql)[0][0],
          "SEARCH USING INTEGER PRIMARY KEY | FILTER LEFT INPUT | INNER JOIN USING INDEX | AGGREGATE", "a join")
    check(db.execute(sql), [(200,)], "a join's rows")
    sql = "SELECT seq FROM msgs WHERE room = 7 ORDER BY seq DESC LIMIT 3"
    check("msgs_pkey" in db.execute("EXPLAIN " + sql)[0][0], True, "the latest of a prefix")
    check(db.execute(sql), [(99507,), (99007,), (98507,)], "the latest rows")
    check(db.execute("SELECT room, seq FROM msgs ORDER BY room, seq LIMIT 2"), [(0, 500), (0, 1000)], "key order")
    # The key's own probe for the whole key, as before.
    check(db.execute("EXPLAIN SELECT body FROM msgs WHERE room = 7 AND seq = 507")[0][0],
          "SEARCH USING UNIQUE KEY msgs_pkey", "the whole key")
    # A dropped key takes its companion along; the planner reads the table.
    db.execute("ALTER TABLE msgs DROP CONSTRAINT msgs_pkey")
    check("msgs_pkey" in db.execute("EXPLAIN SELECT count(*) FROM msgs WHERE room = 7")[0][0], False, "dropped")
    check(db.execute("SELECT count(*) FROM msgs WHERE room = 7"), [(200,)], "the rows without it")
    check(db.integrity_check(), None, "integrity")
    db.close()


def main():
    read = 0
    for seed in range(1, 13):
        read += resident(seed)
    for seed in range(1, 4):
        read += live(seed)
    check(read > 300, True, "queries read a companion: %d" % read)
    plans()
    print("key prefixes: %d checks passed (%d queries through a key's companion)" % (CHECKS[0], read))


if __name__ == "__main__":
    main()
