"""One logical transaction preserves FK chains, graph properties and JSON values."""

import json
from pathlib import Path
import sqlite3
import sys
from tempfile import TemporaryDirectory

import dsadb
from atomic_indexed_restore import error, execute, replay


MEMBERS = ((10, 1, "B", 'Zoë "Z"', True), (11, 2, "B", "Ari", False),
           (12, 1, "B", "李", True))
TEAMS = ((20, 1, "B", "Blue", 10), (21, 2, "B", "Green", 11))
EDGES = ((100, 10, 20, "first", "review 1"), (101, 11, 21, "second", "review 2"),
         (102, 12, 20, None, "review 3"))

# An explicitly formatted fragment keeps a wide number and its nested
# structure rather than becoming a string in the serialized property.
ATTRIBUTES = '  {"serial":922337203685477580812345, "tags":[ "x", null ]}  '

SCHEMA = (
    """CREATE TABLE team(id INTEGER PRIMARY KEY, tenant INTEGER NOT NULL,
                         external_code TEXT NOT NULL, title TEXT NOT NULL, leader_id INTEGER)""",
    "CREATE UNIQUE INDEX team_code_u ON team(tenant,external_code)",
    """CREATE TABLE member(id INTEGER PRIMARY KEY, tenant INTEGER NOT NULL, team_code TEXT NOT NULL,
                           display_name TEXT NOT NULL, active BOOLEAN NOT NULL, profile TEXT NOT NULL
                           CHECK (profile IS JSON OBJECT WITH UNIQUE KEYS))""",
    """CREATE TABLE assignment(id INTEGER PRIMARY KEY, member_id INTEGER NOT NULL,
                               team_id INTEGER NOT NULL, note TEXT, private_note TEXT)""",
    """ALTER TABLE team ADD CONSTRAINT team_leader_fk FOREIGN KEY (leader_id)
       REFERENCES member (id) DEFERRABLE INITIALLY DEFERRED""",
    """ALTER TABLE member ADD CONSTRAINT member_team_fk FOREIGN KEY (tenant,team_code)
       REFERENCES team (tenant,external_code) DEFERRABLE INITIALLY DEFERRED""",
    """ALTER TABLE assignment ADD CONSTRAINT assignment_member_fk FOREIGN KEY (member_id)
       REFERENCES member (id)""",
    """ALTER TABLE assignment ADD CONSTRAINT assignment_team_fk FOREIGN KEY (team_id)
       REFERENCES team (id)""",
    """CREATE PROPERTY GRAPH directory_graph
       VERTEX TABLES (member KEY (id) LABEL member PROPERTIES (display_name AS name, profile),
                      team KEY (id) LABEL team PROPERTIES (title))
       EDGE TABLES (assignment KEY (id) SOURCE KEY (member_id) REFERENCES member (id)
                    DESTINATION KEY (team_id) REFERENCES team (id) LABEL serves
                    PROPERTIES (note, private_note AS restricted_note))""",
)
SECURITY = (
    "CREATE ROLE directory_reader",
    "GRANT SELECT ON member TO directory_reader",
    "GRANT SELECT ON team TO directory_reader",
    "GRANT SELECT (id,member_id,team_id,note) ON assignment TO directory_reader",
    "CREATE ROLE directory_projection",
    "GRANT SELECT (id,display_name,profile,active) ON member TO directory_projection",
    "GRANT SELECT (id,title,tenant) ON team TO directory_projection",
    "GRANT SELECT (id,member_id,team_id,note) ON assignment TO directory_projection",
    "CREATE ROLE directory_missing_policy",
    "GRANT SELECT (id,display_name,profile) ON member TO directory_missing_policy",
    "GRANT SELECT (id,title,tenant) ON team TO directory_missing_policy",
    "GRANT SELECT (id,member_id,team_id,note) ON assignment TO directory_missing_policy",
    "ALTER TABLE member ENABLE ROW LEVEL SECURITY",
    "CREATE POLICY visible_member ON member USING (active)",
    "ALTER TABLE team ENABLE ROW LEVEL SECURITY",
    "CREATE POLICY visible_team ON team USING (tenant=1)",
)
PATTERN = """GRAPH_TABLE(directory_graph MATCH (m IS member)-[e IS serves]->(t IS team)
                         COLUMNS ({columns})) AS path"""
