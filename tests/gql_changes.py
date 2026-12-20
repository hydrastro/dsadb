#!/usr/bin/env python3
"""GQL's data-changing statements (gql.c) against a model of the graph.

Each seed builds a graph of people and cities (people know people, live
in cities) and runs random statements: INSERT of new vertices and edges
alone, MATCH ... INSERT of edges between bound vertices (with values
read from them), MATCH ... SET and REMOVE of properties, values reading
other variables included, and MATCH ... DELETE of edges, DETACH DELETE
and NODETACH DELETE of vertices, with literals and ? parameters, and
statements of several such clauses, after one MATCH or none. The model
applies GQL's meaning to its own tables: the MATCH's bindings are found
first, then each change applies to them all in the statement's order;
a statement that fails (a duplicate key, a vertex NODETACH would leave
with edges, two bindings setting one property two ways, a value reading
what an earlier clause changed) changes nothing. After every
statement each table must equal the model's, and the errors their
SQLSTATEs. Then a role without UPDATE meets 42501 and a row policy hides
rows from MATCH ... SET as it hides them from SQL.

    python3 tests/gql_changes.py MODULE [SEEDS] [FIRST]
"""
import importlib.util
import random
import sys

GRAPH = """CREATE PROPERTY GRAPH world
  VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name, age),
                 city KEY (id) LABEL city PROPERTIES (name))
  EDGE TABLES (knows KEY (id) SOURCE KEY (a) REFERENCES person (id)
                     DESTINATION KEY (b) REFERENCES person (id) LABEL knows PROPERTIES (since),
               lives KEY (id) SOURCE KEY (who) REFERENCES person (id)
                     DESTINATION KEY (place) REFERENCES city (id) LABEL lives)"""


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, got, want, what):
        self.count += 1
        if got != want:
            raise AssertionError("%s: got %r, want %r" % (what, got, want))


class Model:
    def __init__(self):
        self.person = {}       # id -> [name, age]
        self.city = {}         # id -> [name]
        self.knows = {}        # id -> [a, b, since]
        self.lives = {}        # id -> [who, place]

    def copy(self):
        m = Model()
        m.person = {k: list(v) for k, v in self.person.items()}
        m.city = {k: list(v) for k, v in self.city.items()}
        m.knows = {k: list(v) for k, v in self.knows.items()}
        m.lives = {k: list(v) for k, v in self.lives.items()}
        return m


class Fail(Exception):
    def __init__(self, state):
        Exception.__init__(self, state)
        self.state = state


