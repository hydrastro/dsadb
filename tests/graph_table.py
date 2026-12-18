"""Directed one-hop GRAPH_TABLE against SQLite joins and role/catalog invariants."""
from pathlib import Path
import random
import sqlite3
import tempfile

import dsadb


def quote(name):
    return '"' + name.replace('"', '""') + '"'


def definition(db, name="g", etable="connections", *, people="people", cities="cities",
               pkey="id", ckey="id", ekey="id", src="src", dst="dst",
               person_label="person", city_label="city", edge_label="lives"):
    q = quote
    db.execute(f"""CREATE PROPERTY GRAPH {q(name)}
        VERTEX TABLES ({q(people)} KEY ({q(pkey)}) LABEL {q(person_label)},
                       {q(cities)} KEY ({q(ckey)}) LABEL {q(city_label)})
        EDGE TABLES ({q(etable)} KEY ({q(ekey)}) SOURCE KEY ({q(src)}) REFERENCES {q(people)} ({q(pkey)})
          DESTINATION KEY ({q(dst)}) REFERENCES {q(cities)} ({q(ckey)}) LABEL {q(edge_label)})""")


def table(name="g", person="person", city="city", kind="lives", *,
          pkey="id", ekey="id", ckey="id", columns=None):
    if columns is None:
        columns = f"a.{quote(pkey)} AS source, e.{quote(ekey)} AS edge, b.{quote(ckey)} AS dest"
    return (f"GRAPH_TABLE({quote(name)} MATCH (a IS {quote(person)})-[e IS {quote(kind)}]"
            f"->(b IS {quote(city)}) COLUMNS ({columns}))")


def select(**kwargs):
    return "SELECT * FROM " + table(**kwargs) + " AS m ORDER BY source,edge,dest"


SQL = select()
ORACLE = ("SELECT p.id,e.id,c.id FROM people p JOIN connections e ON p.id=e.src "
          "JOIN cities c ON e.dst=c.id ORDER BY p.id,e.id,c.id")
DDL = ("CREATE TABLE people(id INTEGER PRIMARY KEY)", "CREATE TABLE cities(id INTEGER PRIMARY KEY)",
       "CREATE TABLE connections(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")


def fixture(db, people, cities, edges):
    for sql in DDL:
        db.execute(sql)
    db.executemany("INSERT INTO people VALUES(?)", [(i,) for i in people])
    db.executemany("INSERT INTO cities VALUES(?)", [(i,) for i in cities])
    db.executemany("INSERT INTO connections VALUES(?,?,?)", edges)


def failure(db, sql, state):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        assert e.sqlstate == state, (sql, state, e.sqlstate, e)
    else:
        raise AssertionError((sql, state))


def differential():
    rng = random.Random(38612)
    cases = 0
    for _ in range(24):
        people = rng.sample(range(-6, 8), 6)
        cities = rng.sample(range(-6, 8), 6)
        edges = [(i, rng.choice(people + [40, None]), rng.choice(cities + [40, None]))
                 for i in rng.sample(range(-30, 30), 29)]
        with dsadb.connect() as db, sqlite3.connect(":memory:") as ref:
            fixture(db, people, cities, edges)
            fixture(ref, people, cities, edges)
            definition(db)
            want = ref.execute(ORACLE).fetchall()
            assert db.execute(SQL) == want
            assert db.execute("SELECT COUNT(*) FROM " + table()) == [(len(want),)]
            assert db.execute("WITH t AS (" + SQL + ") SELECT * FROM t ORDER BY 1,2,3") == want
            rhs = "SELECT m.source,m.edge,m.dest FROM people p JOIN " + table()
            rhs += " AS m ON m.source=p.id ORDER BY 1,2,3"
            assert db.execute(rhs) == want
            projection = "SELECT * FROM " + table()
            assert db.execute(projection + " UNION ALL " + projection + " ORDER BY 1,2,3") == sorted(want + want)
            cases += 5
            # The graph and ordinary joins see exactly the same savepoint.
            db.execute("BEGIN")
            for conn in (db, ref):
                conn.execute("SAVEPOINT edit")
                conn.execute("DELETE FROM connections WHERE id<0")
                conn.execute("INSERT INTO connections VALUES (74,?,?)", (people[0], cities[0]))
            assert db.execute(SQL) == ref.execute(ORACLE).fetchall()
            for conn in (db, ref):
                conn.execute("ROLLBACK TO edit")
                conn.execute("RELEASE edit")
            assert db.execute(SQL) == want
            db.execute("ROLLBACK")
            cases += 2
    return cases


