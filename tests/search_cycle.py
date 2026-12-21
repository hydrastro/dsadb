#!/usr/bin/env python3
"""SEARCH and CYCLE clauses of WITH RECURSIVE against a Python model of
SQL:2023 7.18: each row's sequence is its parent's plus its own BY values
(depth first) or its depth and BY values (breadth first), its path is its
parent's plus its CYCLE values, and a row whose CYCLE values are already
on its parent's path is marked and not expanded. Random graphs with
integer or text labels and NULLs are walked with UNION and UNION ALL; the
rows must agree as multisets, and ORDER BY the sequence column must give
the model's order wherever the model orders rows strictly."""
import random
import sys

from windows import Engine


def key(values):
    # NULL sorts first, as in the engine's sequence encoding.
    return tuple((0,) if v is None else (1, v) for v in values)


def walk(nodes, edges, roots, limit, union_all, search, by, cycle, cycle_cols, marks):
    """Rows (node, depth, label, seq, mark, path) of the recursive query."""
    def cols(row, names):
        return [row[{"node": 0, "depth": 1, "label": 2}[n]] for n in names]

    def make(row, parent):
        seq = None
        if search == "depth":
            seq = (parent[3] if parent else ()) + (key(cols(row, by)),)
        elif search == "breadth":
            seq = ((parent[3][0] + 1) if parent else 0, key(cols(row, by)))
        mark = path = None
        if cycle:
            ck = key(cols(row, cycle_cols))
            prior = parent[5] if parent else ()
            mark = marks[0] if ck in prior else marks[1]
            path = prior + (ck,)
        return row + (seq, mark, path)

    result = []
    seen = set()
    working = []
    for r in roots:
        row = make((r, 0, nodes[r]), None)
        if union_all or row not in seen:
            seen.add(row)
            working.append(row)
    while working:
        result.extend(working)
        fresh = []
        for parent in working:
            if cycle and parent[4] == marks[0]:
                continue
            if parent[1] >= limit:
                continue
            for s, d in edges:
                if s == parent[0]:
                    row = make((d, parent[1] + 1, nodes[d]), parent)
                    if union_all or row not in seen:
                        seen.add(row)
                        fresh.append(row)
        working = fresh
    return result


def literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        # SQL text cannot hold NUL; build it with UNHEX('00').
        return " || UNHEX('00') || ".join("'" + part.replace("'", "''") + "'" for part in v.split("\x00"))
    if isinstance(v, bool):
        return "TRUE" if v else "FALSE"
    return str(v)


