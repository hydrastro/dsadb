"""Declared one-hop properties: exact SQL types, column grants, and backup."""
from pathlib import Path
import random
import sqlite3
import sys
import tempfile

import dsadb

from graph_dump import run
from graph_table import failure, quote


def create(db, prop="nickname AS name,note", graph="g"):
    db.execute(
        f"CREATE PROPERTY GRAPH {graph} VERTEX TABLES (p KEY(id) LABEL person PROPERTIES ({prop}),"
        " city KEY(id) PROPERTIES (height)) EDGE TABLES (road KEY(id)"
        " SOURCE KEY(src) REFERENCES p(id) DESTINATION KEY(dst) REFERENCES city(id)"
        " LABEL lives PROPERTIES (ranking AS k, payload))"
    )


def query(columns, graph="g"):
    return ("SELECT * FROM GRAPH_TABLE(" + graph +
            " MATCH (a IS person)-[e IS lives]->(b IS city) COLUMNS (" + columns + ")) ORDER BY 1")


KEYS = query("e.id AS edge_id,a.id AS person_id,b.id AS city_id")
VISIBLE = query("e.id AS edge_id,a.name AS person_name,b.height AS city_height,e.k AS rank")
FULL = query("e.id AS edge_id,a.name AS person_name,a.note AS comment,"
             "b.height AS city_height,e.k AS rank,e.payload AS doc")
PUBLIC = [(7, "tony", 12.5, 50), (8, "jo", None, 100), (9, None, 12.5, None)]


def setup(db):
    for sql in (
        "CREATE TABLE p (id INTEGER PRIMARY KEY,nickname TEXT,note TEXT,private_name TEXT,"
        " doubled INTEGER GENERATED ALWAYS AS (id*2) STORED)",
        "CREATE TABLE city (id INTEGER PRIMARY KEY,height DOUBLE PRECISION,secret TEXT,open INTEGER NOT NULL)",
        "CREATE TABLE road (id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER,ranking INTEGER,payload BLOB)",
        "INSERT INTO p (id,nickname,note,private_name) VALUES"
        " (1,'tony','n1','formal1'), (2,'jo',NULL,'formal2'), (3,NULL,'n3','formal3')",
        "INSERT INTO city VALUES (1,12.5,'private',1), (2,NULL,NULL,0)",
        "INSERT INTO road VALUES (7,1,1,50,X'AB'), (8,2,2,100,NULL), (9,3,1,NULL,X'00'),"
        " (10,1,99,1,NULL), (11,NULL,1,2,NULL)",
    ):
        db.execute(sql)
    create(db)


def roles(db):
    for sql in (
        "CREATE ROLE reader",
        "GRANT SELECT (id,nickname) ON p TO reader",
        "GRANT SELECT (id,height,open) ON city TO reader",
        "GRANT SELECT (id,src,dst,ranking) ON road TO reader",
        "ALTER TABLE p ENABLE ROW LEVEL SECURITY",
        "CREATE POLICY visible_person ON p USING (id<>100)",
        "ALTER TABLE city ENABLE ROW LEVEL SECURITY",
        "CREATE POLICY visible_city ON city USING (open=1)",
        "ALTER TABLE road ENABLE ROW LEVEL SECURITY",
        "CREATE POLICY visible_road ON road USING (id>=7)",
        "CREATE SCHEMA shadow",
        "CREATE TABLE shadow.p(id INTEGER PRIMARY KEY,nickname TEXT)",
        "INSERT INTO shadow.p VALUES (1,'shadow name')",
        "GRANT SELECT ON shadow.p TO reader",
        "SET SESSION AUTHORIZATION reader",
    ):
        db.execute(sql)


def authorization(db):
    # The policy wrapper must neither widen the required columns nor
    # find a relation of the same name outside public.
    db.execute("SET SCHEMA shadow")
    assert db.execute(VISIBLE) == [PUBLIC[0], PUBLIC[2]]
    assert db.execute(KEYS) == [(7, 1, 1), (9, 3, 1)]
    failure(db, FULL, "42501")
    failure(db, query("a.note AS no_permission"), "42501")
    failure(db, query("e.payload AS no_permission"), "42501")
    failure(db, query("a.nickname AS not_declared"), "42703")
    failure(db, query("e.src AS not_declared"), "42703")
    failure(db, 'SELECT * FROM public.".property_graph_fields"', "42P01")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("SET SCHEMA public")


