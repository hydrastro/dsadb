#!/usr/bin/env python3
"""Exercise the actual CLI graph backup and restore, not a reconstruction helper.

Usage: graph_dump.py DSADB_CLI TEST_GRAPH_CATALOG
The dsadb Python extension must be on PYTHONPATH. Fixtures use only temporary
stores; TEST_GRAPH_CATALOG supplies a genuine legacy physical catalog entry.
"""
import argparse
from pathlib import Path
import sqlite3
import subprocess
import tempfile

import dsadb


def quote(text):
    return '"' + text.replace('"', '""') + '"'


def public(text):
    return '"public".' + quote(text)


def run(binary, *args, data=None):
    call = subprocess.run([binary, *map(str, args)], input=data or b"",
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60, check=False)
    assert call.returncode == 0, (args, call.stderr.decode(errors="replace"),
                                  call.stdout.decode(errors="replace")[-2000:])
    return call.stdout


def expect(call, state):
    try:
        call()
    except dsadb.Error as e:
        assert e.sqlstate == state, (state, e)
    else:
        raise AssertionError(f"expected SQLSTATE {state}")


GRAPH = 'Transit \\"graph"; Ω'
PEOPLE = 'People "live"'
CITIES = "City\\North"
SHOPS = "Boutiqués"
LIVES = 'Stays "; --'
VISITS = 'Visited Once'
KEY = 'Key "id"'
SRC = 'Arrival from'
DST = 'Destination\\id'
PERSON, CITY, SHOP = 'P "person"', 'C\\city', 'S boutique'
STAY, VISIT = 'lives "in"', 'buys;at'
VERTICES = [(PEOPLE, PERSON), (CITIES, CITY), (SHOPS, SHOP)]
EDGES = [(LIVES, CITIES, STAY), (VISITS, SHOPS, VISIT)]
DATA = {
    PEOPLE: (1, 2, 3, 7),
    CITIES: (1, 2, 3, 4),
    SHOPS: (1, 2, 5),
    LIVES: [(64,1,1),(65,1,1),(66,1,2),(67,2,1),(68,3,3),(69,1,99),(70,None,1),(71,7,4),(73,2,3)],
    VISITS: [(64,1,1),(65,1,2),(66,2,2),(67,3,5),(68,7,5)],
}
MOVED = [(75,2,3)]


def define(db, connections=LIVES):
    vertices = [f'{public(t)} KEY ({quote(KEY)}) LABEL {quote(label)}' for t, label in VERTICES]
    edges = []
    for edge, target, label in [(connections, CITIES, STAY), (VISITS, SHOPS, VISIT)]:
        edges.append(f'{public(edge)} KEY ({quote(KEY)}) SOURCE KEY ({quote(SRC)}) '
                     f'REFERENCES {public(PEOPLE)} ({quote(KEY)}) DESTINATION KEY ({quote(DST)}) '
                     f'REFERENCES {public(target)} ({quote(KEY)}) LABEL {quote(label)}')
    db.execute(f'CREATE PROPERTY GRAPH {quote(GRAPH)} VERTEX TABLES '
               f'({", ".join(vertices)}) EDGE TABLES ({", ".join(edges)})')


def populate(db, table_name=quote):
    key, src, dst = map(quote, (KEY, SRC, DST))
    for t, _ in VERTICES:
        db.execute(f'CREATE TABLE {table_name(t)} ({key} INTEGER PRIMARY KEY)')
        db.executemany(f'INSERT INTO {table_name(t)} VALUES (?)', [(i,) for i in DATA[t]])
    for t, rows in [(e, DATA[e]) for e, _, _ in EDGES] + [("moved", MOVED)]:
        db.execute(f'CREATE TABLE {table_name(t)} ({key} INTEGER PRIMARY KEY, {src} INTEGER, {dst} INTEGER)')
        db.executemany(f'INSERT INTO {table_name(t)} VALUES (?,?,?)', rows)


def install_security(db):
    db.execute("CREATE ROLE graph_read")
    db.execute("CREATE ROLE graph_consumer")
    db.execute("GRANT graph_read TO graph_consumer")
    for t in (PEOPLE, CITIES, LIVES, VISITS):
        db.execute(f"GRANT SELECT ON {public(t)} TO graph_read")
    for name, field, exclude in ((PEOPLE, KEY, 3), (CITIES, KEY, 2), (LIVES, KEY, 64)):
        db.execute(f"ALTER TABLE {public(name)} ENABLE ROW LEVEL SECURITY")
        db.execute(f"CREATE POLICY visitor ON {public(name)} FOR SELECT TO graph_read "
                   f"USING ({quote(field)} <> {exclude})")


