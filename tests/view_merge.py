"""A view of plain columns of one table (or of such a view) in a SELECT's
FROM is read through its base table, as
PostgreSQL pulls a simple view up into its query: the base table's keys,
indexes and order serve it, LIMIT stops its scan, and no rows are made
first. Random views (subsets of
columns, renamed and repeated ones, qualified stars, conditions, up to
three levels) and queries over them (stars, whole rows, aggregates,
GROUP BY and HAVING, DISTINCT, windows, ORDER BY with LIMIT and OFFSET,
joins of every kind with the view on either side, IN and EXISTS) are
compared with the same queries over derived tables of the views' text,
made first (OFFSET 0); a derived table of the same shape is read through
its table too; privileges stay the view's, and views of other shapes are
made as before.

Usage: view_merge.py MODULE"""
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]
KINDS = {"id": "int", "a": "int", "b": "text", "c": "num", "d": "date"}


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def run(db, sql):
    try:
        return ("ok", db.execute(sql))
    except dsadb.Error as e:
        return ("error", e.sqlstate)


def condition(rng, cols, q="", depth=0):
    name, kind = rng.choice(cols)
    if q and rng.random() < 0.3:
        name = q + "." + name
    k = rng.randint(0, 9)
    if depth < 2 and k == 0:
        return "(%s AND %s)" % (condition(rng, cols, q, depth + 1), condition(rng, cols, q, depth + 1))
    if depth < 2 and k == 1:
        return "(%s OR %s)" % (condition(rng, cols, q, depth + 1), condition(rng, cols, q, depth + 1))
    if depth < 2 and k == 2:
        return "NOT %s" % condition(rng, cols, q, depth + 1)
    if k == 3:
        return "%s IS %sNULL" % (name, rng.choice(["", "NOT "]))
    if kind == "int":
        if k == 4:
            return "%s IN (%d, %d, %d)" % (name, rng.randint(-5, 20), rng.randint(-5, 20), rng.randint(-5, 20))
        if k == 5:
            low = rng.randint(-5, 15)
            return "%s BETWEEN %d AND %d" % (name, low, low + rng.randint(0, 8))
        return "%s %s %d" % (name, rng.choice(["=", "<>", "<", ">", "<=", ">="]), rng.randint(-5, 25))
    if kind == "text":
        if k in (4, 5):
            return "%s LIKE '%s%%'" % (name, rng.choice(["a", "x", "z", ""]))
        return "%s %s '%s'" % (name, rng.choice(["=", "<>", "<", ">"]), rng.choice(["x", "y", "ab", "zz"]))
    if kind == "num":
        return "%s %s %d.5" % (name, rng.choice(["<", ">", "<=", ">="]), rng.randint(-50, 50))
    return "%s %s DATE '2020-%02d-15'" % (name, rng.choice(["<", ">", "=", "<>"]), rng.randint(1, 12))


def view_text(rng, over):
    """A view's text, {src} its FROM item, and its columns (name, kind)."""
    q = "q" if rng.random() < 0.3 else None
    if rng.random() < 0.2:
        select = "q.*" if q and rng.random() < 0.5 else "*"
        cols = list(over)
    else:
        picked = rng.sample(over, rng.randint(1, len(over)))
        if rng.random() < 0.2:
            picked.append(rng.choice(picked))
        items, cols, used = [], [], set()
        for (c, kind) in picked:
            out = c if rng.random() >= 0.3 and c not in used else c + "_" + str(len(cols))
            while out in used:
                out += "x"
            used.add(out)
            src = ("q." + c) if q and rng.random() < 0.5 else c
            items.append(src if out == c else "%s AS %s" % (src, out))
            cols.append((out, kind))
        select = ", ".join(items)
    text = "SELECT %s FROM {src}%s" % (select, " AS q" if q else "")
    if rng.random() < 0.7:
        text += " WHERE " + condition(rng, over, q or "")
    return text, cols


