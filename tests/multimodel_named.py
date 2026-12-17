"""Named graphs, JSON_QUERY and KV expiry share a transaction and durable image."""
from collections import deque
from pathlib import Path
from tempfile import TemporaryDirectory
import json

import dsadb


NAME = "routes"
DDL = """CREATE PROPERTY GRAPH routes
         VERTEX TABLES (node KEY (id))
         EDGE TABLES (arc KEY (id)
             SOURCE KEY (src) REFERENCES node (id)
             DESTINATION KEY (dst) REFERENCES node (id))"""
T0 = "2040-02-29 12:00:00"
DUE = "2040-02-29 12:00:03"
INITIAL_ARCS = ((10, 1, 2), (20, 2, 3), (30, 2, 5), (40, 4, 3))
NEXT_ARCS = ((10, 1, 2), (20, 2, 4), (30, 2, 5), (40, 4, 3))
V = frozenset(range(1, 6))


def expect_error(state, call, *args):
    try:
        call(*args)
    except dsadb.Error as error:
        assert error.sqlstate == state, (state, error.sqlstate, str(error))
    else:
        raise AssertionError(f"expected {state}: {args!r}")


def path(vertices, arcs, source, target):
    """Independent BFS over visible edges and vertices; edges break shortest-path ties."""
    if source not in vertices or target not in vertices:
        return None
    work = deque([(source,)])
    seen = {source}
    while work:
        current = work.popleft()
        if current[-1] == target:
            return current
        for edge, start, end in sorted(arcs):
            if current[-1] == start and end in vertices and end not in seen:
                seen.add(end)
                work.append((*current, edge, end))
    return None


def seed(db):
    for sql in ("CREATE TABLE node(id INTEGER PRIMARY KEY, payload TEXT)",
                "CREATE TABLE arc(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)",
                "CREATE TABLE status(id INTEGER PRIMARY KEY, v INTEGER, until_at TIMESTAMP)"):
        db.execute(sql)
    db.executemany("INSERT INTO node VALUES (?, ?)",
                   [(i, json.dumps({"history": [i]})) for i in sorted(V)])
    db.executemany("INSERT INTO arc VALUES (?,?,?)", INITIAL_ARCS)
    db.execute(DDL)
    db.set_clock(T0)
    status = db.kv("status", "id", "v", expiry="until_at")
    # 1 is due exactly at DUE; 2 survives; 3 has no deadline; 9 is due
    # but outside the cleanup's key band. SQL reads see the physical keys.
    status.apply([("put", 1, 100, 3), ("put", 2, 200, 30),
                  ("put", 3, 300), ("put", 9, 900, 2)])


def call_path(db, target):
    return db.graph_named_shortest_path(NAME, 1, target)


def observe(db, arcs, history, physical):
    for target in (*sorted(V), 99):
        assert call_path(db, target) == path(V, arcs, 1, target)
    values = db.execute("""SELECT JSON_QUERY(payload,'$.history[*]' WITH ARRAY WRAPPER)
                           FROM node WHERE id=2""")
    assert len(values) == 1 and json.loads(values[0][0]) == history, values
    assert db.execute("SELECT id FROM status ORDER BY id") == [(i,) for i in physical]


def change(db):
    db.execute("UPDATE arc SET dst=4 WHERE id=20")
    db.execute("UPDATE node SET payload=? WHERE id=2", (json.dumps({"history": [2, 4]}),))
    status = db.kv("status", "id", "v", expiry="until_at")
    return status


def sweep_first(db, status):
    assert status.sweep_page(1, 3, limit=2) == (2, 1, 2)
    assert db.changes == 1
    assert status.sweep_page(1, 3, limit=2, after=2) == (1, 0, None)
    assert db.changes == 0