def cached_and_policy():
    with dsadb.connect() as db:
        fixture(db, (1,2,3), (1,2,3), [(10,1,1),(11,1,2),(12,2,2),(13,3,1)])
        definition(db)
        owner = [(1,10,1),(1,11,2),(2,12,2),(3,13,1)]
        assert db.execute(SQL) == owner
        db.execute("CREATE ROLE reader")
        for sql in ("GRANT SELECT ON people TO reader", "GRANT SELECT ON cities TO reader",
                    "GRANT SELECT ON connections TO reader",
                    "ALTER TABLE people ENABLE ROW LEVEL SECURITY", "ALTER TABLE cities ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE connections ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY people_public ON people USING (id<>3)",
                    "CREATE POLICY cities_public ON cities USING (id<>2)",
                    "CREATE POLICY edges_public ON connections USING (id<>11)"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION reader")
        assert db.execute(SQL) == [(1,10,1)]  # overlap IDs still use the right table
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("DROP POLICY cities_public ON cities")
        db.execute("CREATE POLICY cities_public ON cities USING (id=2)")
        db.execute("SET SESSION AUTHORIZATION reader")
        assert db.execute(SQL) == [(2,12,2)]  # separately exercise edge and source policies
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        for name in ("connections", "cities", "people"):
            db.execute("REVOKE SELECT ON " + name + " FROM reader")
            db.execute("SET SESSION AUTHORIZATION reader")
            failure(db, SQL, "42501")
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute("GRANT SELECT ON " + name + " TO reader")
        db.execute("CREATE TABLE connections_new(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")
        db.execute("INSERT INTO connections_new VALUES (77,1,2)")
        db.execute("BEGIN")
        db.execute("DROP PROPERTY GRAPH g")
        failure(db, SQL, "42704")
        definition(db, etable="connections_new")
        assert db.execute(SQL) == [(1,77,2)]
        db.execute("ROLLBACK")
        assert db.execute(SQL) == owner  # the old graph comes back; its tables never left
        assert db.execute("SELECT * FROM " + table() + " m(x,y,z) ORDER BY 1,2,3") == owner
        failure(db, select(person="city"), "42704")
        failure(db, "SELECT * FROM " + table(columns="a.secret AS whatever"), "42703")
        failure(db, "SELECT * FROM " + table(columns="a.id AS same, b.id AS same"), "42701")
        # Without an arrow, only person -> city fits the labels: the same rows.
        assert db.execute(SQL.replace("]->", "]-")) == db.execute(SQL)
        failure(db, SQL.replace("b IS", "a IS"), "42712")
        failure(db, SQL.replace('IS "person"', ""), "42601")


def identifiers_and_reopen():
    with tempfile.TemporaryDirectory() as work:
        live = str(Path(work) / "live")
        snap = str(Path(work) / "saved.snap")
        g, p, c, e = ('Graph"; --', 'People "quoted"', 'Cities\\West', 'Edge"; --')
        pi, ci, ei, a, b = ('from', 'Key "id"', 'ID"', 'start"', 'to')
        pq, cq, eq, pki, cki, eki, src, dst = map(quote, (p,c,e,pi,ci,ei,a,b))
        sql = select(name=g, person="P Name", city="C Name", kind="E Name", pkey=pi, ekey=ei, ckey=ci)
        with dsadb.connect(live=live) as db:
            db.execute(f"CREATE TABLE {pq} ({pki} INTEGER PRIMARY KEY)")
            db.execute(f"CREATE TABLE {cq} ({cki} INTEGER PRIMARY KEY)")
            db.execute(f"CREATE TABLE {eq} ({eki} INTEGER PRIMARY KEY,{src} INTEGER,{dst} INTEGER)")
            db.execute(f"INSERT INTO {pq} VALUES(1),(2)")
            db.execute(f"INSERT INTO {cq} VALUES(1),(3)")
            db.execute(f"INSERT INTO {eq} VALUES(-10,1,1),(-9,2,3),(-8,1,2)")
            definition(db,g,e,people=p,cities=c,pkey=pi,ckey=ci,ekey=ei,src=a,dst=b,
                       person_label="P Name",city_label="C Name",edge_label="E Name")
            assert db.execute(sql) == [(1,-10,1),(2,-9,3)]
            db.execute("CREATE SCHEMA shadow")
            db.execute(f"CREATE TABLE shadow.{eq} ({eki} INTEGER PRIMARY KEY,{src} INTEGER,{dst} INTEGER)")
            db.execute(f"INSERT INTO shadow.{eq} VALUES (90,1,1)")
            db.execute("SET SCHEMA shadow")
            assert db.execute(sql) == [(1,-10,1),(2,-9,3)]
            db.execute("SET SCHEMA public")
            db.save(snap)
        for kwargs in ({"live":live}, {"load":snap}, {"snapshot":snap}):
            with dsadb.connect(**kwargs) as db:
                assert db.execute(sql) == [(1,-10,1),(2,-9,3)], kwargs
                db.integrity_check()


if __name__ == "__main__":
    n = differential()
    cached_and_policy()
    identifiers_and_reopen()
    print(f"graph table: {n} SQLite comparisons; cached mapping, caller grants/RLS and reopen passed")