def query(rng, cols):
    """A query over {item} (named {name} where unaliased), and whether
    its rows come in a set order."""
    names = [c for c, _ in cols]
    alias = rng.choice(["", " v", " AS w"])
    q = alias.split()[-1] if alias else None
    ref = lambda c: ((q or "{name}") + "." + c) if rng.random() < 0.3 else c
    where = (" WHERE " + condition(rng, cols, q or "")) if rng.random() < 0.6 else ""
    item = "{item}" + alias
    shape = rng.randint(0, 10)
    if shape == 0:
        return "SELECT * FROM %s%s" % (item, where), False
    if shape == 1:
        picked = ", ".join(ref(c) for c in rng.sample(names, rng.randint(1, len(names))))
        return "SELECT %s FROM %s%s" % (picked, item, where), False
    if shape == 2:
        return "SELECT count(*) FROM %s%s" % (item, where), False
    if shape == 3:
        g = ref(rng.choice(names))
        return "SELECT %s, count(*) FROM %s%s GROUP BY %s" % (g, item, where, g), False
    if shape == 4:
        return ("SELECT %s FROM %s%s ORDER BY %s NULLS FIRST, %s LIMIT %d OFFSET %d" %
                (", ".join(names), item, where, ref(rng.choice(names)), ", ".join(names), rng.randint(0, 6),
                 rng.randint(0, 3))), True
    if shape == 5:
        return "SELECT DISTINCT %s FROM %s%s" % (ref(rng.choice(names)), item, where), False
    if shape == 6:
        c = rng.choice([c for c, k in cols if k in ("int", "num")] or names[:1])
        return "SELECT min(%s), max(%s), count(%s) FROM %s%s" % (c, c, c, item, where), False
    if shape == 7:
        return "SELECT CAST(to_json(%s) AS TEXT) FROM %s%s" % (q or "{name}", item, where), False
    if shape == 8:
        return "SELECT %s.* FROM %s%s" % (q or "{name}", item, where), False
    if shape == 9:
        return "SELECT %s, count(*) OVER () FROM %s%s" % (ref(rng.choice(names)), item, where), False
    g = ref(rng.choice(names))
    return ("SELECT %s FROM %s%s GROUP BY %s HAVING count(*) > 1 ORDER BY 1 NULLS LAST" % (g, item, where, g)), True


def joined_query(rng, cols):
    """A query of {item} joined to the table u (k, t), or u to it."""
    names = [c for c, _ in cols]
    ints = [c for c, k in cols if k == "int"]
    kind = rng.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN", "CROSS JOIN", ",", "IN", "EXISTS"])
    first = rng.random() < 0.5
    key = rng.choice(ints) if ints else None
    on = ("v.%s = u.k" % key) if key else "u.k > 3"
    if rng.random() < 0.3:
        on += " AND u.t <> 'b'"
    picked = ", ".join(["v." + c for c in rng.sample(names, rng.randint(1, len(names)))] + ["u.k", "u.t"])
    where = (" WHERE " + condition(rng, cols, "v")) if rng.random() < 0.5 else ""
    if kind in ("IN", "EXISTS"):
        if not key:
            return "SELECT count(*) FROM {item} v", False
        sub = ("v.%s IN (SELECT k FROM u WHERE t <> 'c')" % key if kind == "IN" else
               "EXISTS (SELECT 1 FROM u WHERE u.k = v.%s)" % key)
        if rng.random() < 0.5:
            sub = "NOT " + sub
        return "SELECT %s FROM {item} v WHERE %s" % (", ".join("v." + c for c in names), sub), False
    if kind == ",":
        return "SELECT %s FROM %s WHERE %s%s" % (picked, "{item} v, u" if first else "u, {item} v", on,
                                                  where.replace(" WHERE ", " AND ")), False
    if kind == "CROSS JOIN":
        item = "{item} v CROSS JOIN u" if first else "u CROSS JOIN {item} v"
        return "SELECT %s FROM %s%s" % (picked, item, where), False
    item = ("{item} v %s u ON %s" if first else "u %s {item} v ON %s") % (kind, on)
    if rng.random() < 0.3:
        return "SELECT count(*), count(u.k) FROM %s%s" % (item, where), False
    return "SELECT %s FROM %s%s" % (picked, item, where), False


def rows_key(rows):
    return [tuple("\x00" if v is None else str(v) for v in row) for row in rows]


def tables(rng):
    """A connection holding t (id, a, b, c, d) and u (k, t)."""
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c DECIMAL(6,2), d DATE)")
    db.execute("CREATE INDEX t_a ON t (a)")
    values = []
    for i in range(1, 121):
        a = rng.choice([None, rng.randint(-5, 20)])
        b = rng.choice([None, "x", "y", "zz", "ab", "abc", ""])
        c = rng.choice([None, "%d.%02d" % (rng.randint(-50, 50), rng.randint(0, 99))])
        d = rng.choice([None, "2020-%02d-%02d" % (rng.randint(1, 12), rng.randint(1, 28))])
        values.append("(%d, %s, %s, %s, %s)" % (i, "NULL" if a is None else a, "NULL" if b is None else "'%s'" % b,
                                                "NULL" if c is None else c, "NULL" if d is None else "DATE '%s'" % d))
    db.execute("INSERT INTO t VALUES " + ", ".join(values))
    db.execute("CREATE TABLE u (k INTEGER, t TEXT)")
    db.execute("INSERT INTO u VALUES " + ", ".join("(%s, '%s')" % (rng.choice(["NULL", str(rng.randint(-5, 25))]),
                                                                    rng.choice("abc")) for i in range(40)))
    return db