SELECT = "SELECT * FROM " + PATTERN.format(columns=(
    "e.id AS edge_id, m.name AS person_name, m.profile AS person_profile, "
    "t.title AS team_title, e.note AS edge_note")) + " ORDER BY edge_id"
DENIED = "SELECT * FROM " + PATTERN.format(columns="e.restricted_note AS denied")
FOREIGN_KEYS = [("assignment_member_fk", "NO", "NO"), ("assignment_team_fk", "NO", "NO"),
                ("member_team_fk", "YES", "YES"), ("team_leader_fk", "YES", "YES")]


def parsed(rows):
    return [(edge, name, json.loads(profile), team, note)
            for edge, name, profile, team, note in rows]


def oracle():
    with sqlite3.connect(":memory:") as sql:
        sql.executescript("""CREATE TABLE member(id, tenant, team_code, name, active, profile);
                             CREATE TABLE team(id, tenant, external_code, title, lead);
                             CREATE TABLE edge(id, member_id, team_id, note, private_note);""")
        sql.executemany("INSERT INTO team VALUES (?,?,?,?,?)", TEAMS)
        sql.executemany("INSERT INTO edge VALUES (?,?,?,?,?)", EDGES)
        sql.executemany("INSERT INTO member VALUES (?,?,?,?,?,?)",
                        [(key, tenant, code, name, active, json.dumps({"code": code, "active": active, "name": name, "attrs": json.loads(ATTRIBUTES)}))
                         for key, tenant, code, name, active in MEMBERS])
        query = """SELECT e.id,m.name,m.profile,t.title,e.note FROM edge e
                   JOIN member m ON m.id=e.member_id JOIN team t ON t.id=e.team_id"""
        return (parsed(sql.execute(query + " ORDER BY e.id")),
                parsed(sql.execute(query + " WHERE m.active AND t.tenant=1 ORDER BY e.id")))


def seed(db):
    for sql in SCHEMA:
        db.execute(sql)
    # Both sides of the FK cycle exist by commit, not necessarily before
    # every INSERT. The ordinary composite UNIQUE is the FK target.
    db.execute("BEGIN")
    for record in MEMBERS:
        key, tenant, code, name, active = record
        db.execute("""INSERT INTO member VALUES (?,?,?,?,?,
                      JSON_OBJECT(KEY 'code' VALUE CAST(? AS TEXT),
                                  KEY 'active' VALUE CAST(? AS BOOLEAN),
                                  KEY 'name' VALUE CAST(? AS TEXT),
                                  KEY 'attrs' VALUE CAST(? AS TEXT) FORMAT JSON))""",
                   (key, tenant, code, name, active, code, active, name, ATTRIBUTES))
    db.executemany("INSERT INTO team VALUES (?,?,?,?,?)", TEAMS)
    db.executemany("INSERT INTO assignment VALUES (?,?,?,?,?)", EDGES)
    db.execute("COMMIT")
    for sql in SECURITY:
        db.execute(sql)


