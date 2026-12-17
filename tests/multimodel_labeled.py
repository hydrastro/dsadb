"""Labeled graph reads, JSON validation and multi-map changes agree at commit boundaries."""
from pathlib import Path
from tempfile import TemporaryDirectory

import dsadb


GRAPH = """CREATE PROPERTY GRAPH town
 VERTEX TABLES (people KEY (id) LABEL person,
                cities KEY (id) LABEL city,
                shops KEY (id) LABEL shop)
 EDGE TABLES (lives KEY (id)
                SOURCE KEY (pid) REFERENCES people (id)
                DESTINATION KEY (cid) REFERENCES cities (id) LABEL lives_in,
              visits KEY (id)
                SOURCE KEY (pid) REFERENCES people (id)
                DESTINATION KEY (sid) REFERENCES shops (id) LABEL visits)"""

RESIDENCE = """SELECT person_id, edge_id, place_id FROM
 GRAPH_TABLE(town MATCH (p IS person)-[e IS lives_in]->(d IS city)
             COLUMNS (p.id AS person_id, e.id AS edge_id, d.id AS place_id)) AS paths
 ORDER BY edge_id"""

VISITS = """SELECT person_id, edge_id, place_id FROM
 GRAPH_TABLE(town MATCH (p IS person)-[e IS visits]->(s IS shop)
             COLUMNS (p.id AS person_id, e.id AS edge_id, s.id AS place_id)) AS paths
 ORDER BY edge_id"""

INITIAL_LIVES = ((11, 1, 1), (12, 2, 1), (13, 1, 3))
NEXT_LIVES = ((11, 1, 2), (12, 2, 1), (13, 1, 3))
VISIT_ARCS = ((11, 1, 3), (12, 2, 2))
PEOPLE = {1, 2}
CITIES = {1, 2}
SHOPS = {2, 3}


def expected(edges, source, destination):
    return [(left, edge, right) for edge, left, right in sorted(edges)
            if left in source and right in destination]


def expect_error(db, sql, state):
    try:
        db.execute(sql)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, state, error.sqlstate, str(error))
    else:
        raise AssertionError(f"expected {state}: {sql}")


def seed(db):
    for sql in ("CREATE TABLE people(id INTEGER PRIMARY KEY, payload TEXT)",
                "CREATE TABLE cities(id INTEGER PRIMARY KEY)",
                "CREATE TABLE shops(id INTEGER PRIMARY KEY)",
                "CREATE TABLE lives(id INTEGER PRIMARY KEY, pid INTEGER, cid INTEGER)",
                "CREATE TABLE visits(id INTEGER PRIMARY KEY, pid INTEGER, sid INTEGER)",
                "CREATE TABLE warrants(k INTEGER PRIMARY KEY, v INTEGER CHECK (v>=0), deadline TIMESTAMP)",
                "CREATE TABLE balance(k INTEGER PRIMARY KEY, v INTEGER CHECK (v>=0), deadline TIMESTAMP)"):
        db.execute(sql)
    db.execute("""INSERT INTO people VALUES (1,'{"outer":{"a":1}}'),(2,'{"outer":{"z":3}}')""")
    db.executemany("INSERT INTO cities VALUES (?)", [(i,) for i in sorted(CITIES)])
    db.executemany("INSERT INTO shops VALUES (?)", [(i,) for i in sorted(SHOPS)])
    db.executemany("INSERT INTO lives VALUES (?,?,?)", INITIAL_LIVES)
    db.executemany("INSERT INTO visits VALUES (?,?,?)", VISIT_ARCS)
    db.execute("INSERT INTO warrants VALUES (1,100,NULL), (2,200,NULL)")
    db.execute("INSERT INTO balance VALUES (1,300,NULL), (2,400,NULL)")
    db.execute(GRAPH)


def observe(db, changed=False):
    # ID 3 is a real shop but not a city. A dangling city edge must
    # not accidentally resolve to that shop when both labels exist.
    assert db.execute(RESIDENCE) == expected(NEXT_LIVES if changed else INITIAL_LIVES, PEOPLE, CITIES)
    assert db.execute(VISITS) == expected(VISIT_ARCS, PEOPLE, SHOPS)
    check = db.execute("""SELECT id, payload IS JSON OBJECT,
                           payload IS JSON OBJECT WITH UNIQUE KEYS
                           FROM people ORDER BY id""")
    assert check == [(1, True, not changed), (2, True, True)], check
    assert db.execute("SELECT v FROM warrants ORDER BY k") == ([(125,), (200,)] if changed else [(100,), (200,)])
    assert db.execute("SELECT v FROM balance ORDER BY k") == ([(275,), (400,)] if changed else [(300,), (400,)])


