#!/usr/bin/env python3
"""Random schema histories with constraints survive the log and checkpoints.

Each round evolves a live database: tables are created with and without
foreign keys, constraints are added and dropped, tables renamed, columns
added and dropped, rows written, all in random transactions that end in
COMMIT or ROLLBACK. At random points the database is closed and opened
again (sometimes after CHECKPOINT); its catalog views, every row and the
integrity check must be exactly as before, and a referencing insert that
should fail still fails. This exercises the log records for ADD/DROP
CONSTRAINT and the parent names and column places that CREATE TABLE and
ADD FOREIGN KEY records carry when later statements of the same
transaction rename the parent or drop its columns."""
import ctypes as C
import os
import random
import shutil
import sys
import tempfile

from windows import Engine

CATALOG = [
    "SELECT table_name, column_name, ordinal_position, data_type, is_nullable, column_default "
    "FROM information_schema.columns ORDER BY table_name, ordinal_position",
    "SELECT constraint_name, table_name, constraint_type FROM information_schema.table_constraints "
    "ORDER BY table_name, constraint_name",
    "SELECT constraint_name, table_name, column_name, ordinal_position, position_in_unique_constraint "
    "FROM information_schema.key_column_usage ORDER BY table_name, constraint_name, ordinal_position",
    "SELECT constraint_name, unique_constraint_name, match_option, update_rule, delete_rule "
    "FROM information_schema.referential_constraints ORDER BY constraint_name",
    "SELECT constraint_name, check_clause FROM information_schema.check_constraints ORDER BY constraint_name",
    "SELECT table_name, index_name, is_unique, column_name, ordinal_position FROM information_schema.indexes "
    "ORDER BY index_name, ordinal_position",
]
ACTIONS = ["NO ACTION", "CASCADE", "SET NULL", "RESTRICT"]


class LiveEngine(Engine):
    def __init__(self, library, path):
        Engine.__init__(self, library)
        lib = self.lib
        lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
        lib.db_open_live.restype = C.c_int
        lib.db_integrity_check.argtypes = [C.c_void_p]
        lib.db_integrity_check.restype = C.c_int
        assert lib.db_close(self.db) == 0
        self.path = path
        self.open()

    def open(self):
        self.db = C.c_void_p()
        status = self.lib.db_open_live(None, self.path.encode(), C.byref(self.db))
        assert status == 0, status

    def close(self):
        assert self.lib.db_close(self.db) == 0

    def check(self):
        return self.lib.db_integrity_check(self.db)


def tables(engine):
    return [r[0] for r in engine.run("SELECT table_name FROM information_schema.tables ORDER BY 1")]


def columns(engine, table):
    return [r[0] for r in engine.run(
        "SELECT column_name FROM information_schema.columns WHERE table_name = '%s' "
        "ORDER BY ordinal_position" % table)]


def constraints(engine, table):
    return [r[0] for r in engine.run(
        "SELECT constraint_name FROM information_schema.table_constraints WHERE table_name = '%s' "
        "AND constraint_type <> 'PRIMARY KEY'" % table)]


def unique_columns(engine, table):
    return [r[0] for r in engine.run(
        "SELECT k.column_name FROM information_schema.key_column_usage k JOIN "
        "information_schema.table_constraints c USING (constraint_name) WHERE c.table_name = '%s' "
        "AND c.constraint_type = 'UNIQUE' AND (SELECT COUNT(*) FROM information_schema.key_column_usage k2 "
        "WHERE k2.constraint_name = k.constraint_name) = 1" % table)]


def scenario(rng, engine, counter):
    """In one transaction: reference a parent, then rename it or drop one of
    its columns before the referenced key."""
    names = tables(engine)
    if not names:
        return []
    parent = rng.choice(names)
    keys = unique_columns(engine, parent) + ["id"]
    key = rng.choice(keys)
    out = []
    if rng.random() < 0.5:
        counter[0] += 1
        child = "t%d" % counter[0]
        out.append("CREATE TABLE %s(a INT, b INT, k INT REFERENCES %s(%s) ON UPDATE CASCADE, id INT PRIMARY KEY)"
                   % (child, parent, key))
        column = "k"
    else:
        child = rng.choice(names)
        cols = [c for c in columns(engine, child) if c != "id"]
        if not cols:
            return []
        column = rng.choice(cols)
        out.append("ALTER TABLE %s ADD FOREIGN KEY (%s) REFERENCES %s(%s)" % (child, column, parent, key))
    before = [c for c in columns(engine, parent) if c != key and c != "id"]
    position = columns(engine, parent).index(key) if key in columns(engine, parent) else 0
    droppable = [c for c in before if columns(engine, parent).index(c) < position]
    for _ in range(rng.randint(1, 3)):
        if droppable and rng.random() < 0.6:
            out.append("ALTER TABLE %s DROP COLUMN %s" % (parent, droppable.pop(rng.randrange(len(droppable)))))
        else:
            counter[0] += 1
            out.append("ALTER TABLE %s RENAME TO t%d" % (parent, counter[0]))
            parent = "t%d" % counter[0]
    out.append("INSERT INTO %s (id, %s) VALUES (%d, NULL)" % (child, column, rng.randint(50, 60)))
    return out


def fingerprint(engine):
    state = [engine.run(q) for q in CATALOG]
    for t in tables(engine):
        state.append((t, engine.run('SELECT * FROM "%s" ORDER BY id' % t)))
    return state