def exercise(db):
    seed(db)
    original, changed = (1, 2, 3, 9), (2, 3, 9)
    observe(db, INITIAL_ARCS, [2], original)
    db.set_clock(DUE)
    db.execute("BEGIN")
    db.execute("SAVEPOINT change")
    page = change(db)
    sweep_first(db, page)
    observe(db, NEXT_ARCS, [2, 4], changed)
    assert page.get(1) is dsadb.MISSING and page.get(2) == 200 and page.get(9) is dsadb.MISSING
    db.execute("ROLLBACK TO change")
    observe(db, INITIAL_ARCS, [2], original)
    db.execute("RELEASE change")
    db.execute("ROLLBACK")

    db.execute("BEGIN")
    page = change(db)
    sweep_first(db, page)
    db.execute("COMMIT")
    observe(db, NEXT_ARCS, [2, 4], changed)
    # Dropping the catalog definition makes lookups fail inside the
    # transaction; rollback must restore it and the exact durable graph.
    db.execute("BEGIN")
    db.execute("DROP PROPERTY GRAPH routes")
    expect_error("42704", call_path, db, 3)
    db.execute("ROLLBACK")
    observe(db, NEXT_ARCS, [2, 4], changed)


def permissions(db):
    for sql in ("CREATE ROLE courier", "GRANT SELECT ON node TO courier",
                "GRANT SELECT ON arc TO courier", "ALTER TABLE node ENABLE ROW LEVEL SECURITY",
                "CREATE POLICY visible_nodes ON node USING (id <> 2)",
                "SET SESSION AUTHORIZATION courier"):
        db.execute(sql)
    assert call_path(db, 3) == path(V - {2}, NEXT_ARCS, 1, 3) is None
    assert call_path(db, 1) == (1,)
    assert db.execute("SELECT JSON_QUERY(payload, '$.history') FROM node WHERE id=2") == []
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("REVOKE SELECT ON arc FROM courier")
    db.execute("SET SESSION AUTHORIZATION courier")
    expect_error("42501", call_path, db, 3)
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    assert call_path(db, 3) == path(V, NEXT_ARCS, 1, 3)


def names_across_modes():
    def ident(value):
        return '"' + value.replace('"', '""') + '"'

    # Delimited names contain both literal backslashes and quotes. Using
    # a different SQL client's string mode must neither rename the object
    # on lookup nor interpret the generated read's identifiers as strings.
    name, v, e, k = ('Loop\\n"Map', 'V\\t"node', 'E\\n"arc', 'i\\t"d')
    g, v, e, k = map(ident, (name, v, e, k))
    with dsadb.connect() as db:
        db.execute(f"CREATE TABLE {v}({k} INTEGER PRIMARY KEY)")
        db.execute(f"CREATE TABLE {e}({k} INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)")
        db.execute(f"INSERT INTO {v} VALUES (1), (2)")
        db.execute(f"INSERT INTO {e} VALUES (9, 1, 2)")
        db.execute("SET standard_conforming_strings=off")
        db.execute(f"CREATE PROPERTY GRAPH {g} VERTEX TABLES ({v} KEY ({k})) "
                   f"EDGE TABLES ({e} KEY ({k}) SOURCE KEY (src) REFERENCES {v} ({k}) "
                   f"DESTINATION KEY (dst) REFERENCES {v} ({k}))")
        assert db.graph_named_shortest_path(name, 1, 2) == (1, 9, 2)
        db.execute("SET sql_mode=''")
        assert db.graph_named_shortest_path(name, 1, 2) == (1, 9, 2)
        db.execute("SET sql_mode=DEFAULT")
        db.execute(f"DROP PROPERTY GRAPH {g}")
        expect_error("42704", db.graph_named_shortest_path, name, 1, 2)


if __name__ == "__main__":
    names_across_modes()
    with dsadb.connect() as db:
        exercise(db)
        permissions(db)
    with TemporaryDirectory(prefix="dsadb-cross-model-") as work:
        live, snap = Path(work) / "live", Path(work) / "archive.snap"
        with dsadb.connect(live=str(live)) as db:
            exercise(db)
        with dsadb.connect(live=str(live)) as db:
            db.integrity_check()
            observe(db, NEXT_ARCS, [2, 4], (2, 3, 9))
            db.save_indexed(str(snap))
        for mode in ("load", "snapshot"):
            with dsadb.connect(**{mode: str(snap)}) as db:
                observe(db, NEXT_ARCS, [2, 4], (2, 3, 9))
    print("Named graph, SQL/JSON query and bounded KV states passed in memory, live reopen and indexed snapshots")