def compare(db, sql, ordered, merged_sql, whole_sql):
    """Run the query read through the table and the one made first; 1
    when the first read its table in the item's place."""
    plan = db.execute("EXPLAIN " + merged_sql)[0][0]
    a, b = run(db, merged_sql), run(db, whole_sql)
    if a[0] == "ok" and b[0] == "ok":
        a = ("ok", rows_key(a[1]) if ordered else sorted(rows_key(a[1])))
        b = ("ok", rows_key(b[1]) if ordered else sorted(rows_key(b[1])))
    check(a, b, (merged_sql, whole_sql))
    return "MATERIALIZE" not in plan


def items(sql, k, inner, name):
    """sql's {item} as the parenthesized inner query, named name where the
    query leaves it unaliased."""
    aliased = sql.split("{item}", 1)[1][:5]
    if k >= 5 or aliased[:2] == " v" or aliased.startswith(" AS "):
        return sql.replace("{item}", "(%s)" % inner).replace("{name}", name)
    return sql.replace("{item}", "(%s) AS %s" % (inner, name)).replace("{name}", name)


def random_derived(seed, rounds):
    """FROM subqueries of a plain shape, read through their table, against
    the same subqueries made first (OFFSET 0 at every level): up to three
    levels over the table or a view, a level's columns renamed (all or
    the first few) by the column list of the level that reads it."""
    rng = random.Random(seed)
    db = tables(rng)
    merged = 0
    for n in range(rounds):
        over = [(c, KINDS[c]) for c in ["id", "a", "b", "c", "d"]]
        source = "t"
        if rng.random() < 0.3:
            text, over = view_text(rng, over)
            db.execute("CREATE VIEW w%d AS %s" % (n, text.format(src="t")))
            source = "w%d" % n
        inner = whole = None
        names = ""
        for level in range(rng.randint(1, 3)):
            text, cols = view_text(rng, over)
            if inner is None:
                inner = whole = text.format(src=source)
            elif " AS q" in text:
                text = text.replace(" AS q", " AS q" + names)
                inner, whole = text.format(src="(%s)" % inner), text.format(src="(%s)" % whole)
            else:
                item = " AS p%d%s" % (level, names)
                inner, whole = text.format(src="(%s)%s" % (inner, item)), text.format(src="(%s)%s" % (whole, item))
            whole += " OFFSET 0"
            over, names = cols, ""
            if rng.random() < 0.3:
                # The reader's column list renames this level's first columns.
                k = rng.randint(1, len(cols))
                over = [("r%d_%d" % (level, i), kind) for i, (c, kind) in enumerate(cols[:k])] + cols[k:]
                names = "(%s)" % ", ".join(c for c, _ in over[:k])
        for k in range(7):
            sql, ordered = query(rng, over) if k < 5 else joined_query(rng, over)
            if names:
                # A column list renames the item: name it there.
                sql = sql.replace("{item} AS w", "{item} AS w" + names).replace("{item} v", "{item} v" + names)
                if "{item} v" not in sql and "{item} AS w" not in sql:
                    sql = sql.replace("{item}", "{item} AS dq" + names)
            merged += compare(db, sql, ordered, items(sql, k, inner, "dq"), items(sql, k, whole, "dq"))
        if source != "t":
            db.execute("DROP VIEW %s" % source)
    db.close()
    return merged


def random_views(seed, rounds):
    """Merged views against derived tables of their text."""
    rng = random.Random(seed)
    db = tables(rng)
    merged = 0
    for n in range(rounds):
        over = [(c, KINDS[c]) for c in ["id", "a", "b", "c", "d"]]
        source, inner, previous, names = "t", None, "t", []
        for level in range(rng.randint(1, 3)):
            name = "v%d_%d" % (n, level)
            text, cols = view_text(rng, over)
            db.execute("CREATE VIEW %s AS %s" % (name, text.format(src=source)))
            names.append(name)
            # The same rows as a derived table, made first (OFFSET 0 keeps a
            # derived table of a plain shape from being read through its
            # table, as in PostgreSQL).
            derived = "t" if inner is None else "(%s)" % inner + ("" if " AS q" in text else " AS " + previous)
            inner = text.format(src=derived) + " OFFSET 0"
            source = previous = name
            over = cols
        name = names[-1]
        for k in range(7):
            sql, ordered = query(rng, over) if k < 5 else joined_query(rng, over)
            view_sql = sql.replace("{item}", name).replace("{name}", name)
            merged += compare(db, sql, ordered, view_sql, items(sql, k, inner, name))
        for v in reversed(names):
            db.execute("DROP VIEW %s" % v)
    db.close()
    return merged