def statement(rng, engine, counter):
    names = tables(engine)
    roll = rng.random()
    if not names or roll < 0.08:
        counter[0] += 1
        name = "t%d" % counter[0]
        ref = ""
        if names and rng.random() < 0.6:
            ref = " REFERENCES %s ON DELETE %s" % (rng.choice(names), rng.choice(ACTIONS))
            keys = unique_columns(engine, ref.split()[1])
            if keys and rng.random() < 0.5:
                ref = ref.replace(" ON", "(%s) ON" % rng.choice(keys), 1)
        return "CREATE TABLE %s(a INT, b INT%s, c INT, id INT PRIMARY KEY)" % (name, ref)
    t = rng.choice(names)
    cols = [c for c in columns(engine, t) if c != "id"]
    if roll < 0.40:
        values = ", ".join(str(rng.randint(1, 6)) if rng.random() > 0.15 else "NULL" for _ in cols)
        return "INSERT INTO %s VALUES (%d%s)" % (t, rng.randint(1, 9), ", " + values if values else "")
    if roll < 0.48 and cols:
        return "UPDATE %s SET %s = %d WHERE id = %d" % (t, rng.choice(cols), rng.randint(1, 6), rng.randint(1, 9))
    if roll < 0.54:
        return "DELETE FROM %s WHERE id = %d" % (t, rng.randint(1, 9))
    if roll < 0.62 and cols:
        return "ALTER TABLE %s ADD CHECK (%s < %d)" % (t, rng.choice(cols), rng.randint(3, 8))
    if roll < 0.68 and cols:
        picked = rng.sample(cols, min(len(cols), rng.randint(1, 2)))
        return "ALTER TABLE %s ADD UNIQUE (%s)" % (t, ", ".join(picked))
    if roll < 0.78 and cols:
        parent = rng.choice(names)
        return "ALTER TABLE %s ADD FOREIGN KEY (%s) REFERENCES %s ON DELETE %s ON UPDATE %s" % (
            t, rng.choice(cols), parent, rng.choice(ACTIONS), rng.choice(ACTIONS))
    if roll < 0.86:
        present = constraints(engine, t)
        if present:
            return "ALTER TABLE %s DROP CONSTRAINT %s" % (t, rng.choice(present))
        return "ALTER TABLE %s DROP CONSTRAINT IF EXISTS nothing" % t
    if roll < 0.88:
        indexes = [r[0] for r in engine.run(
            "SELECT DISTINCT index_name FROM information_schema.indexes WHERE table_name = '%s'" % t)]
        if indexes and rng.random() < 0.4:
            return "DROP INDEX %s" % rng.choice(indexes)
        picked = rng.sample(cols, min(len(cols), rng.randint(1, 2))) if cols else ["id"]
        counter[0] += 1
        return "CREATE %sINDEX i%d ON %s (%s)" % ("UNIQUE " if rng.random() < 0.2 else "", counter[0], t,
                                               ", ".join(picked))
    if roll < 0.90:
        counter[0] += 1
        return "ALTER TABLE %s RENAME TO t%d" % (t, counter[0])
    if roll < 0.94 and cols:
        return "ALTER TABLE %s DROP COLUMN %s" % (t, rng.choice(cols))
    if roll < 0.97:
        counter[0] += 1
        return "ALTER TABLE %s ADD COLUMN x%d INT DEFAULT %d" % (t, counter[0], rng.randint(1, 3))
    return "DROP TABLE %s" % t


def probe(engine):
    """Every foreign key still refuses a key its parent lacks (a row that
    references its own table may satisfy itself, so those are skipped)."""
    for name, table, column in engine.run(
            "SELECT k.constraint_name, k.table_name, k.column_name FROM information_schema.key_column_usage k "
            "JOIN information_schema.referential_constraints r USING (constraint_name) "
            "WHERE NOT EXISTS (SELECT 1 FROM information_schema.key_column_usage p "
            "WHERE p.constraint_name = r.unique_constraint_name AND p.table_name = k.table_name) "
            "AND r.unique_constraint_name <> k.table_name || '_pkey'"):
        engine.run("BEGIN")
        result = engine.run('INSERT INTO "%s" (id, "%s") VALUES (100, 999)' % (table, column))
        engine.run("ROLLBACK")
        assert isinstance(result, tuple) and result[1] == -8, (name, table, column, result)


def main(library):
    rng = random.Random(20261212)
    applied = reopened = 0
    shifted = [0]
    for round_ in range(40):
        path = tempfile.mkdtemp(prefix="dsadb-constraint-log-")
        try:
            engine = LiveEngine(library, path)
            counter = [0]
            for _ in range(12):
                in_transaction = rng.random() < 0.6
                if in_transaction:
                    assert engine.run("BEGIN") == []
                for _ in range(rng.randint(1, 8)):
                    sql = statement(rng, engine, counter)
                    result = engine.run(sql)
                    if result == []:
                        applied += 1
                if in_transaction and rng.random() < 0.5:
                    for sql in scenario(rng, engine, counter):
                        result = engine.run(sql)
                        if result == []:
                            applied += 1
                            if sql.startswith("ALTER TABLE") and ("RENAME" in sql or "DROP COLUMN" in sql):
                                shifted[0] += 1
                if in_transaction:
                    assert engine.run(rng.choice(["COMMIT", "COMMIT", "ROLLBACK"])) == []
                if rng.random() < 0.4:
                    if rng.random() < 0.3:
                        assert engine.run("CHECKPOINT") == []
                    before = fingerprint(engine)
                    engine.close()
                    engine.open()
                    reopened += 1
                    assert engine.check() == 0, round_
                    after = fingerprint(engine)
                    assert before == after, (round_, before, after)
                    probe(engine)
            engine.close()
        finally:
            shutil.rmtree(path)
    print("constraint log rounds passed: %d statements applied, %d parent renames or column drops "
          "after a reference in the same transaction, %d reopens" % (applied, shifted[0], reopened))


if __name__ == "__main__":
    main(os.path.abspath(sys.argv[1]))