def graph_pattern(edge, dst, name=GRAPH, src=PERSON, key=KEY):
    return (f'GRAPH_TABLE({quote(name)} MATCH (a IS {quote(src)})-[e IS {quote(edge)}]'
            f'->(b IS {quote(dst)}) COLUMNS (a.{quote(key)} AS source,'
            f' e.{quote(key)} AS event, b.{quote(key)} AS dest))')


def query(edge, dst):
    return f"SELECT * FROM {graph_pattern(edge, dst)} AS g ORDER BY 1,2,3"


STAYS = query(STAY, CITY)
VISITED = query(VISIT, SHOP)


def oracle(db, edge, target, restricted=False):
    key, src, dst = map(quote, (KEY, SRC, DST))
    sql = (f'SELECT p.{key},e.{key},d.{key} FROM {quote(PEOPLE)} p JOIN {quote(edge)} e '
           f'ON p.{key}=e.{src} JOIN {quote(target)} d ON e.{dst}=d.{key}')
    if restricted:
        restrictions = [f'p.{key}<>3']
        if target == CITIES:
            restrictions.append(f'd.{key}<>2')
        if edge == LIVES:
            restrictions.append(f'e.{key}<>64')
        sql += " WHERE " + " AND ".join(restrictions)
    return db.execute(sql + " ORDER BY 1,2,3").fetchall()


def verify_queries(db, ref):
    for sql, edge, target in ((STAYS,LIVES,CITIES), (VISITED,VISITS,SHOPS)):
        want = oracle(ref, edge, target)
        assert db.execute(sql) == want
        cte = f"WITH rows AS ({sql}) SELECT source, COUNT(*) FROM rows GROUP BY source ORDER BY source"
        ids = sorted({row[0] for row in want})
        expected = [(i, sum(r[0] == i for r in want)) for i in ids]
        assert db.execute(cte) == expected
    expect(lambda: db.execute(query(STAY, SHOP)), "42704")
    expect(lambda: db.graph_named_shortest_path(GRAPH, 1, 1), "0A000")