def plans():
    """The base table's access serves the view."""
    db = dsadb.connect(memory_limit=256 << 20)
    db.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, g INTEGER, label TEXT)")
    db.execute("INSERT INTO big SELECT n, n % 7, 'row ' || n FROM generate_series(1, 300000) AS s(n)")
    db.execute("CREATE INDEX big_g ON big (g)")
    db.execute("CREATE VIEW open AS SELECT id, g, label AS name FROM big WHERE g <> 3")
    db.execute("CREATE VIEW open_ids AS SELECT id, name FROM open")
    check(db.execute("EXPLAIN SELECT * FROM open WHERE id = 10")[0][0], "SEARCH USING INTEGER PRIMARY KEY",
          "a view's key is its table's")
    check(db.execute("SELECT * FROM open WHERE id = 11"), [(11, 4, "row 11")], "a key's row")
    check(db.execute("SELECT * FROM open WHERE id = 3"), [], "a row the view leaves out")
    plan = db.execute("EXPLAIN SELECT id FROM open_ids ORDER BY id LIMIT 3")[0][0]
    check("MATERIALIZE" not in plan and "PRIMARY KEY ORDER" in plan, True, "a view of a view in key order: " + plan)
    check(db.execute("SELECT id FROM open_ids ORDER BY id LIMIT 3"), [(1,), (2,), (4,)], "the first rows")
    kept = [n for n in range(1, 300001) if n % 7 != 3]
    check(db.execute("SELECT count(*), count(DISTINCT g) FROM open"), [(len(kept), 6)], "every row counted")
    check(db.execute("SELECT g, count(*) FROM open GROUP BY g ORDER BY g LIMIT 2"),
          [(0, sum(1 for n in kept if n % 7 == 0)), (1, sum(1 for n in kept if n % 7 == 1))], "grouped")
    check(db.execute("SELECT max(name) FROM open_ids"), [("row 99999",)], "a text aggregate")
    # Views of other shapes are made first, as before.
    db.execute("CREATE VIEW counts AS SELECT g, count(*) AS n FROM big GROUP BY g")
    db.execute("CREATE VIEW labelled AS SELECT id, upper(label) AS label FROM big WHERE id < 5")
    for sql in ("SELECT * FROM counts", "SELECT * FROM labelled",
                "SELECT o.id FROM big b RIGHT JOIN open o ON o.id = b.id"):
        check("MATERIALIZE" in db.execute("EXPLAIN " + sql)[0][0], True, "not merged: " + sql)
    # A derived table of the same shape is read through its table too; OFFSET
    # 0 keeps it whole.
    plan = db.execute("EXPLAIN SELECT x.id FROM (SELECT id, g FROM big WHERE g = 2) x WHERE x.id = 9")[0][0]
    check(plan, "SEARCH USING INTEGER PRIMARY KEY", "a derived table's key is its table's")
    check(db.execute("SELECT x.id FROM (SELECT id, g FROM big WHERE g = 2) x WHERE x.id = 9"), [(9,)],
          "a derived table's row")
    check("MATERIALIZE" in db.execute("EXPLAIN SELECT x.id FROM (SELECT id FROM big OFFSET 0) x")[0][0], True,
          "OFFSET 0 keeps a derived table whole")
    check(run(db, "SELECT x.g FROM (SELECT id FROM big) x"), ("error", "42703"),
          "a column the derived table leaves out")
    # Nested FROM subqueries, renamed or not, and views over them.
    sql = "SELECT k, j FROM (SELECT * FROM (SELECT id, g FROM big) p(i, j)) q(k) WHERE k = 12"
    check(db.execute("EXPLAIN " + sql)[0][0], "SEARCH USING INTEGER PRIMARY KEY", "nested FROM subqueries")
    check(db.execute(sql), [(12, 5)], "a nested FROM subquery's row")
    sql = "SELECT x FROM (SELECT id AS x, g + 1 AS y FROM big WHERE id < 20) s WHERE y = 3"
    check("MATERIALIZE" not in db.execute("EXPLAIN SELECT * FROM (%s) z" % sql)[0][0], True,
          "a computed column only the reader's condition tests")
    check(db.execute("SELECT * FROM (%s) z ORDER BY 1" % sql), [(2,), (9,), (16,)], "rows by a computed column")
    check(run(db, "SELECT z.id FROM (SELECT * FROM (SELECT id, g AS id FROM big) s) z"), ("error", "42702"),
          "a name two columns share")
    db.execute("CREATE VIEW nested AS SELECT x, y FROM (SELECT id AS x, g AS y FROM big WHERE id > 1) s WHERE y < 3")
    check(db.execute("EXPLAIN SELECT * FROM nested WHERE x = 8")[0][0], "SEARCH USING INTEGER PRIMARY KEY",
          "a view over a FROM subquery")
    check(db.execute("SELECT * FROM nested WHERE x IN (7, 8, 9)"), [(7, 0), (8, 1), (9, 2)], "its rows")
    check(run(db, "UPDATE nested SET y = 0"), ("error", "42000"), "and it is not updatable")
    # A WITH query named as a table or view reads its own rows.
    check(db.execute("WITH big AS (SELECT 7 AS id) SELECT * FROM (SELECT id FROM big) s"), [(7,)],
          "a WITH query in a FROM subquery")
    check(db.execute("WITH open AS (SELECT 5 AS id) SELECT x.id FROM (SELECT id FROM big WHERE id IN "
                     "(SELECT id FROM open)) x"), [(5,)], "a WITH query in a FROM subquery's condition")
    # A joined view's key is its table's too.
    plan = db.execute("EXPLAIN SELECT o.name FROM big b JOIN open o ON o.id = b.g WHERE b.id = 13")[0][0]
    check("MATERIALIZE" not in plan and "JOIN USING INTEGER PRIMARY KEY" in plan, True, "a joined view: " + plan)
    check(db.execute("SELECT o.name FROM big b JOIN open o ON o.id = b.g WHERE b.id = 13"), [("row 6",)],
          "a joined view's row")
    check(db.execute("SELECT count(*) FROM big b LEFT JOIN open o ON o.id = b.g WHERE b.id < 8 AND o.id IS NULL"),
          [(2,)], "the rows a joined view's condition leaves unmatched")
    check(db.execute("SELECT * FROM labelled ORDER BY id"), [(1, "ROW 1"), (2, "ROW 2"), (3, "ROW 3"), (4, "ROW 4")],
          "a computed column")
    check(run(db, "SELECT label FROM open"), ("error", "42703"), "a base column the view leaves out")
    db.close()


