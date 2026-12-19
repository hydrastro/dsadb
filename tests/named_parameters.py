"""$name parameters: one parameter however often a query names it, each
subquery's use bound by the same name, Python dicts for named and
sequences for positional ones, executemany with dicts, the errors for a
missing name or a ? given a dict, and dollar quoting and $n untouched;
GQL's $name in filters, property maps, RETURN, LIMIT and over label
alternatives."""
import importlib.util
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


def refused(db, sql, params, part, label):
    global checks
    try:
        db.execute(sql, params)
    except dsadb.Error as error:
        if part not in str(error):
            raise AssertionError((label, str(error)))
        checks += 1
        return
    raise AssertionError((label, 'accepted'))


with dsadb.connect() as db:
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)")
    db.executemany("INSERT INTO t VALUES ($id, $name, $age)",
                   [{'id': i, 'name': 'n%d' % i, 'age': 20 + i} for i in range(1, 11)])
    check(db.execute("SELECT count(*), sum(age) FROM t"), [(10, 255)], 'executemany with dicts')
    check(db.execute("SELECT $x, $x || $y, $y", {'x': 'a', 'y': 'b'}), [('a', 'ab', 'b')], 'a name used again')
    check(db.execute("SELECT $x, $y", ('first', 'second')), [('first', 'second')], 'named, bound in order')
    check(db.execute("SELECT name FROM t WHERE age > $min AND age < $min + 3 ORDER BY 1", {'min': 24}),
          [('n5',), ('n6',)], 'in WHERE')
    check(db.execute("SELECT id FROM t WHERE id IN (SELECT id FROM t WHERE age >= $a) AND age <> $a ORDER BY 1",
                     {'a': 28}), [(9,), (10,)], 'a subquery names it too')
    check(db.execute("SELECT id FROM (SELECT id, age FROM t WHERE age > $a) d WHERE d.age < $a + 2 ORDER BY 1",
                     {'a': 25}), [(6,)], 'a derived table names it too')
    check(db.execute("SELECT name FROM t ORDER BY id LIMIT $n OFFSET $skip", {'n': 2, 'skip': 3}),
          [('n4',), ('n5',)], 'LIMIT and OFFSET')
    check(db.execute("UPDATE t SET name = $n WHERE id = $id RETURNING name", {'n': 'renamed', 'id': 3}),
          [('renamed',)], 'UPDATE')
    check(db.execute("SELECT $$dollar quoted$$, $tag$text$tag$"), [('dollar quoted', 'text')], 'dollar quoting')
    db.execute("PREPARE p AS SELECT $1 + 1")
    check(db.execute("EXECUTE p (41)"), [(42,)], 'PREPARE takes $1')
    refused(db, "SELECT $a", {'b': 1}, "no value for parameter $a", 'a name the dict lacks')
    refused(db, "SELECT ?", {'a': 1}, "sequence", 'a ? given a dict')
    refused(db, "SELECT $a, ?", {'a': 1}, "sequence", 'mixed, given a dict')
    check(db.execute("SELECT $a, ?", (1, 2)), [(1, 2)], 'mixed, in order')
    db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER)")
    db.execute("INSERT INTO city VALUES (100, 'rome'), (101, 'oslo')")
    db.execute("INSERT INTO lives VALUES (1, 1, 100), (2, 2, 101), (3, 3, 100)")
    db.execute("""CREATE PROPERTY GRAPH world
        VERTEX TABLES (t KEY (id) LABEL person PROPERTIES (name, age), city KEY (id) LABEL city PROPERTIES (name))
        EDGE TABLES (lives KEY (id) SOURCE KEY (who) REFERENCES t (id) DESTINATION KEY (place)
                     REFERENCES city (id) LABEL lives)""")
    check(db.execute("MATCH (p:person) WHERE p.age > $a RETURN p.name ORDER BY p.name LIMIT $n", {'a': 27, 'n': 2}),
          [('n10',), ('n8',)], 'GQL filter and LIMIT')
    check(db.execute("MATCH (p:person {name: $who}) RETURN $who, p.age", {'who': 'n2'}), [('n2', 22)],
          'GQL property map, the name in RETURN before it')
    check(db.execute("MATCH (n {name: $who}) RETURN n", {'who': 'oslo'}), [(101,)], 'GQL over label alternatives')
    check(db.execute("MATCH (p:person)-[:lives]->(c {name: $c}) WHERE p.age > $a RETURN p.id ORDER BY 1",
                     {'c': 'rome', 'a': 21}), [(3,)], 'GQL across a path')
print("named parameters: %d checks passed" % checks)