def validate(db):
    bad = [("ghost", "42703"), ("doubled", "0A000"), ('".hidden" AS exposed', "42703"),
           ("nickname AS id", "42701"), ("note AS clash,nickname AS clash", "42701"),
           ("nickname || note AS expression", "42601"),
           (",".join("nickname AS f" + str(i) for i in range(9)), "54000")]
    for prop, state in bad:
        try:
            create(db, prop, graph="invalid")
        except dsadb.Error as e:
            assert e.sqlstate == state, (prop, e.sqlstate, e)
        else:
            raise AssertionError(prop)
        failure(db, query("a.id AS ident", graph="invalid"), "42704")
    for ddl in ("ALTER TABLE p DROP COLUMN nickname CASCADE",
                "ALTER TABLE p RENAME COLUMN nickname TO formal",
                "ALTER TABLE city ALTER COLUMN height TYPE TEXT",
                "DROP TABLE road CASCADE"):
        failure(db, ddl, "2BP01")
    db.execute("CREATE PROPERTY GRAPH old VERTEX TABLES (p KEY(id)) "
               "EDGE TABLES (road KEY(id) SOURCE KEY(src) REFERENCES p(id) "
               "DESTINATION KEY(dst) REFERENCES p(id))")
    assert db.execute("SELECT id FROM GRAPH_TABLE(old MATCH (a IS p)-[e IS road]->(b IS p) "
                      "COLUMNS(e.id AS id)) ORDER BY 1") == [(7,), (8,), (9,)]
    failure(db, "SELECT * FROM GRAPH_TABLE(old MATCH (a IS p)-[e IS road]->(b IS p) "
                "COLUMNS(a.nickname AS n))", "42703")


def live_backup(cli):
    with tempfile.TemporaryDirectory(prefix="dsadb-graph-properties-") as tmp:
        tmp = Path(tmp)
        source, restored = tmp / "source.snap", tmp / "restored.snap"
        with dsadb.connect() as db:
            setup(db)
            assert db.execute(FULL) == [
                (7, "tony", "n1", 12.5, 50, b"\xab"),
                (8, "jo", None, None, 100, None),
                (9, None, "n3", 12.5, None, b"\x00"),
            ]
            validate(db)
            roles(db)
            authorization(db)
            db.execute("REVOKE SELECT (nickname) ON p FROM reader")
            db.execute("SET SESSION AUTHORIZATION reader")
            failure(db, VISIBLE, "42501")
            assert db.execute(KEYS) == [(7, 1, 1), (9, 3, 1)]
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute("GRANT SELECT (nickname) ON p TO reader")
            db.execute("REVOKE SELECT (open) ON city FROM reader")
            db.execute("SET SESSION AUTHORIZATION reader")
            failure(db, KEYS, "42501")  # not projected, but the policy still needs it
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute("GRANT SELECT (open) ON city TO reader")
            db.save(str(source))
        with dsadb.connect(snapshot=str(source)) as db:
            assert db.execute(VISIBLE) == PUBLIC
        dump = run(cli, "--load", source, "--dump")
        assert b".property_graph_fields" not in dump
        assert dump.index(b"PROPERTIES (") > dump.index(b'CREATE TABLE "p"')
        assert b'PROPERTIES ("nickname" AS "name", "note")' in dump
        assert dump == run(cli, "--paged", "--load", source, "--dump")
        run(cli, "--save", restored, data=dump)
        assert dump == run(cli, "--load", restored, "--dump")
        with dsadb.connect(load=str(restored)) as db:
            assert db.execute(VISIBLE) == PUBLIC
            db.execute("SET SESSION AUTHORIZATION reader")
            authorization(db)


def differential():
    rng = random.Random(675341)
    with dsadb.connect() as db, sqlite3.connect(":memory:") as ref:
        schema = (
            "CREATE TABLE p (id INTEGER PRIMARY KEY,nickname TEXT,note TEXT)",
            "CREATE TABLE city (id INTEGER PRIMARY KEY,height DOUBLE PRECISION)",
            "CREATE TABLE road (id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER,ranking INTEGER,payload BLOB)",
        )
        for conn in (db, ref):
            for sql in schema:
                conn.execute(sql)
        create(db)
        prop = ("GRAPH_TABLE(g MATCH (a IS person)-[e IS lives]->(b IS city) COLUMNS ("
                "e.id AS edge_id,a.name AS person_name,a.note AS comment,"
                "b.height AS city_height,e.k AS ranking,e.payload AS doc))")
        relational = ("(SELECT e.id AS edge_id,p.nickname AS person_name,p.note AS comment,"
                      "c.height AS city_height,e.ranking AS ranking,e.payload AS doc "
                      "FROM p JOIN road e ON e.src=p.id JOIN city c ON e.dst=c.id)")
        tests = [
            "SELECT * FROM {m} ORDER BY edge_id",
            "SELECT * FROM {m} WHERE comment IS NULL OR city_height>=4 ORDER BY edge_id",
            "WITH qs AS (SELECT * FROM {m}) SELECT person_name,COUNT(*),COUNT(city_height),SUM(ranking) "
            "FROM qs GROUP BY person_name ORDER BY person_name NULLS LAST",
            "SELECT m.* FROM (SELECT 1 AS marker) anchor JOIN {m} AS m ON marker=1 ORDER BY edge_id",
            "SELECT edge_id,person_name FROM {m} WHERE ranking<0 UNION ALL "
            "SELECT edge_id,person_name FROM {m} WHERE ranking IS NULL ORDER BY edge_id",
        ]
        for _ in range(24):
            # IDs overlap across labels, with null, orphan, self and parallel endpoints.
            ids = [-5, -1, 0, 1, 5]
            people = [(i, rng.choice(("été", "a", "", None)), rng.choice(("n", None))) for i in ids]
            cities = [(i, rng.choice((8.5, 0.125, -2.0, None))) for i in ids]
            edges = [(i, rng.choice(ids+[None, 99]), rng.choice(ids+[None, 99]),
                      rng.choice((-8, 0, 9, None)), rng.choice((b"", b"\x00", b"a", None)))
                     for i in range(-9, 23)]
            for conn in (db, ref):
                for name, rows in (("p", people), ("city", cities), ("road", edges)):
                    conn.execute("DELETE FROM " + name)
                    markers = ",".join("?" for _ in rows[0])
                    conn.executemany("INSERT INTO " + name + " VALUES (" + markers + ")", rows)
            for template in tests:
                want = ref.execute(template.format(m=relational)).fetchall()
                actual = db.execute(template.format(m=prop))
                assert actual == want, (template, want, actual)
    return 24*len(tests)