def privileges():
    """The user reads the view's columns; the view's owner, its table's."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, secret TEXT)",
                "INSERT INTO t VALUES (1, 10, 20, 's1'), (2, 30, 40, 's2')",
                "CREATE VIEW v AS SELECT id, a, b FROM t WHERE id > 1", "CREATE VIEW vv AS SELECT a AS aa FROM v",
                "CREATE ROLE alice", "CREATE ROLE bob", "GRANT SELECT ON v TO alice",
                "GRANT SELECT (a) ON v TO bob", "GRANT SELECT ON vv TO bob"):
        db.execute(sql)
    db.execute("SET SESSION AUTHORIZATION 'alice'")
    check(db.execute("SELECT * FROM v"), [(2, 30, 40)], "alice reads the view")
    check(run(db, "SELECT * FROM t"), ("error", "42501"), "alice does not read the table")
    check(run(db, "SELECT * FROM vv"), ("error", "42501"), "nor a view she has no grant on")
    db.execute("RESET SESSION AUTHORIZATION")
    db.execute("SET SESSION AUTHORIZATION 'bob'")
    check(db.execute("SELECT a FROM v"), [(30,)], "bob reads his column")
    for sql in ("SELECT b FROM v", "SELECT * FROM v", "SELECT a FROM v WHERE b > 0",
                "SELECT CAST(to_json(v) AS TEXT) FROM v"):
        check(run(db, sql), ("error", "42501"), "bob's other columns: " + sql)
    check(db.execute("SELECT * FROM vv"), [(30,)], "a view over the view, its owner reading the view")
    db.execute("RESET SESSION AUTHORIZATION")
    db.close()


def main():
    merged = 0
    for seed in range(1, 4):
        merged += random_views(seed, 60)
    check(merged > 1000, True, "the random views are merged: %d" % merged)
    derived = 0
    for seed in range(1, 4):
        derived += random_derived(seed, 60)
    check(derived > 1000, True, "the random FROM subqueries are merged: %d" % derived)
    plans()
    privileges()
    print("view merge: %d checks passed (%d queries over merged views, %d over merged FROM subqueries)" %
          (CHECKS[0], merged, derived))


if __name__ == "__main__":
    main()