def lit(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        return "'" + v.replace("'", "''") + "'"
    return str(v)


NAMES = ["ann", "bob", "cy", "dee", "eve", "fay", "gus"]


class Run:
    def __init__(self, dsadb, rng, checks):
        self.db = dsadb.connect()
        self.rng, self.checks = rng, checks
        self.m = Model()
        self.next_id = 1000
        for sql in ("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)",
                    "CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)",
                    "CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, since INTEGER)",
                    "CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER)", GRAPH):
            self.db.execute(sql)

    def fresh(self):
        self.next_id += self.rng.randint(1, 3)
        return self.next_id

    def some_id(self, table):
        ids = sorted(table)
        # Sometimes an id that is taken, for the duplicate-key path.
        if ids and self.rng.random() < 0.15:
            return self.rng.choice(ids)
        return self.fresh()

    # ---- statements: (gql, params, apply(model) or raise Fail) ----

    def insert_person(self):
        pid, name, age = self.some_id(self.m.person), self.rng.choice(NAMES), self.rng.randint(1, 90)
        use_param = self.rng.random() < 0.5
        text = "INSERT (:person {id: %d, name: %s, age: %s})" % (pid, "?" if use_param else lit(name),
                                                                 "?" if use_param else lit(age))
        params = (name, age) if use_param else ()

        def apply(m):
            if pid in m.person:
                raise Fail("23505")
            m.person[pid] = [name, age]
        return text, params, apply

    def insert_pair(self):
        """Two new people and an edge between them, either way round."""
        a, b, e = self.fresh(), self.fresh(), self.some_id(self.m.knows)
        na, nb, since = self.rng.choice(NAMES), self.rng.choice(NAMES), self.rng.randint(1990, 2025)
        if self.rng.random() < 0.5:
            text = ("INSERT (x:person {id: %d, name: %s})-[:knows {id: %d, since: %d}]->"
                    "(y:person {id: %d, name: %s})" % (a, lit(na), e, since, b, lit(nb)))
            source, target = a, b
        else:
            text = ("INSERT (x:person {id: %d, name: %s})<-[:knows {id: %d, since: %d}]-"
                    "(y:person {id: %d, name: %s})" % (a, lit(na), e, since, b, lit(nb)))
            source, target = b, a

        def apply(m):
            if e in m.knows:
                raise Fail("23505")
            m.person[a] = [na, None]
            m.person[b] = [nb, None]
            m.knows[e] = [source, target, since]
        return text, (), apply

    def insert_city(self):
        cid, name = self.some_id(self.m.city), self.rng.choice(["rome", "oslo", "lima", "kyiv"])
        text = "INSERT (:city {id: %d, name: %s})" % (cid, lit(name))

        def apply(m):
            if cid in m.city:
                raise Fail("23505")
            m.city[cid] = [name]
        return text, (), apply

    def match_insert(self):
        """MATCH two people by name, then INSERT an edge per binding, its
        since read from the first one's age."""
        na, nb = self.rng.choice(NAMES), self.rng.choice(NAMES)
        base = self.fresh()
        self.next_id += 1000
        text = ("MATCH (a:person {name: ?}), (b:person {name: %s}) "
                "INSERT (a)-[:knows {id: a.id * 7 + b.id * 13 + %d, since: a.age}]->(b)" % (lit(nb), base))

        def apply(m):
            rows = [(x, y) for x in sorted(m.person) for y in sorted(m.person)
                    if m.person[x][0] == na and m.person[y][0] == nb]
            for x, y in rows:
                kid = x * 7 + y * 13 + base
                if kid in m.knows:
                    raise Fail("23505")
                m.knows[kid] = [x, y, m.person[x][1]]
        return text, (na,), apply

    def lives_in(self):
        name, city = self.rng.choice(NAMES), self.rng.choice(["rome", "oslo", "lima", "kyiv"])
        base = self.fresh()
        self.next_id += 1000
        text = ("MATCH (p:person {name: %s}), (c:city {name: %s}) "
                "INSERT (p)-[:lives {id: p.id * 7 + c.id * 13 + %d}]->(c)" % (lit(name), lit(city), base))

        def apply(m):
            for p in sorted(m.person):
                for c in sorted(m.city):
                    if m.person[p][0] == name and m.city[c][0] == city:
                        lid = p * 7 + c * 13 + base
                        if lid in m.lives:
                            raise Fail("23505")
                        m.lives[lid] = [p, c]
        return text, (), apply

    def set_age(self):
        low, delta = self.rng.randint(0, 80), self.rng.randint(-5, 5)
        text = "MATCH (p:person) WHERE p.age > ? SET p.age = p.age + %d" % delta

        def apply(m):
            for p in m.person.values():
                if p[1] is not None and p[1] > low:
                    p[1] = p[1] + delta
        return text, (low,), apply

    def set_name(self):
        old, new = self.rng.choice(NAMES), self.rng.choice(NAMES)
        age = self.rng.choice([None, self.rng.randint(1, 90)])
        text = "MATCH (p:person {name: %s}) SET p.name = ?, p.age = ?" % lit(old)

        def apply(m):
            for p in m.person.values():
                if p[0] == old:
                    p[0], p[1] = new, age
        return text, (new, age), apply

    def set_from_friend(self):
        """Each person takes the age of whom they know: two such people
        with different ages make it ambiguous (21000)."""
        text = "MATCH (a:person)-[:knows]->(b:person) WHERE b.age IS NOT NULL SET a.age = b.age"

        def apply(m):
            values = {}
            for k in m.knows.values():
                if k[0] in m.person and k[1] in m.person and m.person[k[1]][1] is not None:
                    values.setdefault(k[0], set()).add(m.person[k[1]][1])
            if any(len(v) > 1 for v in values.values()):
                raise Fail("21000")
            for a, v in values.items():
                m.person[a][1] = v.pop()
        return text, (), apply

    def remove_age(self):
        name = self.rng.choice(NAMES)
        text = "MATCH (p:person {name: %s}) REMOVE p.age" % lit(name)

        def apply(m):
            for p in m.person.values():
                if p[0] == name:
                    p[1] = None
        return text, (), apply

    def set_since(self):
        year = self.rng.randint(1990, 2025)
        text = "MATCH (a)-[e:knows]->(b) WHERE a.name = %s SET e.since = %d" % (lit(self.rng.choice(NAMES)), year)
        name = text.split("a.name = ")[1].split(" SET")[0].strip("'")

        def apply(m):
            for k in m.knows.values():
                if k[0] in m.person and k[1] in m.person and m.person[k[0]][0] == name:
                    k[2] = year
        return text, (), apply

    def delete_edges(self):
        year = self.rng.randint(1990, 2025)
        text = "MATCH (a)-[e:knows]->(b) WHERE e.since < ? DELETE e"

        def apply(m):
            for kid in [k for k, v in m.knows.items()
                        if v[0] in m.person and v[1] in m.person and v[2] is not None and v[2] < year]:
                del m.knows[kid]
        return text, (year,), apply

    def delete_people(self, detach):
        name = self.rng.choice(NAMES)
        text = "MATCH (p:person {name: ?}) %sDELETE p" % ("DETACH " if detach else self.rng.choice(["", "NODETACH "]))

        def apply(m):
            gone = {p for p, v in m.person.items() if v[0] == name}
            touching = [k for k, v in m.knows.items() if v[0] in gone or v[1] in gone]
            living = [k for k, v in m.lives.items() if v[0] in gone]
            if not detach and (touching or living):
                raise Fail("G1001")
            for k in touching:
                del m.knows[k]
            for k in living:
                del m.lives[k]
            for p in gone:
                del m.person[p]
        return text, (name,), apply

    def several(self):
        """One MATCH (or none), then several clauses, each applied to all
        the bindings in the statement's order."""
        rng = self.rng
        name, age, year = rng.choice(NAMES), rng.randint(1, 90), rng.randint(1990, 2025)
        kind = rng.randrange(6)
        if kind == 0:
            text = ("MATCH (a:person {name: %s})-[e:knows]->(b:person) "
                    "SET a.age = %d REMOVE b.age SET e.since = %d" % (lit(name), age, year))

            def apply(m):
                rows = [(k, v[0], v[1]) for k, v in sorted(m.knows.items())
                        if v[0] in m.person and v[1] in m.person and m.person[v[0]][0] == name]
                for _, a, _ in rows:
                    m.person[a][1] = age
                for _, _, b in rows:
                    m.person[b][1] = None
                for k, _, _ in rows:
                    m.knows[k][2] = year
            return text, (), apply
        if kind == 1:
            detach = rng.random() < 0.5
            text = "MATCH (p:person {name: ?}) SET p.age = %d %sDELETE p" % (age, "DETACH " if detach else "")

            def apply(m):
                gone = {p for p, v in m.person.items() if v[0] == name}
                for p in gone:
                    m.person[p][1] = age
                touching = [k for k, v in m.knows.items() if v[0] in gone or v[1] in gone]
                living = [k for k, v in m.lives.items() if v[0] in gone]
                if not detach and (touching or living):
                    raise Fail("G1001")
                for k in touching:
                    del m.knows[k]
                for k in living:
                    del m.lives[k]
                for p in gone:
                    del m.person[p]
            return text, (name,), apply
        if kind == 2:
            text = ("MATCH (a:person {name: %s})-[e:knows]->(b:person) WHERE e.since < %d "
                    "DELETE e SET b.age = %d" % (lit(name), year, age))

            def apply(m):
                rows = [(k, v[1]) for k, v in sorted(m.knows.items())
                        if v[0] in m.person and v[1] in m.person and m.person[v[0]][0] == name
                        and v[2] is not None and v[2] < year]
                for k, _ in rows:
                    del m.knows[k]
                for _, b in rows:
                    m.person[b][1] = age
            return text, (), apply
        if kind == 3:
            x, y, e = self.some_id(self.m.person), self.fresh(), self.some_id(self.m.knows)
            nx, ny = rng.choice(NAMES), rng.choice(NAMES)
            text = ("INSERT (x:person {id: %d, name: %s}) INSERT (y:person {id: %d, name: %s}), "
                    "(x)-[:knows {id: %d, since: %d}]->(y)" % (x, lit(nx), y, lit(ny), e, year))

            def apply(m):
                if x in m.person or e in m.knows:
                    raise Fail("23505")
                m.person[x] = [nx, None]
                m.person[y] = [ny, None]
                m.knows[e] = [x, y, year]
            return text, (), apply
        if kind == 4:
            city = rng.choice(["rome", "oslo", "lima", "kyiv"])
            base = self.fresh()
            self.next_id += 1000
            text = ("MATCH (p:person {name: %s}), (c:city {name: %s}) SET p.age = %d "
                    "INSERT (p)-[:lives {id: p.id * 7 + c.id * 13 + %d}]->(c)" % (lit(name), lit(city), age, base))

            def apply(m):
                rows = [(p, c) for p in sorted(m.person) for c in sorted(m.city)
                        if m.person[p][0] == name and m.city[c][0] == city]
                for p, _ in rows:
                    m.person[p][1] = age
                for p, c in rows:
                    lid = p * 7 + c * 13 + base
                    if lid in m.lives:
                        raise Fail("23505")
                    m.lives[lid] = [p, c]
            return text, (), apply
        # A value reading what an earlier clause changed is refused.
        text = "MATCH (p:person {name: %s}) REMOVE p.age SET p.name = p.age" % lit(name)

        def apply(m):
            raise Fail("0A000")
        return text, (), apply

    def step(self):
        rng = self.rng
        maker = rng.choice([self.insert_person, self.insert_person, self.insert_pair, self.insert_city,
                            self.match_insert, self.lives_in, self.set_age, self.set_name, self.set_from_friend,
                            self.remove_age, self.set_since, self.delete_edges, self.several, self.several,
                            lambda: self.delete_people(True), lambda: self.delete_people(False)])
        text, params, apply = maker()
        trial = self.m.copy()
        try:
            apply(trial)
            want = None
        except Fail as f:
            want = f.state
            trial = self.m
        try:
            self.db.execute(text, params) if params else self.db.execute(text)
            got = None
        except Exception as exc:
            got = getattr(exc, "sqlstate", str(exc))
        self.checks.eq(got, want, text)
        self.m = trial
        self.compare(text)

    def compare(self, text):
        db, m = self.db, self.m
        self.checks.eq(db.execute("SELECT id, name, age FROM person ORDER BY id"),
                       [(k,) + tuple(v) for k, v in sorted(m.person.items())], "person after " + text)
        self.checks.eq(db.execute("SELECT id, name FROM city ORDER BY id"),
                       [(k,) + tuple(v) for k, v in sorted(m.city.items())], "city after " + text)
        self.checks.eq(db.execute("SELECT id, a, b, since FROM knows ORDER BY id"),
                       [(k,) + tuple(v) for k, v in sorted(m.knows.items())], "knows after " + text)
        self.checks.eq(db.execute("SELECT id, who, place FROM lives ORDER BY id"),
                       [(k,) + tuple(v) for k, v in sorted(m.lives.items())], "lives after " + text)


def rules(dsadb, checks):
    """Errors, privileges and row policies."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)",
                "CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)",
                "CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, since INTEGER)",
                "CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER)", GRAPH,
                "INSERT INTO person VALUES (1, 'ann', 30), (2, 'bob', 40)"):
        db.execute(sql)
    for sql, state in (("MATCH (p:person) SET p.id = 5", "0A000"),
                       ("MATCH (p:person) SET q.age = 5", "42601"),
                       ("MATCH (p:person) SET p.height = 5", "42703"),
                       ("MATCH (p:person) SET p:city", "42601"),
                       ("INSERT (:planet {id: 1})", "42704"),
                       ("INSERT (a:person {id: 7})-[:knows {id: 1}]-(b:person {id: 8})", "42601"),
                       ("INSERT (a:person {id: 7})-[:lives {id: 1}]->(b:person {id: 8})", "42601"),
                       ("INSERT (a:person {name: 'x'})-[:knows {id: 1}]->(b:person {id: 8})", "42601"),
                       ("MATCH (p:person) DELETE p RETURN p", "0A000"),
                       ("MATCH (p:person) DELETE p SET p.age = 1", "0A000"),
                       ("MATCH (p:person) SET p.age = 1 SET p.name = p.age", "0A000"),
                       ("MATCH (p:person) SET p.age = 1 NEXT MATCH (q:person) RETURN q", "42601"),
                       ("MATCH (p:person {name: 'ann'}) SET p.age = 99 SET p.age = (SELECT 1 / 0)", "22012"),
                       ("MATCH (a:person), (b:person) INSERT (a)-[e:knows]->(b)", None),
                       ("MATCH (p:person {name: 'ann'}) SET p.age = (SELECT 1 / 0)", "22012")):
        got = failure(db, sql)
        checks.eq(got, state, sql)
    checks.eq(db.execute("SELECT * FROM person ORDER BY id"), [(1, "ann", 30), (2, "bob", 40)], "nothing changed")
    # Edges without a key take generated ones, one per binding.
    checks.eq(db.execute("SELECT a, b FROM knows ORDER BY a, b"), [(1, 1), (1, 2), (2, 1), (2, 2)], "generated keys")
    # Privileges and row policies are SQL's.
    db.execute("CREATE USER reader")
    db.execute("CREATE USER writer")
    for table in ("person", "city", "knows", "lives"):
        db.execute("GRANT SELECT ON %s TO reader" % table)
        db.execute("GRANT SELECT ON %s TO writer" % table)
    db.execute("GRANT UPDATE ON person TO writer")
    db.execute("ALTER TABLE person ENABLE ROW LEVEL SECURITY")
    db.execute("CREATE POLICY everyone ON person FOR SELECT USING (TRUE)")
    db.execute("CREATE POLICY young ON person FOR UPDATE USING (age < 35)")
    db.execute("SET SESSION AUTHORIZATION reader")
    checks.eq(failure(db, "MATCH (p:person {name: 'ann'}) SET p.age = 1"), "42501", "no UPDATE privilege")
    db.execute("SET SESSION AUTHORIZATION writer")
    db.execute("MATCH (p:person) SET p.name = 'seen'")
    db.execute("SET SESSION AUTHORIZATION dsadb")
    checks.eq(db.execute("SELECT name FROM person ORDER BY id"), [("seen",), ("bob",)], "a row policy keeps bob")
    db.close()


def returned(dsadb, checks):
    """A RETURN after a change reads the element it changed: SET and REMOVE
    of the one element a MATCH binds (the rows of a MERGE's delta table),
    or the INSERT of one vertex; other shapes are refused."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)",
                "CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)",
                "CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, since INTEGER)",
                "CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER)", GRAPH,
                "INSERT INTO person VALUES (1, 'ann', 30), (2, 'bob', 40), (3, 'cy', 50)",
                "INSERT INTO knows VALUES (10, 1, 2, 2000)"):
        db.execute(sql)
    checks.eq(db.execute("MATCH (p:person {name: 'ann'}) SET p.age = 31 RETURN p.name, p.age"), [("ann", 31)],
              "SET then RETURN")
    checks.eq(db.execute("MATCH (p:person) WHERE p.age > ? SET p.age = p.age + ? RETURN p.id, p.age ORDER BY p.id",
                         (35, 1)), [(2, 41), (3, 51)], "values reading the element, ? in order")
    checks.eq(db.execute("INSERT (n:person {id: 7, name: 'dee', age: ?}) RETURN n, n.name, n.age", (20,)),
              [(7, "dee", 20)], "INSERT then RETURN")
    checks.eq(db.execute("MATCH (p:person {id: 7}) REMOVE p.age RETURN p.age"), [(None,)], "REMOVE then RETURN")
    checks.eq(db.execute("MATCH (p:person) SET p.age = 0 RETURN count(*) AS n"), [(4,)], "an aggregate of them")
    checks.eq(db.execute("SELECT id, age FROM person ORDER BY id"), [(1, 0), (2, 0), (3, 0), (7, 0)], "changed")
    checks.eq(failure(db, "MATCH (p:person {id: 1}) SET p.age = (SELECT 1 / 0) RETURN p.age"), "22012",
              "a failing change")
    for sql, state in (("MATCH (a:person)-[:knows]->(b) SET a.age = 1 RETURN a.name", "0A000"),
                       ("MATCH (p:person {id: 1}) DELETE p RETURN p.name", "0A000"),
                       ("MATCH (p:person {id: 1}) SET p.age = 1 SET p.name = 'x' RETURN p.name", "0A000"),
                       ("MATCH (p:person {id: 1}) SET p.age = 1 RETURN *", "42601"),
                       ("MATCH (p:person {id: 1}) SET p.age = 1 RETURN p.age NEXT MATCH (q) RETURN q", "42601"),
                       ("INSERT (a:person {id: 8})-[:knows {id: 11}]->(b:person {id: 9}) RETURN a", "0A000"),
                       ("MATCH (p:person {id: 1}) SET p.id = 5 RETURN p", "0A000")):
        checks.eq(failure(db, sql), state, sql)
    checks.eq(db.execute("SELECT id, name, age FROM person ORDER BY id"),
              [(1, "ann", 0), (2, "bob", 0), (3, "cy", 0), (7, "dee", 0)], "nothing changed by the refused")
    db.execute("CREATE USER viewer")
    db.execute("GRANT SELECT ON person TO viewer")
    db.execute("SET SESSION AUTHORIZATION viewer")
    checks.eq(failure(db, "MATCH (p:person {id: 1}) SET p.age = 2 RETURN p.age"), "42501", "no UPDATE privilege")
    db.close()


def failure(db, sql, params=()):
    try:
        db.execute(sql, params) if params else db.execute(sql)
    except Exception as exc:
        return getattr(exc, "sqlstate", str(exc))
    return None


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks)
        try:
            for _ in range(rng.randint(60, 140)):
                run.step()
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    rules(dsadb, checks)
    returned(dsadb, checks)
    print("GQL changes: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