def observe(db, expected, writable=False):
    owner, restricted = expected
    assert parsed(db.execute(SELECT)) == owner
    serialized = db.execute("SELECT profile, JSON_SERIALIZE(profile RETURNING BLOB) FROM member ORDER BY id")
    assert len(serialized) == len(MEMBERS)
    assert all(binary == text.encode("utf-8") for text, binary in serialized)
    assert db.execute("""SELECT constraint_name,is_deferrable,initially_deferred
                         FROM information_schema.table_constraints
                         WHERE constraint_name IN ('assignment_member_fk','assignment_team_fk',
                                                   'member_team_fk','team_leader_fk')
                         ORDER BY constraint_name""") == FOREIGN_KEYS
    for role in ("directory_reader", "directory_projection"):
        db.execute(f"SET SESSION AUTHORIZATION {role}")
        try:
            assert parsed(db.execute(SELECT)) == restricted
            error(db, DENIED, "42501")
        finally:
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("SET SESSION AUTHORIZATION directory_missing_policy")
    try:
        error(db, SELECT, "42501")
    finally:
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
    assert parsed(db.execute(SELECT)) == owner
    if writable:
        error(db, "INSERT INTO team VALUES (25,1,'B','Duplicate',NULL)", "23505")
        error(db, "INSERT INTO assignment VALUES (110,999,20,'Orphan',NULL)", "23503")
        error(db, """INSERT INTO member VALUES (50,3,'absent','Orphan',TRUE,'{"code":"x"}')""",
              "23503")
        error(db, "ALTER TABLE member DROP COLUMN display_name CASCADE", "2BP01")
        db.integrity_check()


def main(cli):
    expected = oracle()
    with TemporaryDirectory(prefix="dsadb-fk-restore-") as directory:
        work = Path(directory)
        original, sql = work / "original", work / "restore.sql"
        with dsadb.connect(live=str(original)) as db:
            seed(db)
            observe(db, expected, writable=True)
        execute(cli, "--database", original, "--dump-to", sql)
        dump = sql.read_bytes()
        assert dump == execute(cli, "--database", original, "--dump").stdout
        assert dump.count(b"CREATE PROPERTY GRAPH") == 1
        assert b"PROPERTIES" in dump and b"team_code_u" in dump

        # No successful prefix from the import should be installed when
        # the final statement fails for a reason unrelated to parsing.
        live = work / "atomic"
        with dsadb.connect(live=str(live)) as db:
            db.execute("CREATE TABLE unrelated(n INTEGER PRIMARY KEY)")
            db.execute("INSERT INTO unrelated VALUES(42)")
        for suffix, message, marker in (
            (b"SELECT 1 / 0;", b"division by zero", None),
            (b"INSERT INTO assignment VALUES (110,999,20,'orphan',NULL);", b"foreign key", None),
            (b"INSERT INTO member VALUES (70,70,'absent','Orphan',FALSE,'{}'); SELECT 66049;",
             b"foreign key", b"66049"),
        ):
            broken = work / "broken.sql"
            broken.write_bytes(dump + b"\n" + suffix + b"\n")
            failed = replay(cli, live, broken, fail=True)
            assert message in failed.stderr.lower(), failed.stderr
            if marker:
                # The invalid deferred row survives the INSERT; the
                # later SELECT runs before final COMMIT rejects it.
                assert marker in failed.stdout, failed
            with dsadb.connect(live=str(live)) as db:
                assert db.execute("SELECT n FROM unrelated") == [(42,)]
                assert not db.execute("""SELECT table_name FROM information_schema.tables
                                         WHERE table_name IN ('assignment','member','team')""")
                error(db, SELECT, "42704")
        replay(cli, live, sql)

        manual, snapshot = work / "manual", work / "manual.snap"
        execute(cli, "--database", manual, data=b"BEGIN;\n" + dump + b"COMMIT;\n")
        for path in (live, manual):
            with dsadb.connect(live=str(path)) as db:
                observe(db, expected, writable=True)
                if path == manual:
                    db.save_indexed(str(snapshot))
        for mode in ("load", "snapshot"):
            with dsadb.connect(**{mode: str(snapshot)}) as db:
                observe(db, expected)
        assert execute(cli, "--paged", "--load", snapshot, "--dump").stdout == dump
        execute(cli, "--database", manual, "--vacuum-indexed")
        with dsadb.connect(live=str(manual), reader=True) as db:
            observe(db, expected)
        assert execute(cli, "--paged", "--database", manual, "--dump").stdout == dump
    print("Atomic FK restore: cyclic and ordinary UNIQUE targets, SQLite graph property and JSON "
          "oracle, three aborts/retry, and five reopens")


if __name__ == "__main__":
    main(sys.argv[1])
