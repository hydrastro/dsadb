#!/usr/bin/env python3
"""Named graph metadata: copy, catalog scope, role visibility and reopen."""
import argparse
from pathlib import Path
import subprocess
import tempfile

import dsadb


def q(name):
    return '"' + name.replace('"', '""') + '"'


def run(path, *args, data=b""):
    return subprocess.run([path, *map(str, args)], input=data, capture_output=True,
                          timeout=60, check=True).stdout


def problem(call, state):
    try:
        call()
    except dsadb.Error as e:
        assert e.sqlstate == state, (state, e)
        return e.status, e.sqlstate, str(e)
    raise AssertionError(f"expected {state}")


GRAPH = 'Fjord "map"\\Ω.2'
PERSON, CITY, ISLAND = "people \"ids\"", "harbours\\dock", "islands"
FERRY, BRIDGE = 'ferry "links"', "bridges"
PK, CK, IK, EK, SRC, DST = "person id", "HarbourID", "id", '\u03b5 "key"', "from", "destination\\key"
Z, A, M = "Zulu", "Alpha", "M\u00f8te"
F, B = "\u03b2 ferry", '"bridge"'


def graph_ddl(ferry=FERRY):
    quoted = [q(x) for x in (GRAPH, PERSON, CITY, ISLAND, ferry, BRIDGE, PK, CK, IK, EK, SRC, DST, Z, A, M, F, B)]
    g, p, c, i, f, b, pk, ck, ik, ek, src, dst, zl, al, ml, fl, bl = quoted
    return (f"CREATE PROPERTY GRAPH {g} VERTEX TABLES ({p} KEY ({pk}) LABEL {zl},"
            f" {i} KEY ({ik}) LABEL {ml}, {c} KEY ({ck}) LABEL {al}) EDGE TABLES "
            f"({f} KEY ({ek}) SOURCE KEY ({src}) REFERENCES {p} ({pk}) DESTINATION KEY ({dst}) "
            f"REFERENCES {c} ({ck}) LABEL {fl}, {b} KEY ({ek}) SOURCE KEY ({src}) REFERENCES {c} ({ck}) "
            f"DESTINATION KEY ({dst}) REFERENCES {p} ({pk}) LABEL {bl})")


def want(ferry=FERRY):
    vertices = ((A, CITY, CK), (M, ISLAND, IK), (Z, PERSON, PK))
    edges = ((B, BRIDGE, EK, A, Z), (F, ferry, EK, Z, A))
    return {"vertices": tuple({"label": label, "table": table, "key": key}
                              for label, table, key in vertices),
            "edges": tuple({"label": label, "table": table, "key": key,
                            "source_label": a, "source_key": SRC,
                            "destination_label": b, "destination_key": DST}
                           for label, table, key, a, b in edges)}


def install(db):
    db.execute(f"CREATE TABLE {q(PERSON)} ({q(PK)} INTEGER PRIMARY KEY, private_note TEXT)")
    for t, key in ((CITY, CK), (ISLAND, IK)):
        db.execute(f"CREATE TABLE {q(t)} ({q(key)} INTEGER PRIMARY KEY)")
    for t in (FERRY, BRIDGE, "alternate"):
        db.execute(f"CREATE TABLE {q(t)} ({q(EK)} INTEGER PRIMARY KEY,{q(SRC)} INTEGER,{q(DST)} INTEGER)")
        db.execute(f"INSERT INTO {q(t)} VALUES (1,5,5)")
    db.execute(f"INSERT INTO {q(PERSON)} VALUES (5,'unmapped'),(9,NULL)")
    db.execute(f"INSERT INTO {q(CITY)} VALUES (5)")
    db.execute(graph_ddl())
    db.execute("CREATE ROLE inspect_user")
    db.execute(f"GRANT SELECT ({q(PK)}) ON {q(PERSON)} TO inspect_user")
    db.execute(f"GRANT SELECT ({q(CK)}) ON {q(CITY)} TO inspect_user")
    db.execute(f"GRANT SELECT ({q(EK)}, {q(SRC)}, {q(DST)}) ON {q(BRIDGE)} TO inspect_user")
    db.execute(f"GRANT SELECT ({q(EK)}, {q(SRC)}) ON {q(FERRY)} TO inspect_user")
    db.execute(f"ALTER TABLE {q(CITY)} ENABLE ROW LEVEL SECURITY")
    db.execute(f"CREATE POLICY nobody ON {q(CITY)} USING (FALSE)")