def main(path):
    rng = random.Random(20261211)
    engine = Engine(path)
    queries = rows_checked = 0
    for trial in range(120):
        text = rng.random() < 0.4
        count = rng.randint(2, 7)
        nodes = {}
        for n in range(1, count + 1):
            if text:
                nodes[n] = rng.choice([None, "a", "b", "ab", "é", "a\x00", ""])
            else:
                nodes[n] = rng.choice([None, -5, 0, 3, 3, 12, 2147483647])
        edges = [(rng.randint(1, count), rng.randint(1, count)) for _ in range(rng.randint(1, 10))]
        engine.run("DROP TABLE IF EXISTS g_nodes")
        engine.run("DROP TABLE IF EXISTS g_edges")
        assert engine.run("CREATE TABLE g_nodes(id INT, label %s)" % ("TEXT" if text else "INT")) == []
        assert engine.run("CREATE TABLE g_edges(src INT, dst INT)") == []
        values = ", ".join("(%d, %s)" % (n, "CAST(%s AS TEXT)" % literal(v) if text and v is None else literal(v))
                           for n, v in nodes.items())
        assert engine.run("INSERT INTO g_nodes VALUES " + values) == [], values
        if edges:
            assert engine.run("INSERT INTO g_edges VALUES " + ", ".join("(%d, %d)" % e for e in edges)) == []
        for _ in range(4):
            roots = sorted(rng.sample(range(1, count + 1), rng.randint(1, min(2, count))))
            limit = rng.randint(1, 4)
            union_all = rng.random() < 0.6
            search = rng.choice([None, "depth", "breadth"])
            cycle = rng.random() < 0.7 or search is None
            by = rng.sample(["node", "label", "depth"], rng.randint(1, 2)) if search else []
            cycle_cols = rng.sample(["node", "label"], rng.randint(1, 2)) if cycle else []
            marks = rng.choice([(True, False), ("Y", "N"), (1, 0)]) if cycle else None
            clauses = ""
            if search:
                clauses += " SEARCH %s FIRST BY %s SET ord" % (search.upper(), ", ".join(by))
            if cycle:
                clauses += " CYCLE %s SET mark" % ", ".join(cycle_cols)
                if not isinstance(marks[0], bool) or rng.random() < 0.3:
                    clauses += " TO %s DEFAULT %s" % (literal(marks[0]), literal(marks[1]))
                clauses += " USING trail"
            sql = ("WITH RECURSIVE walk(node, depth, label) AS ("
                   "SELECT id, 0, label FROM g_nodes WHERE id IN (%s) "
                   "UNION%s SELECT e.dst, w.depth + 1, n.label FROM walk AS w "
                   "JOIN g_edges AS e ON e.src = w.node JOIN g_nodes AS n ON n.id = e.dst "
                   "WHERE w.depth < %d)%s "
                   "SELECT node, depth, label%s%s FROM walk%s" % (
                       ", ".join(map(str, roots)), " ALL" if union_all else "", limit, clauses,
                       ", ord" if search else "", ", mark" if cycle else "",
                       " ORDER BY ord" if search else ""))
            actual = engine.run(sql)
            assert isinstance(actual, list), (sql, actual)
            model = walk(nodes, edges, roots, limit, union_all, search, by, cycle, cycle_cols, marks)
            expected = [r[:3] + ((r[4],) if cycle else ()) for r in model]
            got = [r[:3] + ((r[4 if search else 3],) if cycle else ()) for r in actual]
            assert sorted(map(repr, got)) == sorted(map(repr, expected)), (sql, got, expected)
            if search:
                # Rows with equal sequences may come in any order.
                order = sorted(model, key=lambda r: r[3])
                groups = []
                for r in order:
                    if groups and groups[-1][0] == r[3]:
                        groups[-1][1].append(r)
                    else:
                        groups.append((r[3], [r]))
                at = 0
                for seq, members in groups:
                    chunk = got[at:at + len(members)]
                    want = [m[:3] + ((m[4],) if cycle else ()) for m in members]
                    assert sorted(map(repr, chunk)) == sorted(map(repr, want)), (sql, at, chunk, want)
                    at += len(members)
                    # Equal sequences in the model must be equal in the engine.
                    assert len({r[3] for r in actual[at - len(members):at]}) == 1, (sql, members)
            queries += 1
            rows_checked += len(actual)
    # A text BY value that extends another must still sort after it when
    # more BY values follow (NUL bytes are escaped in the sequence).
    engine.run("DROP TABLE IF EXISTS g_nodes")
    engine.run("CREATE TABLE g_nodes(id INT, label TEXT)")
    engine.run("INSERT INTO g_nodes VALUES (1, 'r'), (2, 'a' || UNHEX('00')), (3, 'a')")
    for search in ("DEPTH", "BREADTH"):
        ordered = engine.run(
            "WITH RECURSIVE t(id, label) AS (SELECT id, label FROM g_nodes WHERE id = 1 UNION ALL "
            "SELECT n.id, n.label FROM t JOIN g_nodes AS n ON n.id > t.id AND t.id = 1) "
            "SEARCH %s FIRST BY label, id SET ord SELECT id FROM t ORDER BY ord" % search)
        assert ordered == [(1,), (3,), (2,)], (search, ordered)
    for bad, code in [
        ("WITH RECURSIVE w(n) AS (SELECT 1) SEARCH DEPTH FIRST BY n SET o SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "SEARCH DEPTH FIRST BY x SET o SELECT * FROM w", -7),
        # As in PostgreSQL: the arm's n is ambiguous before the names are
        # checked, and a name SEARCH or CYCLE adds may not be the query's.
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "SEARCH DEPTH FIRST BY n SET n SELECT * FROM w", -5),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "SEARCH DEPTH FIRST BY n SET n SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "CYCLE n SET n USING p SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "CYCLE n SET c USING n SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "CYCLE n SET c USING c SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "SEARCH DEPTH FIRST BY n SET s CYCLE n SET s USING p SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT 2 FROM w WHERE false) "
         "SEARCH DEPTH FIRST BY n SET s CYCLE n SET c USING s SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "SEARCH DEPTH FIRST BY n, n SET s SELECT * FROM w", -8),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "CYCLE n, n SET c USING p SELECT * FROM w", -8),
        ("WITH RECURSIVE w(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "CYCLE n SET c USING p SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT a.n + 1 FROM w a, w b WHERE a.n < 3) "
         "CYCLE n SET c USING p SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "CYCLE n SET c TO 'Y' DEFAULT 'Y' USING p SELECT * FROM w", -4),
        ("WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM w WHERE n < 3) "
         "CYCLE n SET c TO 1 DEFAULT 'N' USING p SELECT * FROM w", -4),
    ]:
        result = engine.run(bad)
        assert isinstance(result, tuple) and result[1] == code, (bad, result)
    print("SEARCH and CYCLE: %d queries, %d rows compared with the SQL:2023 model" % (queries, rows_checked))


if __name__ == "__main__":
    main(sys.argv[1])
