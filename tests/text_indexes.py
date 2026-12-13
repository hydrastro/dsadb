#!/usr/bin/env python3
"""Text searches through inverted indexes.

An index on to_tsvector(...) (or setweight of one), on a generated column
of tsvectors, or on a TSVECTOR column keeps, once a query searches it with
@@, the rows' lexemes inverted: the query's lexemes name the candidate
rows, exact for lexemes, prefixes, AND, OR and NOT, and judged from a
forward index of positions and weights for phrases and weights. A
TSVECTOR column holding a value that is no tsvector makes the index give
up until the next write. Every check compares the indexed table with an
unindexed copy taking the same writes: inserts, updates, deletes (also
through searches), NULLs, transactions that commit or roll back,
savepoints, VACUUM, DELETE of all rows and snapshot reloads, against
queries with every tsquery operator (& | ! <-> <N> :* weights),
websearch and plain queries, stop words, the search under OR and NOT,
ORDER BY with LIMIT, aggregates and joins. EXPLAIN names the path;
integrity_check verifies the inverted and forward indexes.

Usage: text_indexes.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import sys
import tempfile

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def rows(db, sql, params=()):
    return db.execute(sql, params)


def plan(db, sql, params=()):
    return rows(db, "EXPLAIN " + sql, params)[0][0]


WORDS = ("cat cats dog dogs running runner run fox foxes quick brown lazy jumped jumping over the a an of "
         "database databases index indexed indexing search searched text query queries fast faster slow "
         "table tables row rows zebra apple banana cherry café naïve straße 42 3.14 x-ray "
         "e-mail http://example.com/a.b user@example.org").split()
LEXEMES = ("cat dog run runner fox quick brown lazi jump databas index search text queri fast slow tabl row "
           "zebra appl banana cherri café x-ray 42").split()


class Twin:
    """The indexed table a and its unindexed copy z, written alike."""

    def __init__(self, dsadb, seed, variant):
        self.dsadb = dsadb
        self.db = dsadb.connect()
        self.rnd = random.Random(seed)
        self.seed = seed
        self.variant = variant
        self.next_id = 0
        for t in "az":
            if variant == "generated":
                self.db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, title TEXT, body TEXT, n INTEGER, "
                                "tsv TEXT GENERATED ALWAYS AS (to_tsvector('english', coalesce(title, '') "
                                "|| ' ' || coalesce(body, ''))) STORED)" % t)
            elif variant == "column":
                self.db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, title TEXT, body TEXT, n INTEGER, "
                                "tsv TSVECTOR)" % t)
            else:
                self.db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, title TEXT, body TEXT, n INTEGER)" % t)
        if variant == "column":
            self.vector = "tsv"
            self.db.execute("CREATE INDEX a_tsv ON a USING GIN (tsv)")
        elif variant == "generated":
            self.vector = "tsv"
            self.db.execute("CREATE INDEX a_tsv ON a USING GIN (tsv)")
        elif variant == "weighted":
            self.vector = "setweight(to_tsvector('english', title), 'A')"
            self.db.execute("CREATE INDEX a_fts ON a USING GIN (%s)" % self.vector)
        else:
            self.vector = "to_tsvector('english', body)"
            self.db.execute("CREATE INDEX a_fts ON a USING GIN (%s)" % self.vector)
        self.db.execute("CREATE INDEX a_n ON a (n)")

    def text(self):
        rnd = self.rnd
        if rnd.random() < 0.08:
            return None
        return " ".join(rnd.choice(WORDS) for _ in range(rnd.randint(0, 14)))

    def both(self, sql, params=()):
        for t in "az":
            self.db.execute(sql.replace("%s", t), params)

    def insert(self):
        self.next_id += 1
        self.both("INSERT INTO %s (id, title, body, n) VALUES (?, ?, ?, ?)",
                  (self.next_id, self.text(), self.text(), self.rnd.randint(0, 20)))
        self.vectors(self.next_id)

    def vectors(self, row_id):
        """The column variant's tsvectors, as an application keeps them:
        mostly to_tsvector of the text, now and then text that is none."""
        if self.variant != "column":
            return
        if self.rnd.random() < 0.03:
            self.both("UPDATE %s SET tsv = ? WHERE id = ?",
                      (self.rnd.choice(["Hello, world!", "cat dog", "'fox':2 'cat':1", ""]), row_id))
        else:
            self.both("UPDATE %s SET tsv = to_tsvector('english', coalesce(title, '') || ' ' || coalesce(body, '')) "
                      "WHERE id = ?", (row_id,))

    def compare(self, sql, params=(), ordered=False):
        got = {}
        for t in "az":
            try:
                got[t] = rows(self.db, sql.replace("%s", t), params)
            except Exception as e:  # both must fail alike
                got[t] = ("error", str(e))
        a, z = got["a"], got["z"]
        if not ordered and isinstance(a, list) and isinstance(z, list):
            a, z = sorted(a, key=repr), sorted(z, key=repr)
        check(a, z, (self.seed, self.variant, sql, params,
                     plan(self.db, sql.replace("%s", "a"), params) if isinstance(a, list) else ""))

    def query_text(self):
        rnd = self.rnd

        def term():
            word = rnd.choice(LEXEMES + ["the", "a"])
            if rnd.random() < 0.15:
                word = word[:max(1, len(word) - rnd.randint(0, 3))] + ":*"
            elif rnd.random() < 0.1:
                word += ":" + rnd.choice(["A", "B", "AB", "D"])
            return word

        def expr(depth):
            r = rnd.random()
            if depth > 2 or r < 0.35:
                return term()
            if r < 0.55:
                return "%s & %s" % (expr(depth + 1), expr(depth + 1))
            if r < 0.72:
                return "(%s | %s)" % (expr(depth + 1), expr(depth + 1))
            if r < 0.82:
                return "!%s" % expr(depth + 1)
            if r < 0.92:
                return "%s <-> %s" % (term(), term())
            return "%s <%d> %s" % (term(), rnd.randint(1, 3), term())
        return expr(0)

    def write(self):
        rnd = self.rnd
        act = rnd.random()
        if act < 0.25:
            self.insert()
        elif act < 0.45:
            row_id = rnd.randint(1, self.next_id + 1)
            self.both("UPDATE %s SET body = ?, title = ? WHERE id = ?", (self.text(), self.text(), row_id))
            self.vectors(row_id)
        elif act < 0.55:
            lo = rnd.randint(0, self.next_id)
            self.both("DELETE FROM %s WHERE id BETWEEN ? AND ?", (lo, lo + rnd.randint(0, 4)))
        elif act < 0.62:
            self.both("UPDATE %s SET n = n + 1 WHERE n = ?", (rnd.randint(0, 20),))
        elif act < 0.70:
            self.db.execute("BEGIN")
            for _ in range(rnd.randint(1, 4)):
                self.insert()
            self.both("UPDATE %s SET body = ? WHERE id %% 9 = ?" .replace("%%", "%"), (self.text(), rnd.randint(0, 8)))
            self.compare("SELECT id FROM %s WHERE " + self.vector + " @@ to_tsquery('english', ?)",
                         (self.query_text(),))
            if rnd.random() < 0.5:
                self.db.execute("SAVEPOINT s")
                self.both("DELETE FROM %s WHERE id %% 5 = ?" .replace("%%", "%"), (rnd.randint(0, 4),))
                self.db.execute(rnd.choice(["ROLLBACK TO SAVEPOINT s", "RELEASE SAVEPOINT s"]))
            self.db.execute(rnd.choice(["ROLLBACK", "COMMIT"]))
        elif act < 0.705:
            self.both("DELETE FROM %s WHERE " + self.vector + " @@ to_tsquery('english', ?)", (self.query_text(),))
        elif act < 0.715:
            self.both("UPDATE %s SET n = n + 1, body = coalesce(body, '') || ' zebra' WHERE " + self.vector +
                      " @@ to_tsquery('english', ?)", (self.query_text(),))
        elif act < 0.72:
            self.db.execute("VACUUM")
        elif act < 0.725:
            self.both("DELETE FROM %s")
        elif act < 0.73:
            self.reload()

    def reload(self):
        """Save, reload into a new connection: the index rebuilds from rows."""
        fd, path = tempfile.mkstemp(suffix=".snap")
        os.close(fd)
        try:
            self.db.save(path)
            self.db.close()
            self.db = self.dsadb.connect(load=path)
        finally:
            os.unlink(path)

    def query(self):
        rnd = self.rnd
        v = self.vector
        kind = rnd.randint(0, 9)
        q = self.query_text()
        if kind <= 2:
            self.compare("SELECT id FROM %s WHERE " + v + " @@ to_tsquery('english', ?)", (q,))
        elif kind == 3:
            self.compare("SELECT count(*) FROM %s WHERE " + v + " @@ to_tsquery('english', ?)", (q,))
        elif kind == 4:
            web = " ".join(rnd.choice(['"quick brown"', "cat", "-dog", "or", "fox", "zebra", "-the", "run*",
                                       '"lazy', "apple"]) for _ in range(rnd.randint(1, 4)))
            self.compare("SELECT id FROM %s WHERE " + v + " @@ websearch_to_tsquery('english', ?)", (web,))
        elif kind == 5:
            plain = " ".join(rnd.choice(WORDS) for _ in range(rnd.randint(1, 3)))
            self.compare("SELECT id FROM %s WHERE " + v + " @@ plainto_tsquery('english', ?)", (plain,))
        elif kind == 6:
            self.compare("SELECT id, n FROM %s WHERE " + v + " @@ to_tsquery('english', ?) ORDER BY id LIMIT 5",
                         (q,), True)
        elif kind == 7:
            self.compare("SELECT id FROM %s WHERE " + v + " @@ to_tsquery('english', ?) AND n < ?",
                         (q, rnd.randint(0, 20)))
        elif kind == 8:
            self.compare("SELECT id FROM %s WHERE " + v + " @@ to_tsquery('english', ?) OR n = ?",
                         (q, rnd.randint(0, 20)))
            self.compare("SELECT id FROM %s WHERE NOT (" + v + " @@ to_tsquery('english', ?))", (q,))
        else:
            qualified = "x.tsv" if v == "tsv" else v.replace("title)", "x.title)").replace("body)", "x.body)")
            self.compare("SELECT x.id, y.n FROM %s x JOIN %s y ON x.id = y.id + 1 WHERE " + qualified
                         + " @@ to_tsquery('english', ?)", (q,))


def random_rounds(dsadb, rounds):
    for seed in range(1, rounds + 1):
        for variant in ("expression", "generated", "weighted", "column"):
            twin = Twin(dsadb, seed, variant)
            for _ in range(250):
                twin.insert()
            for _ in range(120):
                twin.write()
                twin.query()
            twin.db.integrity_check()
            twin.db.close()


def plans(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT, n INTEGER)")
    db.execute("BEGIN")
    for i in range(1, 3001):
        db.execute("INSERT INTO d VALUES (?, ?, ?)",
                   (i, " ".join(WORDS[(i * k) % len(WORDS)] for k in (1, 7, 13)), i % 10))
    db.execute("COMMIT")
    db.execute("CREATE INDEX d_fts ON d USING GIN (to_tsvector('english', body))")
    db.execute("CREATE TABLE e AS SELECT * FROM d WITH DATA")
    v = "to_tsvector('english', body)"
    expect = [
        ("SELECT id FROM d WHERE " + v + " @@ to_tsquery('english', 'zebra')", "TEXT SEARCH USING INDEX d_fts"),
        ("SELECT count(*) FROM d WHERE " + v + " @@ to_tsquery('english', 'zebra & apple')",
         "TEXT SEARCH USING INDEX d_fts | AGGREGATE"),
        ("SELECT id FROM d WHERE " + v + " @@ websearch_to_tsquery('english', 'quick -fox')",
         "TEXT SEARCH USING INDEX d_fts"),
        ("SELECT id FROM d WHERE " + v + " @@ to_tsquery('english', 'cat') AND n = 3",
         "TEXT SEARCH USING INDEX d_fts"),
        ("SELECT id FROM d WHERE " + v + " @@ to_tsquery('english', 'cat') ORDER BY id LIMIT 3",
         "ADAPTIVE TEXT SEARCH USING INDEX d_fts OR PRIMARY KEY ORDER | TOP-N IN PRIMARY KEY ORDER"),
        # Another configuration's vectors are not the index's.
        ("SELECT id FROM d WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'cat')", "SCAN TABLE"),
        ("SELECT id FROM d WHERE " + v + " @@ to_tsquery('english', 'cat') OR n = 3", "SCAN TABLE"),
    ]
    for sql, want in expect:
        check(plan(db, sql), want, sql)
        check(sorted(rows(db, sql)), sorted(rows(db, sql.replace(" FROM d", " FROM e"))), sql)
    # A query that names no lexeme, or only excluded ones, reads every row.
    for q in ["!cat", "the", "!(cat & dog)"]:
        sql = "SELECT count(*) FROM %s WHERE " + v + " @@ to_tsquery('english', ?)"
        check(rows(db, sql % "d", (q,)), rows(db, sql % "e", (q,)), q)
    # NULL as the query keeps no row.
    check(rows(db, "SELECT count(*) FROM d WHERE " + v + " @@ to_tsquery('english', ?)", (None,)), [(0,)],
          "null query")
    db.integrity_check()
    db.close()


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    plans(dsadb)
    random_rounds(dsadb, rounds)
    print("text index checks passed:", CHECKS[0], "over", rounds, "rounds")


if __name__ == "__main__":
    main()