def verify_security(db, ref):
    def reader():
        db.execute("SET SESSION AUTHORIZATION graph_consumer")
        db.execute("SET ROLE graph_read")

    # DSADB activates ordinary membership explicitly. Reuse cached owner SQL
    # after changing authorization, then after enabling the reader role.
    nested = f"WITH allowed AS ({STAYS}) SELECT * FROM allowed ORDER BY 1,2,3"
    owner = oracle(ref, LIVES, CITIES)
    limited = oracle(ref, LIVES, CITIES, restricted=True)
    assert db.execute(STAYS) == db.execute(nested) == owner
    db.execute("SET SESSION AUTHORIZATION graph_consumer")
    expect(lambda: db.execute(STAYS), "42501")
    expect(lambda: db.execute(nested), "42501")
    db.execute("SET ROLE graph_read")
    assert db.execute(STAYS) == db.execute(nested) == limited
    expect(lambda: db.execute(VISITED), "42501")
    expect(db.dump, "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    assert db.execute(STAYS) == oracle(ref, LIVES, CITIES)
    # A grant to the inherited role stays effective and can be reverted.
    db.execute("BEGIN")
    db.execute(f"GRANT SELECT ({quote(KEY)}) ON {public(SHOPS)} TO graph_read")
    reader()
    assert db.execute(VISITED) == oracle(ref, VISITS, SHOPS, restricted=True)
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("ROLLBACK")
    reader()
    expect(lambda: db.execute(VISITED), "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("BEGIN")
    db.execute(f"REVOKE SELECT ON {public(CITIES)} FROM graph_read")
    reader()
    expect(lambda: db.execute(STAYS), "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("ROLLBACK")
    reader()
    assert db.execute(STAYS) == oracle(ref, LIVES, CITIES, restricted=True)
    db.execute("SET SESSION AUTHORIZATION DEFAULT")


def verify_rollback_dependencies(db, ref):
    expect(lambda: db.execute(f"DROP TABLE {public(CITIES)} CASCADE"), "2BP01")
    expect(lambda: db.execute(f"ALTER TABLE {public(LIVES)} RENAME COLUMN {quote(SRC)} TO temp_key"), "2BP01")
    db.execute("BEGIN")
    db.execute("SAVEPOINT change_graph")
    db.execute(f"DROP PROPERTY GRAPH {quote(GRAPH)}")
    expect(lambda: db.execute(STAYS), "42704")
    define(db, connections="moved")
    assert db.execute(STAYS) == oracle(ref, "moved", CITIES)
    db.execute("ROLLBACK TO change_graph")
    assert db.execute(STAYS) == oracle(ref, LIVES, CITIES)
    db.execute("ROLLBACK")


def labeled_roundtrip(cli, work):
    src, dst = (work / "source", work / "restored")
    with dsadb.connect(live=str(src)) as db, sqlite3.connect(":memory:") as ref:
        populate(db, public)
        populate(ref)
        define(db)
        install_security(db)
        verify_queries(db, ref)
    first = run(cli, "--database", src, "--dump")
    assert first == run(cli, "--database", src, "--dump")
    assert first.count(b"CREATE PROPERTY GRAPH ") == 1
    assert b".property_graph_members" not in first
    run(cli, "--database", dst, data=first)
    assert run(cli, "--database", src, "-e", STAYS) == run(cli, "--database", dst, "-e", STAYS)
    assert first == run(cli, "--database", dst, "--dump")
    with dsadb.connect(live=str(dst)) as db, sqlite3.connect(":memory:") as ref:
        populate(ref)
        verify_queries(db, ref)
        verify_security(db, ref)
        verify_rollback_dependencies(db, ref)
        db.integrity_check()
    assert first == run(cli, "--database", dst, "--dump")


def legacy_roundtrip(cli, fixture, work):
    source, seeded, restored = (work / name for name in ("old.snap", "seeded.snap", "old-restored.snap"))
    # The existing native C test writes a snapshot with BOTH current mappings
    # and a pre-labeled hidden catalog row. Never insert into hidden tables via SQL.
    run(fixture, work / "native-fixture", source)
    with dsadb.connect(load=str(source)) as db:
        db.execute("INSERT INTO v VALUES (1),(2),(3),(4)")
        db.execute("INSERT INTO e (id,src,dst) VALUES (10,1,2),(11,2,3),(15,1,4),(17,1,9)")
        db.save(str(seeded))
    dump = run(cli, "--load", seeded, "--dump")
    assert dump.count(b"CREATE PROPERTY GRAPH ") == 3  # current g, multi gm, legacy old
    assert b".property_graphs" not in dump and b".property_graph_members" not in dump
    assert dump == run(cli, "--paged", "--load", seeded, "--dump")
    run(cli, "--save", restored, data=dump)
    assert dump == run(cli, "--load", restored, "--dump")
    for kwargs in ({"load":str(restored)}, {"snapshot":str(restored)}):
        with dsadb.connect(**kwargs) as db:
            for name in ("g", "old"):
                assert db.graph_named_shortest_path(name, 1, 3) == (1,10,2,11,3)
                pattern = graph_pattern("e", "v", name=name, src="v", key="id")
                assert db.execute(f"SELECT * FROM {pattern} ORDER BY 1,2,3") == [
                    (1,10,2), (1,15,4), (2,11,3)]
                walk = ("WITH RECURSIVE walk(vertex, hops) AS (VALUES (1,0) UNION ALL "
                        f"SELECT m.dest, w.hops+1 FROM walk w JOIN {pattern} m "
                        "ON w.vertex=m.source WHERE w.hops<3) "
                        "SELECT vertex,MIN(hops) FROM walk GROUP BY vertex ORDER BY vertex")
                assert db.execute(walk) == [(1,0),(2,1),(3,2),(4,1)]
            db.integrity_check()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("cli")
    p.add_argument("native_catalog_fixture")
    cfg = p.parse_args()
    with tempfile.TemporaryDirectory(prefix="dsadb-graph-dump-") as directory:
        work = Path(directory)
        cli, fixture = (str(Path(x).resolve(strict=True)) for x in (cfg.cli, cfg.native_catalog_fixture))
        labeled_roundtrip(cli, work)
        legacy_roundtrip(cli, fixture, work)
    print("Graph dump: deterministic CLI round trips, SQLite graph results, restore grants/RLS and rollback passed")
