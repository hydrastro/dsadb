#!/usr/bin/env python3
"""Index advice (dsadb_index_advice): the scans that an index would have
spared, noted per table, column and kind of condition, never acted on.

Random statements over a table without secondary indexes (equalities,
IN lists, ranges, BETWEEN, LIKE prefixes, conditions on two columns,
conditions on the key, which needs nothing, and conditions no index
could drive) must leave exactly the advice a model predicts: the
columns and kinds, each one's scans and rows read. Rows kept follow
ANALYZE's estimates; the saving is the scans' cost less an index's
probes and the rows kept, in the engines' units. An index created on a
column takes its advice out; UPDATE and DELETE are noted as SELECT is;
a joined table's condition and a small table are not; SET index_advice
= off notes nothing; pg_stat_reset() clears it; a quoted column is
quoted in the suggestion.

Usage: index_advice.py DSADB_MODULE.so [SEED] [STATEMENTS]
"""
import collections
import importlib.util
import random
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def advice(db):
    return {(r[2], r[3]): r for r in db.execute(
        "SELECT schemaname, relname, column_name, condition, scans, rows_read, rows_kept, saving, last_scan, "
        "suggestion FROM dsadb_index_advice WHERE relname = 'big'")}


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    statements = int(sys.argv[3]) if len(sys.argv) > 3 else 200
    rng = random.Random(seed)
    db = dsadb.connect()
    rows = 4000
    db.execute('CREATE TABLE big (id INTEGER PRIMARY KEY, g INTEGER, h INTEGER, v TEXT, "Odd" INTEGER)')
    db.execute("INSERT INTO big SELECT i, i %% 40, i %% 997, 'v' || i, i %% 7 FROM generate_series(1, %d) AS s(i)"
               % rows)
    db.execute("CREATE TABLE small (id INTEGER PRIMARY KEY, g INTEGER)")
    db.execute("INSERT INTO small SELECT i, i % 3 FROM generate_series(1, 50) AS s(i)")
    db.execute("ANALYZE")
    model = collections.Counter()
    shapes = [
        ("g = %d", [("g", "equality")]),
        ("h = %d", [("h", "equality")]),
        ("g IN (%d, 3, 5)", [("g", "in list")]),
        ("h < %d", [("h", "range")]),
        ("h BETWEEN %d AND 900", [("h", "range")]),
        ("v LIKE 'v1%d%%'", [("v", "prefix")]),
        ('"Odd" = %d', [("Odd", "equality")]),
        ("g = %d AND h > 100", [("g", "equality"), ("h", "range")]),
        ("id = %d", []),
        ("g + h = %d", []),
        ("v LIKE '%%%d'", []),
        ("g = %d OR h = 3", []),
    ]
    for _ in range(statements):
        cond, notes = rng.choice(shapes)
        cond = cond % rng.randint(0, 39)
        kind = rng.random()
        if kind < 0.7:
            db.execute("SELECT count(*) FROM big WHERE " + cond)
        elif kind < 0.85:
            db.execute("UPDATE big SET v = v WHERE " + cond)
        else:
            db.execute("BEGIN")
            db.execute("DELETE FROM big WHERE " + cond)
            db.execute("ROLLBACK")
        for note in notes:
            model[note] += 1
    got = advice(db)
    check(set(got) == set(model), ("the columns and conditions advised", sorted(got), sorted(model)))
    for key, scans in model.items():
        row = got[key]
        check(row[4] == scans and row[5] == scans * rows, ("scans and rows read", key, row, scans))
        check(0 <= row[6] <= row[5], ("rows kept", key, row))
        # A row read costs cost_row (100), a probe cost_probe (6400) and a
        # row an index hands over cost_index_row (360); an index that would
        # cost more than the scans it replaces saves nothing (0).
        saving = max(0, row[5] * 100 - (row[6] * 360 + scans * 6400 * (3 if key[1] == "in list" else 1)))
        check(abs(row[7] - saving) <= 720, ("the saving in the engines' units", key, row, saving))
        column = '"Odd"' if key[0] == "Odd" else key[0]
        check(row[9] == "CREATE INDEX ON public.big (%s)" % column and row[8] is not None, ("a suggestion", row))
    if ("g", "equality") in model:
        # About a fortieth of the rows per equality on g, by ANALYZE.
        row = got[("g", "equality")]
        check(abs(row[6] / row[4] - rows / 40) <= rows / 40 * 0.3, ("rows kept near the truth", row))
    # An index on a column takes its advice out; the rest stays.
    db.execute("CREATE INDEX big_g ON big (g)")
    after = advice(db)
    check(set(after) == {k for k in model if k[0] != "g"}, ("an index takes its column's advice out", sorted(after)))
    db.execute("DROP INDEX big_g")
    check(set(advice(db)) == set(model), "dropped, the advice is back")
    # A joined table's condition, a small table and the key are not noted.
    before = advice(db)
    db.execute("SELECT count(*) FROM small WHERE g = 1")
    db.execute("SELECT count(*) FROM small s JOIN big b ON b.id = s.id WHERE b.h = 4")
    check(advice(db) == before and not db.execute("SELECT * FROM dsadb_index_advice WHERE relname = 'small'"),
          "nothing for a small table or a joined table")
    # Off: nothing noted.
    db.execute("SET index_advice = off")
    db.execute("SELECT count(*) FROM big WHERE g = 1")
    check(advice(db) == before, "index_advice off")
    db.execute("RESET index_advice")
    db.execute("SELECT pg_stat_reset()")
    check(not db.execute("SELECT * FROM dsadb_index_advice"), "pg_stat_reset clears it")
    db.execute("SELECT count(*) FROM big WHERE g = 1")
    check(set(advice(db)) == {("g", "equality")}, "noted again")
    # Statistics are made for a condition an index would drive only: a scan
    # of others (Redis's DBSIZE: until IS NULL OR until > now) makes none.
    db.execute("CREATE TABLE fresh (id INTEGER PRIMARY KEY, g INTEGER, h INTEGER)")
    db.execute("INSERT INTO fresh SELECT i, i % 40, i % 997 FROM generate_series(1, 2000) AS s(i)")
    analyses = "SELECT autoanalyze_count FROM pg_stat_user_tables WHERE relname = 'fresh'"
    db.execute("SELECT count(*) FROM fresh WHERE g = 1 OR h = 3")
    db.execute("SELECT count(*) FROM fresh WHERE g + h = 4")
    check(db.execute(analyses) == [(0,)], ("no statistics for conditions no index drives", db.execute(analyses)))
    db.execute("SELECT count(*) FROM fresh WHERE g = 1")
    check(db.execute(analyses) == [(1,)], ("statistics for one it drives", db.execute(analyses)))
    print("index advice: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