def verify(db):
    assert db.graph_definition(name=GRAPH) == want()
    db.execute("CREATE SCHEMA shadow")
    db.execute(f"CREATE TABLE shadow.{q(PERSON)} (other INTEGER PRIMARY KEY)")
    db.execute("SET SCHEMA shadow")
    assert db.graph_definition(GRAPH) == want()
    db.execute("SET SCHEMA public")
    db.execute("SET SESSION AUTHORIZATION inspect_user")
    missing = problem(lambda: db.graph_definition("not present"), "42501")
    assert problem(lambda: db.graph_definition(GRAPH), "42501") == missing
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute(f"GRANT SELECT ({q(DST)}) ON {q(FERRY)} TO inspect_user")
    db.execute("SET SESSION AUTHORIZATION inspect_user")
    # All endpoints are now readable, but even an isolated vertex remains
    # part of a complete definition and cannot be disclosed without SELECT.
    assert problem(lambda: db.graph_definition(GRAPH), "42501") == missing
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute(f"GRANT SELECT ({q(IK)}) ON {q(ISLAND)} TO inspect_user")
    db.execute("SET SESSION AUTHORIZATION inspect_user")
    assert db.graph_definition(GRAPH) == want()
    problem(lambda: db.execute('SELECT * FROM public.".property_graph_members"'), "42P01")
    assert db.execute(f"SELECT {q(CK)} FROM {q(CITY)}") == []  # metadata is not data visibility
    problem(lambda: db.execute(f"SELECT private_note FROM {q(PERSON)}"), "42501")
    keep = db.graph_definition(GRAPH)
    keep["vertices"][0]["label"] = "local copy"
    assert db.graph_definition(GRAPH) == want()
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("BEGIN")
    db.execute(f"REVOKE SELECT ({q(SRC)}) ON {q(BRIDGE)} FROM inspect_user")
    db.execute("SET SESSION AUTHORIZATION inspect_user")
    assert problem(lambda: db.graph_definition(GRAPH), "42501") == missing
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("ROLLBACK")
    db.execute("SET SESSION AUTHORIZATION inspect_user")
    assert db.graph_definition(GRAPH) == want()
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    snapshot = db.graph_definition(GRAPH)
    db.execute("BEGIN")
    db.execute("SAVEPOINT alt")
    db.execute(f"DROP PROPERTY GRAPH {q(GRAPH)}")
    problem(lambda: db.graph_definition(GRAPH), "42704")
    db.execute(graph_ddl("alternate"))
    assert db.graph_definition(GRAPH) == want("alternate")
    assert snapshot == want()
    db.execute("ROLLBACK TO alt")
    assert db.graph_definition(GRAPH) == want()
    db.execute("ROLLBACK")
    problem(lambda: db.graph_definition(GRAPH.lower()), "42704")
    try:
        db.graph_definition(GRAPH + "\0ignored")
    except ValueError:
        pass
    else:
        raise AssertionError("an embedded NUL must not truncate an exact name")
    for mode in ("SET standard_conforming_strings=off", "SET sql_mode=''"):
        db.execute(mode)
        assert db.graph_definition(GRAPH) == want()
    db.execute("SET sql_mode=DEFAULT")
    db.execute("SET standard_conforming_strings=on")
    db.integrity_check()


def legacy(db):
    homogeneous = {"vertices": ({"label": "v", "table": "v", "key": "id"},),
                   "edges": ({"label": "e", "table": "e", "key": "id",
                              "source_label": "v", "source_key": "src",
                              "destination_label": "v", "destination_key": "dst"},)}
    assert db.graph_definition("old") == db.graph_definition("g") == homogeneous
    labeled = db.graph_definition("gm")
    assert [v["label"] for v in labeled["vertices"]] == ["city", "person", "shop"]
    assert [(e["source_label"], e["destination_label"]) for e in labeled["edges"]] == [
        ("person", "city"), ("person", "shop")]
    db.execute("SET SESSION AUTHORIZATION ann")
    problem(lambda: db.graph_definition("old"), "42501")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("cli")
    p.add_argument("native_catalog_fixture")
    cfg = p.parse_args()
    cli, fixture = (str(Path(x).resolve(strict=True)) for x in (cfg.cli, cfg.native_catalog_fixture))
    with tempfile.TemporaryDirectory(prefix="dsadb-graph-metadata-") as work:
        root = Path(work)
        live, sqlsnap, old, restored = (root / n for n in ("live", "restored.snap", "old.snap", "old-restored.snap"))
        with dsadb.connect(live=str(live)) as db:
            install(db)
            verify(db)
        with dsadb.connect(live=str(live)) as db:
            db.execute("SET SESSION AUTHORIZATION inspect_user")
            assert db.graph_definition(GRAPH) == want()
        dump = run(cli, "--database", live, "--dump")
        run(cli, "--save", sqlsnap, data=dump)
        for kwargs in ({"load":str(sqlsnap)}, {"snapshot":str(sqlsnap)}):
            with dsadb.connect(**kwargs) as db:
                db.execute("SET SESSION AUTHORIZATION inspect_user")
                assert db.graph_definition(GRAPH) == want()
        run(fixture, root / "legacy-live", old)
        dump = run(cli, "--load", old, "--dump")
        run(cli, "--save", restored, data=dump)
        for snap in (old, restored):
            for kwargs in ({"load":str(snap)}, {"snapshot":str(snap)}):
                with dsadb.connect(**kwargs) as db:
                    legacy(db)
    print("Graph definition: exact copies, column grants, RLS, transaction, legacy and reopen passed")


if __name__ == "__main__":
    main()