def quoted_live(cli):
    q = quote
    graph, vertex, edge = ('Flight. "Ω"\\north', 'Vertex Ω\\name', 'Edge "events"')
    label, link = ('Airport. type', 'Leg "out"')
    first, second, field = ('Raw "a"\\first', 'Raw. b', 'display. Ω"\\')
    efield = 'distance "km"'
    query = (f"SELECT * FROM GRAPH_TABLE({q(graph)} MATCH (a IS {q(label)})-[r IS {q(link)}]"
             f"->(b IS {q(label)}) COLUMNS (a.{q(field)} AS sender, r.{q(efield)} AS distance,"
             f" b.{q(field)} AS receiver))")
    first_answer, second_answer = [("from", 8, "to")], [("up", 8, "down")]

    def declare(db, backing):
        db.execute(f"CREATE PROPERTY GRAPH {q(graph)} VERTEX TABLES ({q(vertex)} KEY(id)"
                   f" LABEL {q(label)} PROPERTIES ({q(backing)} AS {q(field)}))"
                   f" EDGE TABLES ({q(edge)} KEY (id) SOURCE KEY (a) REFERENCES {q(vertex)}(id)"
                   f" DESTINATION KEY (b) REFERENCES {q(vertex)}(id) LABEL {q(link)}"
                   f" PROPERTIES (dist AS {q(efield)}))")

    with tempfile.TemporaryDirectory(prefix="dsadb-graph-properties-live-") as directory:
        live, snapshot, restored = (str(Path(directory) / n) for n in ("live", "before.snap", "restored.snap"))
        with dsadb.connect(live=live) as db:
            db.execute("SET standard_conforming_strings = off")
            db.execute(f"CREATE TABLE {q(vertex)} (id INTEGER PRIMARY KEY,{q(first)} TEXT,{q(second)} TEXT)")
            db.execute(f"CREATE TABLE {q(edge)} (id INTEGER PRIMARY KEY,a INTEGER,b INTEGER,dist INTEGER)")
            db.executemany(f"INSERT INTO {q(vertex)} VALUES (?,?,?)", [(1,"from","up"), (2,"to","down")])
            db.execute(f"INSERT INTO {q(edge)} VALUES (5,1,2,8)")
            declare(db, first)
            assert db.execute(query) == first_answer
            db.save(snapshot)
            db.vacuum_indexed()

        # Catalog DDL needs a resident writer and exclusive live lock.
        # Verify the indexed live reader before DDL and pin a physical
        # snapshot across the remap without taking a live directory lock.
        with dsadb.connect(live=live, reader=True) as db:
            assert db.execute(query) == first_answer
        with dsadb.connect(snapshot=snapshot) as pinned:
            assert pinned.execute(query) == first_answer
            with dsadb.connect(live=live) as writer:
                writer.execute("BEGIN")
                writer.execute(f"DROP PROPERTY GRAPH {q(graph)}")
                declare(writer, second)
                assert writer.execute(query) == second_answer
                writer.execute("COMMIT")
            assert pinned.execute(query) == first_answer
        for kwargs in ({}, {"reader": True}):
            with dsadb.connect(live=live, **kwargs) as fresh:
                assert fresh.execute(query) == second_answer
                fresh.integrity_check()
        dump = run(cli, "--database", live, "--dump")
        assert q(field).encode() in dump and q(second).encode() in dump
        run(cli, "--save", restored, data=dump)
        assert dump == run(cli, "--paged", "--load", restored, "--dump")
        with dsadb.connect(snapshot=restored) as fresh:
            assert fresh.execute(query) == second_answer


if __name__ == "__main__":
    live_backup(sys.argv[1])
    comparisons = differential()
    quoted_live(sys.argv[1])
    print(f"Graph properties: {comparisons} SQLite checks, scoped grants/RLS, dependency, canonical backup, quoted pinned/reopened reads passed")