def apply_batch(db):
    warrants = db.kv("warrants", "k", "v", expiry="deadline")
    balance = db.kv("balance", "k", "v", expiry="deadline")
    align = db.kv("warrants", "k", "v", expiry="deadline")
    got = db.kv_apply([(warrants, ("put", 1, 125, 10)),
                       (balance, ("put", 1, 275, 10)),
                       (align, ("get", 1)),
                       (balance, ("get", 1))])
    assert got == [None, None, 125, 275], got
    assert db.changes == 2, db.changes
    assert warrants.deadline(1) == balance.deadline(1) == "2040-02-29 12:00:10"


def failed_batch(db):
    warrants = db.kv("warrants", "k", "v", expiry="deadline")
    balance = db.kv("balance", "k", "v", expiry="deadline")
    try:
        db.kv_apply([(warrants, ("put", 1, 999, 10)),
                     (balance, ("put", 1, -1, 10))])
    except dsadb.Error as error:
        assert error.sqlstate == "23514" and error.batch_index == 1, (error.sqlstate, str(error))
    else:
        raise AssertionError("invalid write did not roll back both maps")


def edit(db):
    db.execute("UPDATE lives SET cid=2 WHERE id=11")
    # These are two occurrences of the same decoded object key.
    db.execute("UPDATE people SET payload=? WHERE id=1", (r'{"outer":{"a":1,"\u0061":2}}',))
    apply_batch(db)


def exercise(db):
    seed(db)
    observe(db)
    db.set_clock("2040-02-29 12:00:00")
    db.execute("BEGIN")
    db.execute("SAVEPOINT change")
    edit(db)
    observe(db, changed=True)
    db.execute("ROLLBACK TO change")
    observe(db)
    db.execute("RELEASE change")
    db.execute("COMMIT")
    # A bad write in the second map must not commit the first map
    # change, even when the caller ignores the exception.
    failed_batch(db)
    observe(db)
    db.execute("BEGIN")
    edit(db)
    db.execute("COMMIT")
    observe(db, changed=True)


def remap(db):
    # Keep both physical tables and their columns alive to rule out
    # a successful cache refresh caused merely by a backing table drop.
    db.execute("CREATE TABLE alternate(id INTEGER PRIMARY KEY, pid INTEGER, cid INTEGER)")
    db.execute("INSERT INTO alternate VALUES (31, 1, 1)")
    assert db.execute(RESIDENCE) == expected(NEXT_LIVES, PEOPLE, CITIES)
    db.execute("BEGIN")
    db.execute("DROP PROPERTY GRAPH town")
    expect_error(db, RESIDENCE, "42704")
    db.execute(GRAPH.replace("EDGE TABLES (lives KEY", "EDGE TABLES (alternate KEY"))
    assert db.execute(RESIDENCE) == [(1, 31, 1)]
    db.execute("ROLLBACK")
    assert db.execute(RESIDENCE) == expected(NEXT_LIVES, PEOPLE, CITIES)


def permissions(db):
    for sql in ("CREATE ROLE courier", "GRANT SELECT ON people TO courier",
                "GRANT SELECT ON cities TO courier", "GRANT SELECT ON lives TO courier",
                "ALTER TABLE cities ENABLE ROW LEVEL SECURITY",
                "CREATE POLICY visible_cities ON cities USING (id <> 2)",
                "SET SESSION AUTHORIZATION courier"):
        db.execute(sql)
    assert db.execute(RESIDENCE) == expected(NEXT_LIVES, PEOPLE, CITIES - {2})
    expect_error(db, VISITS, "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("REVOKE SELECT ON lives FROM courier")
    db.execute("SET SESSION AUTHORIZATION courier")
    expect_error(db, RESIDENCE, "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    assert db.execute(RESIDENCE) == expected(NEXT_LIVES, PEOPLE, CITIES)


if __name__ == "__main__":
    with dsadb.connect() as db:
        exercise(db)
        remap(db)
        permissions(db)
    with TemporaryDirectory(prefix="dsadb-labeled-") as work:
        live, snap = Path(work) / "live", Path(work) / "archive.snap"
        with dsadb.connect(live=str(live)) as db:
            exercise(db)
        with dsadb.connect(live=str(live)) as db:
            db.integrity_check()
            observe(db, changed=True)
            db.save_indexed(str(snap))
        for mode in ("load", "snapshot"):
            with dsadb.connect(**{mode: str(snap)}) as db:
                observe(db, changed=True)
    print("Labeled graph, JSON predicate, and cross-map atomicity passed across all four modes")
