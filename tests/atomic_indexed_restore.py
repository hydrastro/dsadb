"""Transactional CLI restore of mixed indexes, graph metadata and row security."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

import dsadb


SEED = (
    "CREATE TABLE person(id INTEGER PRIMARY KEY, payload TEXT NOT NULL, active BOOLEAN, code INTEGER)",
    "CREATE TABLE place(id INTEGER PRIMARY KEY)",
    "CREATE TABLE residence(id INTEGER PRIMARY KEY, pid INTEGER, cid INTEGER)",
    "CREATE UNIQUE INDEX person_json_u ON person(JSON_VALUE(payload, '$.id' RETURNING TEXT))",
    "CREATE UNIQUE INDEX person_active_u ON person(code) WHERE active",
    "CREATE INDEX person_lower ON person(LOWER(JSON_VALUE(payload, '$.id' RETURNING TEXT)))",
    "CREATE INDEX person_plain ON person(active)",
    """CREATE PROPERTY GRAPH roster
       VERTEX TABLES (person KEY (id) LABEL member, place KEY (id) LABEL destination)
       EDGE TABLES (residence KEY (id) SOURCE KEY (pid) REFERENCES person (id)
                    DESTINATION KEY (cid) REFERENCES place (id) LABEL resides)""",
    "INSERT INTO place VALUES (1), (2)",
    "INSERT INTO residence VALUES (10,1,1),(11,2,1),(12,3,2),(13,4,9),(14,7,1)",
)
PEOPLE = ((1, "Pat", True, 11), (2, "Jules", False, 11), (3, "Mina", True, 12), (4, "Ren", True, 13))
EDGES = ((10, 1, 1), (11, 2, 1), (12, 3, 2), (13, 4, 9), (14, 7, 1))
PLACES = {1, 2}
GRAPH = """SELECT person_id, edge_id, place_id
           FROM GRAPH_TABLE(roster MATCH (p IS member)-[e IS resides]->(c IS destination)
                            COLUMNS (p.id AS person_id, e.id AS edge_id, c.id AS place_id)) AS route
           ORDER BY edge_id"""
DEFINITION = {
    "vertices": ({"label": "destination", "table": "place", "key": "id"},
                 {"label": "member", "table": "person", "key": "id"}),
    "edges": ({"label": "resides", "table": "residence", "key": "id",
               "source_label": "member", "source_key": "pid",
               "destination_label": "destination", "destination_key": "cid"},),
}
INDEXES = ("person_active_u", "person_json_u", "person_lower", "person_plain")
ROLE = (
    "CREATE ROLE resident_reader",
    "GRANT SELECT ON person TO resident_reader",
    "GRANT SELECT ON residence TO resident_reader",
    "GRANT SELECT ON place TO resident_reader",
    "ALTER TABLE person ENABLE ROW LEVEL SECURITY",
    "CREATE POLICY visible_member ON person TO resident_reader USING (active)",
    "ALTER TABLE place ENABLE ROW LEVEL SECURITY",
    "CREATE POLICY visible_place ON place TO resident_reader USING (id=1)",
)


def execute(cli, *args, data=b"", fail=False):
    result = subprocess.run([cli, *map(str, args)], input=data, capture_output=True,
                            timeout=30, check=False)
    assert bool(result.returncode) == fail, (args, result.returncode, result.stderr)
    return result


def error(db, sql, state):
    try:
        db.execute(sql)
    except dsadb.Error as exc:
        assert exc.sqlstate == state, (sql, exc.sqlstate, str(exc))
    else:
        raise AssertionError(f"expected {state}: {sql}")


def prepare(db):
    for sql in SEED:
        db.execute(sql)
    db.executemany("INSERT INTO person VALUES (?,?,?,?)",
                   [(key, '{"id":"' + name + '"}', active, code)
                    for key, name, active, code in PEOPLE])
    for sql in ROLE:
        db.execute(sql)


def visible_edges(members, destinations):
    return [(person, edge, place) for edge, person, place in EDGES
            if person in members and place in destinations]


def observe(db, writable=False):
    members = {key for key, _, _, _ in PEOPLE}
    active_members = {key for key, _, active, _ in PEOPLE if active}
    assert db.execute(GRAPH) == visible_edges(members, PLACES)
    assert db.graph_definition("roster") == DEFINITION
    assert tuple(sorted({r[0] for r in db.execute("SHOW INDEX FROM person")})) == INDEXES
    assert db.execute("""SELECT id, JSON_VALUE(payload, '$.id' RETURNING TEXT),
                                    active, code FROM person ORDER BY id""") == list(PEOPLE)
    for key, name, _, _ in PEOPLE:
        assert db.execute("""SELECT id FROM person
                             WHERE JSON_VALUE(payload, '$.id' RETURNING TEXT)=?""", (name,)) == [(key,)]
        assert db.execute("""SELECT id FROM person
                             WHERE LOWER(JSON_VALUE(payload, '$.id' RETURNING TEXT))=?""",
                          (name.lower(),)) == [(key,)]
    db.execute("SET SESSION AUTHORIZATION resident_reader")
    try:
        assert db.execute(GRAPH) == visible_edges(active_members, {1})
        assert db.graph_definition("roster") == DEFINITION
    finally:
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
    assert db.execute(GRAPH) == visible_edges(members, PLACES)
    if writable:
        error(db, "DROP TABLE place CASCADE", "2BP01")
        db.execute("BEGIN")
        db.execute("INSERT INTO person VALUES (20, '{\"id\":\"New\"}', FALSE, 11)")
        db.execute("ROLLBACK")
        error(db, """INSERT INTO person VALUES (21, '{"id":"Pat"}', FALSE, 99)""", "23505")
        error(db, """INSERT INTO person VALUES (22, '{"id":"Other"}', TRUE, 11)""", "23505")
        assert db.execute("SELECT COUNT(*) FROM person") == [(len(PEOPLE),)]


def replay(cli, database, script, fail=False):
    return execute(cli, "--database", database, "-X", "-1", "-v", "ON_ERROR_STOP=1",
                   "-f", script, fail=fail)


def main(cli):
    with TemporaryDirectory(prefix="dsadb-indexed-restore-") as directory:
        work = Path(directory)
        original = work / "original"
        backup = work / "backup.sql"
        with dsadb.connect(live=str(original)) as db:
            prepare(db)
            observe(db, writable=True)
        execute(cli, "--database", original, "--dump-to", backup)
        dump = backup.read_bytes()
        assert dump == execute(cli, "--database", original, "--dump").stdout
        assert dump.count(b"CREATE PROPERTY GRAPH") == 1

        # A late error means every earlier object, row and index must
        # roll back together; the preexisting table must be preserved.
        shell = work / "shell"
        with dsadb.connect(live=str(shell)) as db:
            db.execute("CREATE TABLE unrelated(n INTEGER PRIMARY KEY)")
            db.execute("INSERT INTO unrelated VALUES (42)")
        broken = work / "broken.sql"
        broken.write_bytes(dump + b"\nSELECT 1 / 0;\n")
        failed = replay(cli, shell, broken, fail=True)
        assert b"division by zero" in failed.stderr.lower(), failed.stderr
        with dsadb.connect(live=str(shell)) as db:
            assert db.execute("SELECT n FROM unrelated") == [(42,)]
            assert not db.execute("""SELECT table_name FROM information_schema.tables
                                      WHERE table_name IN ('person','place','residence')""")
            error(db, GRAPH, "42704")

        replay(cli, shell, backup)
        manual = work / "manual"
        execute(cli, "--database", manual, data=b"BEGIN;\n" + dump + b"COMMIT;\n")
        snapshot = work / "restored.snap"
        for path in (shell, manual):
            with dsadb.connect(live=str(path)) as db:
                db.integrity_check()
                observe(db, writable=True)
                if path == manual:
                    db.save_indexed(str(snapshot))

        for mode in ("load", "snapshot"):
            with dsadb.connect(**{mode: str(snapshot)}) as db:
                observe(db)
        assert execute(cli, "--paged", "--load", snapshot, "--dump").stdout == dump

        # A writer folds the row-layout DDL into an indexed checkpoint
        # first. The paged reader must preserve graph visibility and
        # results there; this is not an assertion of paged-write support.
        execute(cli, "--database", manual, "--vacuum-indexed")
        with dsadb.connect(live=str(manual), reader=True) as db:
            observe(db)
        assert execute(cli, "--paged", "--database", manual, "--dump").stdout == dump
    print("Atomic indexed restore: two CLI transaction modes, late rollback/retry, "
          "and expression/partial/ordinary index, graph and RLS parity across five reopens")


if __name__ == "__main__":
    main(sys.argv[1])
