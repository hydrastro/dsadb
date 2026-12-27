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
SQLSTATEs. Statements ending in a RETURN after their changes (paths,
several clauses, DELETE, DETACH DELETE, INSERT after MATCH, LET, ?
parameters) return the rows the model gives: values as the changes left
them, a deleted element's as the MATCH found it. Then a role without
UPDATE meets 42501 and a row policy hides rows from MATCH ... SET as it
hides them from SQL.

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

    def returning(self):
        """A RETURN after the changes: what it reads is as the changes left
        it, a deleted element as the MATCH found it."""
        rng = self.rng
        name, age, year = rng.choice(NAMES), rng.randint(1, 90), rng.randint(1990, 2025)
        kind = rng.randrange(8)

        def edges_from(m, who):
            return [(k, v[0], v[1]) for k, v in sorted(m.knows.items())
                    if v[0] in m.person and v[1] in m.person and (who is None or m.person[v[0]][0] == who)]

        if kind == 0:
            text = ("MATCH (a:person {name: %s})-[e:knows]->(b:person) SET a.age = %d "
                    "RETURN e, a.age, b.age ORDER BY e" % (lit(name), age))

            def apply(m):
                rows = edges_from(m, name)
                for _, a, _ in rows:
                    m.person[a][1] = age
                return [(k, m.person[a][1], m.person[b][1]) for k, a, b in rows]
            return text, (), apply
        if kind == 1:
            text = ("MATCH (a:person {name: %s})-[e:knows]->(b:person) SET a.age = %d REMOVE b.age "
                    "SET e.since = %d RETURN e, a.age, b.age, e.since ORDER BY e" % (lit(name), age, year))

            def apply(m):
                rows = edges_from(m, name)
                for _, a, _ in rows:
                    m.person[a][1] = age
                for _, _, b in rows:
                    m.person[b][1] = None
                for k, _, _ in rows:
                    m.knows[k][2] = year
                return [(k, m.person[a][1], m.person[b][1], m.knows[k][2]) for k, a, b in rows]
            return text, (), apply
        if kind == 2:
            text = "MATCH (p:person {name: ?}) DETACH DELETE p RETURN p, p.name, p.age ORDER BY p"

            def apply(m):
                gone = sorted(p for p, v in m.person.items() if v[0] == name)
                rows = [(p, m.person[p][0], m.person[p][1]) for p in gone]
                for k in [k for k, v in m.knows.items() if v[0] in gone or v[1] in gone]:
                    del m.knows[k]
                for k in [k for k, v in m.lives.items() if v[0] in gone]:
                    del m.lives[k]
                for p in gone:
                    del m.person[p]
                return rows
            return text, (name,), apply
        if kind == 3:
            text = ("MATCH (a)-[e:knows]->(b) WHERE e.since < %d DELETE e "
                    "RETURN count(*) AS n, min(e.since) AS first" % year)

            def apply(m):
                rows = [k for k, v in m.knows.items()
                        if v[0] in m.person and v[1] in m.person and v[2] is not None and v[2] < year]
                first = min(m.knows[k][2] for k in rows) if rows else None
                for k in rows:
                    del m.knows[k]
                return [(len(rows), first)]
            return text, (), apply
        if kind == 4:
            text = "MATCH (p:person {name: ?}) NODETACH DELETE p RETURN p.name, p.age ORDER BY p"

            def apply(m):
                gone = sorted(p for p, v in m.person.items() if v[0] == name)
                if any(v[0] in gone or v[1] in gone for v in m.knows.values()) or \
                        any(v[0] in gone for v in m.lives.values()):
                    raise Fail("G1001")
                rows = [(m.person[p][0], m.person[p][1]) for p in gone]
                for p in gone:
                    del m.person[p]
                return rows
            return text, (name,), apply
        if kind == 5:
            low, delta, extra = rng.randint(0, 80), rng.randint(-5, 5), rng.randint(0, 9)
            text = "MATCH (p:person) WHERE p.age > ? SET p.age = p.age + ? RETURN p, p.age + ? AS bumped ORDER BY p"

            def apply(m):
                rows = []
                for p in sorted(m.person):
                    if m.person[p][1] is not None and m.person[p][1] > low:
                        m.person[p][1] += delta
                        rows.append((p, m.person[p][1] + extra))
                return rows
            return text, (low, delta, extra), apply
        if kind == 6:
            city = rng.choice(["rome", "oslo", "lima", "kyiv"])
            base = self.fresh()
            self.next_id += 1000
            text = ("MATCH (p:person {name: %s}), (c:city {name: %s}) "
                    "INSERT (p)-[:lives {id: p.id * 7 + c.id * 13 + %d}]->(c) RETURN p, c, p.age ORDER BY p, c"
                    % (lit(name), lit(city), base))

            def apply(m):
                rows = [(p, c) for p in sorted(m.person) for c in sorted(m.city)
                        if m.person[p][0] == name and m.city[c][0] == city]
                for p, c in rows:
                    lid = p * 7 + c * 13 + base
                    if lid in m.lives:
                        raise Fail("23505")
                    m.lives[lid] = [p, c]
                return [(p, c, m.person[p][1]) for p, c in rows]
            return text, (), apply
        text = "MATCH (p:person {name: %s}) LET old = p.age SET p.age = %d RETURN p, old, p.age ORDER BY p" % (
            lit(name), age)

        def apply(m):
            rows = []
            for p in sorted(m.person):
                if m.person[p][0] == name:
                    rows.append((p, m.person[p][1], age))
                    m.person[p][1] = age
            return rows
        return text, (), apply

    def after_next(self):
        """Changes in the part after NEXT, of the elements and with the
        values the part before returned: as the same changes after the
        part before's MATCH."""
        rng = self.rng
        name, other, age, year = rng.choice(NAMES), rng.choice(NAMES), rng.randint(1, 90), rng.randint(1990, 2025)
        kind = rng.randrange(8)
        if kind == 0:
            low, delta = rng.randint(0, 80), rng.randint(-5, 5)
            text = "MATCH (p:person) WHERE p.age > ? RETURN p NEXT SET p.age = p.age + %d" % delta

            def apply(m):
                for p in m.person.values():
                    if p[1] is not None and p[1] > low:
                        p[1] += delta
            return text, (low,), apply
        if kind == 1:
            # Each friend takes the age of whom knows it: two different
            # ones make it ambiguous.
            text = ("MATCH (a:person {name: %s})-[:knows]->(b:person) RETURN b, a.age AS y "
                    "NEXT SET b.age = y" % lit(name))

            def apply(m):
                values = {}
                for a, b, _ in m.knows.values():
                    if a in m.person and b in m.person and m.person[a][0] == name:
                        values.setdefault(b, set()).add(m.person[a][1])
                if any(len(v) > 1 for v in values.values()):
                    raise Fail("21000")
                for b, v in values.items():
                    m.person[b][1] = v.pop()
            return text, (), apply
        if kind == 2:
            text = "MATCH (p:person {name: ?}) RETURN p NEXT DETACH DELETE p"

            def apply(m):
                gone = {p for p, v in m.person.items() if v[0] == name}
                for k in [k for k, v in m.knows.items() if v[0] in gone or v[1] in gone]:
                    del m.knows[k]
                for k in [k for k, v in m.lives.items() if v[0] in gone]:
                    del m.lives[k]
                for p in gone:
                    del m.person[p]
            return text, (name,), apply
        if kind == 3:
            base = self.fresh()
            self.next_id += 1000
            text = ("MATCH (a:person {name: %s}), (b:person {name: %s}) RETURN a, b, a.age AS y "
                    "NEXT INSERT (a)-[:knows {id: a.id * 7 + b.id * 13 + %d, since: y}]->(b)"
                    % (lit(name), lit(other), base))

            def apply(m):
                for x in sorted(m.person):
                    for y in sorted(m.person):
                        if m.person[x][0] == name and m.person[y][0] == other:
                            kid = x * 7 + y * 13 + base
                            if kid in m.knows:
                                raise Fail("23505")
                            m.knows[kid] = [x, y, m.person[x][1]]
            return text, (), apply
        if kind == 4:
            text = ("MATCH (p:person {name: %s}) RETURN p, p.age AS old NEXT SET p.age = %d "
                    "RETURN p, old, p.age ORDER BY p" % (lit(name), age))

            def apply(m):
                rows = []
                for p in sorted(m.person):
                    if m.person[p][0] == name:
                        rows.append((p, m.person[p][1], age))
                        m.person[p][1] = age
                return rows
            return text, (), apply
        if kind == 5:
            text = ("MATCH (a)-[e:knows]->(b) WHERE e.since < %d RETURN e NEXT DELETE e "
                    "RETURN count(*) AS n, min(e.since) AS first" % year)

            def apply(m):
                rows = [k for k, v in m.knows.items()
                        if v[0] in m.person and v[1] in m.person and v[2] is not None and v[2] < year]
                first = min(m.knows[k][2] for k in rows) if rows else None
                for k in rows:
                    del m.knows[k]
                return [(len(rows), first)]
            return text, (), apply
        if kind == 6:
            # Who lives nowhere returns a null city: no change for it.
            city = rng.choice(["rome", "oslo", "lima", "kyiv"])
            text = ("MATCH (p:person {name: %s}) OPTIONAL MATCH (p)-[:lives]->(c:city) RETURN p, c "
                    "NEXT SET c.name = %s, p.age = %d RETURN p, c ORDER BY p, c" % (lit(name), lit(city), age))

            def apply(m):
                rows = []
                for p in sorted(m.person):
                    if m.person[p][0] != name:
                        continue
                    places = sorted(c for w, c in m.lives.values() if w == p and c in m.city)
                    rows += [(p, c) for c in places] or [(p, None)]
                for p, c in rows:
                    m.person[p][1] = age
                    if c is not None:
                        m.city[c][0] = city
                return rows
            return text, (), apply
        base = self.fresh()
        self.next_id += 1000
        text = "MATCH (p:person {name: %s}) RETURN count(*) AS n NEXT INSERT (:city {id: n + %d, name: 'c'})" % (
            lit(name), base)

        def apply(m):
            cid = sum(1 for v in m.person.values() if v[0] == name) + base
            if cid in m.city:
                raise Fail("23505")
            m.city[cid] = ["c"]
        return text, (), apply

    def whole_map(self):
        """SET var = {map}: the map's properties, every other one the
        label declares NULL; then a RETURN reads them as they are."""
        rng = self.rng
        name, new, age, year = rng.choice(NAMES), rng.choice(NAMES), rng.randint(1, 90), rng.randint(1990, 2025)
        kind = rng.randrange(5)
        if kind == 0:
            text = "MATCH (p:person {name: %s}) SET p = {name: ?, age: ?}" % lit(name)

            def apply(m):
                for p in m.person.values():
                    if p[0] == name:
                        p[0], p[1] = new, age
            return text, (new, age), apply
        if kind == 1:
            text = "MATCH (p:person {name: %s}) SET p = {age: p.age + 1}" % lit(name)

            def apply(m):
                for p in m.person.values():
                    if p[0] == name:
                        p[0], p[1] = None, None if p[1] is None else p[1] + 1
            return text, (), apply
        if kind == 2:
            text = "MATCH (p:person {name: %s}) SET p = {} RETURN p, p.name, p.age ORDER BY p" % lit(name)

            def apply(m):
                rows = []
                for p in sorted(m.person):
                    if m.person[p][0] == name:
                        m.person[p] = [None, None]
                        rows.append((p, None, None))
                return rows
            return text, (), apply
        if kind == 3:
            text = "MATCH (a:person {name: %s})-[e:knows]->(b) SET e = {since: %d}, b = {name: a.name}" % (
                lit(name), year)

            def apply(m):
                rows = [(k, v[1]) for k, v in sorted(m.knows.items())
                        if v[0] in m.person and v[1] in m.person and m.person[v[0]][0] == name]
                for k, b in rows:
                    m.knows[k][2] = year
                    m.person[b] = [name, None]
            return text, (), apply
        text = ("MATCH (p:person {name: %s}) RETURN p NEXT SET p = {name: %s} RETURN p, p.name, p.age ORDER BY p"
                % (lit(name), lit(new)))

        def apply(m):
            rows = []
            for p in sorted(m.person):
                if m.person[p][0] == name:
                    m.person[p] = [new, None]
                    rows.append((p, new, None))
            return rows
        return text, (), apply

    def relabel(self):
        """SET and REMOVE of labels: a table is one label, so a SET of
        its own and a REMOVE of another change nothing, and the others
        fail with G2000 when the MATCH binds an element."""
        rng = self.rng
        name, age = rng.choice(NAMES), rng.randint(1, 90)
        kind = rng.randrange(4)
        exists = any(v[0] == name for v in self.m.person.values())
        if kind == 0:
            text = "MATCH (p:person {name: %s}) SET p:person, p IS person, p.age = %d" % (lit(name), age)

            def apply(m):
                for p in m.person.values():
                    if p[0] == name:
                        p[1] = age
            return text, (), apply
        if kind == 1:
            text = "MATCH (p:person {name: %s}) REMOVE p:city, p.age RETURN count(*)" % lit(name)

            def apply(m):
                n = 0
                for p in m.person.values():
                    if p[0] == name:
                        p[1] = None
                        n += 1
                return [(n,)]
            return text, (), apply
        text = ("MATCH (p:person {name: %s}) SET p.age = %d, p:city" % (lit(name), age) if kind == 2 else
                "MATCH (p:person) WHERE p.name = %s REMOVE p:person RETURN p LIMIT 1" % lit(name))

        def apply(m):
            if exists:
                raise Fail("G2000")
            return None if kind == 2 else []
        return text, (), apply

    def step(self):
        rng = self.rng
        maker = rng.choice([self.insert_person, self.insert_person, self.insert_pair, self.insert_city,
                            self.match_insert, self.lives_in, self.set_age, self.set_name, self.set_from_friend,
                            self.remove_age, self.set_since, self.delete_edges, self.several, self.several,
                            lambda: self.delete_people(True), lambda: self.delete_people(False),
                            self.returning, self.returning, self.returning, self.after_next, self.after_next,
                            self.whole_map, self.relabel])
        text, params, apply = maker()
        trial = self.m.copy()
        try:
            rows = apply(trial)
            want = None
        except Fail as f:
            want, rows = f.state, None
            trial = self.m
        try:
            result = self.db.execute(text, params) if params else self.db.execute(text)
            got = None
        except Exception as exc:
            got, result = getattr(exc, "sqlstate", str(exc)), None
        self.checks.eq(got, want, text)
        if rows is not None:
            self.checks.eq(result, rows, "rows of " + text)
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
                       ("MATCH (p:person) SET p:city", "G2000"),
                       ("MATCH (p:person) SET p:planet", "G2000"),
                       ("MATCH (p:person) REMOVE p:PERSON", "G2000"),
                       ("MATCH (p:person) SET p:city&person", "42601"),
                       ("MATCH (p:person) SET p:city:person", "42601"),
                       ("MATCH (p:person) SET p = {id: 3}", "0A000"),
                       ("MATCH (p:person) SET p = {height: 3}", "42703"),
                       ("MATCH (p:person) SET p = {name: 'a', name: 'b'}", "42601"),
                       ("MATCH (p:person) SET p = 5", "42601"),
                       ("MATCH (p:person) OPTIONAL MATCH (p)-[:knows]->(q) RETURN p, q NEXT INSERT (q)-[:knows]->(p)",
                        "22004"),
                       ("MATCH (p:person) OPTIONAL MATCH (p)-[:knows]->(q) INSERT (q)-[:knows]->(p)", "22004"),
                       ("MATCH (p:person) RETURN p.age AS n NEXT SET n.age = 1", "42601"),
                       ("MATCH (p:person) RETURN p NEXT SET p.age = 1 NEXT RETURN p", "42601"),
                       ("MATCH (p:person) RETURN p NEXT SET p.age = 1 UNION MATCH (q:person) RETURN q", "42601"),
                       ("INSERT (:planet {id: 1})", "42704"),
                       ("INSERT (a:person {id: 7})-[:knows {id: 1}]-(b:person {id: 8})", "42601"),
                       ("INSERT (a:person {id: 7})-[:lives {id: 1}]->(b:person {id: 8})", "42601"),
                       ("INSERT (a:person {name: 'x'})-[:knows {id: 1}]->(b:person {id: 8})", "42601"),
                       ("MATCH (p:person) DELETE p RETURN p NEXT MATCH (q:person) RETURN q", "42601"),
                       ("MATCH (p:person) DELETE p SET p.age = 1", "0A000"),
                       ("MATCH (p:person) SET p.age = 1 SET p.name = p.age", "0A000"),
                       ("MATCH (p:person) SET p.age = 1 NEXT MATCH (q:person) RETURN q", "42601"),
                       ("MATCH (p:person {name: 'ann'}) SET p.age = 99 SET p.age = (SELECT 1 / 0)", "22012"),
                       ("MATCH (a:person), (b:person) INSERT (a)-[e:knows]->(b)", None),
                       ("MATCH (p:person {name: 'ann'}) SET p.age = (SELECT 1 / 0)", "22012")):
        got = failure(db, sql)
        checks.eq(got, state, sql)
    checks.eq(db.execute("SELECT * FROM person ORDER BY id"), [(1, "ann", 30), (2, "bob", 40)], "nothing changed")
    # What a label refuses fails only when the MATCH binds an element,
    # whichever row binds it first.
    for sql in ("MATCH (p:person {name: 'nobody'}) SET p:city", "MATCH (p:person) REMOVE p:city, p:planet",
                "MATCH (p:person) SET p:person, p IS PERSON, p:\"person\" RETURN count(*)"):
        checks.eq(failure(db, sql), None, sql)
    checks.eq(failure(db, "MATCH (p:person) WHERE p.name = 'bob' SET p:city RETURN p LIMIT 1"), "G2000",
              "a refused label in a row the RETURN does not reach")
    checks.eq(failure(db, "MATCH (p:person {id: 1}) RETURN p NEXT SET p:city RETURN p.age"), "G2000",
              "a refused label after NEXT")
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
    """A RETURN after changes: of what a MATCH binds, it reads the changes'
    result (a deleted element as the MATCH found it); after INSERTs alone,
    the new elements. What it cannot read is refused."""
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
    for sql, state in (("MATCH (p:person {id: 1}) SET p.age = 1 RETURN p.age NEXT MATCH (q) RETURN q", "42601"),
                       ("INSERT (a:person {id: 8}) RETURN *", "42601"),
                       ("MATCH (a:person {id: 1}), (b:person {id: 2}) INSERT (a)-[e:knows]->(b) "
                        "RETURN e", "0A000"),
                       ("MATCH (a:person {id: 1}) INSERT (n:person {name: 'x'}) RETURN n.name", "0A000"),
                       ("MATCH (p:person {id: 1}) SET p.age = 1 SET p.name = p.age RETURN p", "0A000"),
                       ("MATCH (p:person {id: 1}) DELETE p RETURN p.name", "G1001"),
                       ("MATCH (p:person {id: 1}) SET p.id = 5 RETURN p", "0A000")):
        checks.eq(failure(db, sql), state, sql)
    checks.eq(db.execute("SELECT id, name, age FROM person ORDER BY id"),
              [(1, "ann", 0), (2, "bob", 0), (3, "cy", 0), (7, "dee", 0)], "nothing changed by the refused")
    # A path, both ends of one table: each reads the other's change.
    checks.eq(db.execute("MATCH (a:person)-[e:knows]->(b:person) SET a.age = 5, b.age = 6 "
                         "RETURN a.name, a.age, b.name, b.age, e.since"), [("ann", 5, "bob", 6, 2000)], "a path")
    checks.eq(db.execute("MATCH (a:person {id: 1})-[e:knows]->(b) SET a.age = 7 REMOVE b.age SET e.since = 1999 "
                         "RETURN *"), [(1, 10, 2)], "RETURN * after several clauses")
    checks.eq(db.execute("MATCH (a:person)-[e:knows]->(b) RETURN a.age, b.age, e.since"), [(7, None, 1999)],
              "as they left them")
    checks.eq(db.execute("MATCH (p:person) WHERE p.age IS NOT NULL LET was = p.age SET p.age = was * 2 "
                         "RETURN p.name, was, p.age ORDER BY p.age DESC LIMIT ?", (2,)),
              [("ann", 7, 14), ("cy", 0, 0)], "LET as the MATCH found it, ORDER BY and LIMIT after")
    checks.eq(db.execute("MATCH (p:person) WHERE p.age = 0 SET p.name = p.name || ? RETURN p.name ORDER BY p",
                         ("!",)), [("cy!",), ("dee!",)], "a value with a ?")
    checks.eq(db.execute("MATCH (a)-[e:knows]->(b) DELETE e RETURN e, e.since, count(*) OVER () AS n"),
              [(10, 1999, 1)], "a deleted edge as the MATCH found it")
    checks.eq(db.execute("MATCH (p:person {id: 1}) NODETACH DELETE p RETURN p.name, p.age"), [("ann", 14)],
              "NODETACH once its edges went")
    checks.eq(db.execute("MATCH (p:person {id: 2}), (c:person {id: 3}) INSERT (p)-[:knows {id: 13, since: ?}]->(c) "
                         "RETURN p.name, c.name", (2024,)), [("bob", "cy!")], "INSERT after a MATCH")
    checks.eq(db.execute("SELECT id, a, b, since FROM knows ORDER BY id"), [(13, 2, 3, 2024)], "the edge made")
    # The new elements of a MATCH's INSERT, read by the keys their maps give.
    checks.eq(db.execute("MATCH (p:person {id: 3}) INSERT (p)-[e:knows {id: 14, since: 1990 + p.id}]->"
                         "(n:person {id: p.id + 20, name: 'new'}) RETURN p.name, e, e.since, n, n.name, n.age"),
              [("cy!", 14, 1993, 23, "new", None)], "the new elements in a RETURN after a MATCH")
    checks.eq(db.execute("MATCH (p:person) WHERE p.id > 2 AND p.id < 20 INSERT (p)-[:knows {id: p.id + 100}]->"
                         "(n:person {id: p.id + 50, name: p.name || ?}) RETURN p.id, n, n.name ORDER BY p.id", ("+",)),
              [(3, 53, "cy!+"), (7, 57, "dee!+")], "one new element for each binding")
    checks.eq(db.execute("SELECT id, name FROM person WHERE id > 20 ORDER BY id"),
              [(23, "new"), (53, "cy!+"), (57, "dee!+")], "made")
    db.execute("DELETE FROM knows WHERE id <> 13")
    db.execute("DELETE FROM person WHERE id > 20")
    checks.eq(db.execute("MATCH (p:person {id: 2}) DETACH DELETE p RETURN p, p.name"), [(2, "bob")],
              "DETACH DELETE then RETURN")
    checks.eq(db.execute("SELECT count(*) FROM knows"), [(0,)], "its edges went")
    checks.eq(db.execute("INSERT (a:person {id: 8, name: ?})-[e:knows {id: 11, since: 2001}]->(b:person {id: 9}) "
                         "INSERT (c:city {id: 5, name: 'rome'}), (a)-[:lives {id: 4}]->(c) "
                         "RETURN a, a.name, e, e.since, b, c.name", ("eve",)),
              [(8, "eve", 11, 2001, 9, "rome")], "INSERTs alone, every new element")
    checks.eq(db.execute("SELECT id, who, place FROM lives"), [(4, 8, 5)], "the last edge made")
    # $name parameters, in the block and in a RETURN after changes.
    checks.eq(db.execute("MATCH (p:person {id: $who}) SET p.age = p.age + $d, p.name = $n",
                         {"who": 8, "d": 1, "n": "x"}), [], "$name parameters in the block")
    checks.eq(db.execute("MATCH (p:person {id: $who}) SET p.age = coalesce(p.age, 0) + $d RETURN p.name, p.age",
                         {"who": 8, "d": 2}), [("x", 2)], "$name parameters in a RETURN after changes")
    checks.eq(db.execute("MATCH (p:person {id: 8}) RETURN p, p.age AS was NEXT SET p = {name: $n, age: was * 10} "
                         "RETURN p.name, p.age, was", {"n": "y"}), [("y", 20, 2)], "a whole map after NEXT")
    checks.eq(db.execute("MATCH ()-[e:knows]->() RETURN e NEXT SET e = {} RETURN e, e.since"), [(11, None)],
              "an edge's map after NEXT")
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
