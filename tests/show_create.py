#!/usr/bin/env python3
"""SHOW CREATE TABLE and SHOW CREATE VIEW: the text makes the same object.

Random tables (column types, collations, defaults, NOT NULL, identity and
generated columns, primary keys, UNIQUE, CHECK and FOREIGN KEY constraints,
indexes, periods) are shown, dropped, made again from the text in a fresh
database, and shown again: the two texts are equal, and so are the
information_schema descriptions of both.

Usage: show_create.py DSADB_MODULE.so
"""
import importlib.util
import random
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TYPES = [
    ("INTEGER", ["0", "-7", "42"]), ("SMALLINT", ["3"]), ("BIGINT", ["9000000000"]),
    ("DECIMAL(9, 2)", ["1.50", "-0.25"]), ("DOUBLE PRECISION", ["2.5", "1e-3"]), ("BOOLEAN", ["TRUE", "FALSE"]),
    ("VARCHAR(20)", ["'x'", "'it''s'"]), ("CHAR(4)", ["'ab'"]), ("TEXT", ["''", "'long text'"]),
    ("DATE", ["DATE '2024-02-29'", "CURRENT_DATE"]), ("TIME(0)", ["TIME '10:20:30'"]),
    ("TIMESTAMP(3)", ["TIMESTAMP '2024-01-01 00:00:00.123'", "LOCALTIMESTAMP"]),
    ("TIMESTAMP(6) WITH TIME ZONE", ["CURRENT_TIMESTAMP"]), ("INTERVAL DAY TO SECOND(6)", []),
    ("INTERVAL YEAR TO MONTH", []), ("VARBINARY(8)", ["X'00FF'"]), ("BLOB", []), ("INTEGER ARRAY[4]", []),
]


def columns_of(db, name):
    return db.execute("SELECT column_name, data_type, character_maximum_length, numeric_precision, numeric_scale, "
                      "datetime_precision, is_nullable, column_default, is_identity, is_generated, "
                      "generation_expression, collation_name FROM information_schema.columns "
                      "WHERE table_name = ? ORDER BY ordinal_position", (name,))


def constraints_of(db, name):
    return db.execute("SELECT constraint_name, constraint_type FROM information_schema.table_constraints "
                      "WHERE table_name = ? ORDER BY 1", (name,))


def make_table(rng, name, parents):
    columns, constraints, types = [], [], {}
    count = rng.randint(1, 6)
    primary = None
    if rng.random() < 0.5:
        columns.append('"id" INTEGER PRIMARY KEY')
        primary = "id"
        types["id"] = "INTEGER"
    elif rng.random() < 0.3:
        columns.append('"id" INTEGER GENERATED %s AS IDENTITY' % rng.choice(["ALWAYS", "BY DEFAULT"]))
        types["id"] = "INTEGER"
    for i in range(count):
        kind, defaults = rng.choice(TYPES)
        col = "c%d" % i
        types[col] = kind
        text = '"%s" %s' % (col, kind)
        if kind.startswith(("VARCHAR", "CHAR", "TEXT")) and rng.random() < 0.3:
            text += " COLLATE %s" % rng.choice(["NOCASE", "NOACCENT", "RTRIM", "UNICODE"])
        if defaults and rng.random() < 0.5:
            text += " DEFAULT " + rng.choice(defaults)
        if rng.random() < 0.3:
            text += " NOT NULL"
        columns.append(text)
    numeric = [c for c, k in types.items() if k in ("INTEGER", "SMALLINT", "BIGINT", "DECIMAL(9, 2)") and c != "id"]
    if numeric and rng.random() < 0.4:
        source = rng.choice(numeric)
        columns.append('"g" BIGINT GENERATED ALWAYS AS (%s + 1)' % source)
    plain = [c for c, k in types.items() if not k.endswith("]") and k != "BLOB" and c != "id"]
    if plain and rng.random() < 0.5:
        picked = rng.sample(plain, min(len(plain), rng.randint(1, 2)))
        constraints.append("CONSTRAINT \"%s_u\" UNIQUE%s (%s)" % (
            name, rng.choice(["", " NULLS NOT DISTINCT"]), ", ".join('"%s"' % c for c in picked)))
    if numeric and rng.random() < 0.5:
        constraints.append("CONSTRAINT \"%s_ck\" CHECK (%s IS NULL OR %s > -1000)" % (
            name, numeric[0], numeric[0]))
    ints = [c for c, k in types.items() if k == "INTEGER" and c != "id"]
    if parents and ints and rng.random() < 0.6:
        parent = rng.choice(parents)
        constraints.append("CONSTRAINT \"%s_fk\" FOREIGN KEY (\"%s\") REFERENCES \"%s\" (\"id\")%s%s" % (
            name, ints[0], parent, rng.choice(["", " ON DELETE CASCADE", " ON DELETE SET NULL"]),
            rng.choice(["", " ON UPDATE RESTRICT", " DEFERRABLE INITIALLY DEFERRED"])))
    statements = ["CREATE TABLE \"%s\" (%s)" % (name, ", ".join(columns + constraints))]
    if plain and rng.random() < 0.5:
        statements.append("CREATE INDEX \"%s_ix\" ON \"%s\" (\"%s\")" % (name, name, rng.choice(plain)))
    return statements, primary is not None


def show(db, name):
    rows = db.execute("SHOW CREATE TABLE \"%s\"" % name)
    assert len(rows) == 1 and rows[0][0] == name, rows
    return rows[0][1]


def replay(db, text):
    for statement in text.split(";\n"):
        db.execute(statement)


def rounds(dsadb, count):
    rng = random.Random(41)
    checks = 0
    for round_number in range(count):
        db = dsadb.connect()
        names, parents = [], []
        for k in range(rng.randint(1, 4)):
            name = "t%d" % k
            statements, keyed = make_table(rng, name, parents)
            try:
                for statement in statements:
                    db.execute(statement)
            except dsadb.Error as e:
                # A random default or generated column may not suit its
                # column; such tables are skipped.
                db.execute("DROP TABLE IF EXISTS \"%s\" CASCADE" % name)
                continue
            names.append(name)
            if keyed:
                parents.append(name)
        texts = {name: show(db, name) for name in names}
        described = {name: (columns_of(db, name), constraints_of(db, name)) for name in names}
        again = dsadb.connect()
        for name in names:
            try:
                replay(again, texts[name])
            except dsadb.Error as e:
                raise AssertionError((texts[name], str(e)))
        for name in names:
            assert show(again, name) == texts[name], (texts[name], show(again, name))
            assert (columns_of(again, name), constraints_of(again, name)) == described[name], name
            checks += 2
    return checks


def fixed(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE emp (id INTEGER PRIMARY KEY, name VARCHAR(20) NOT NULL, "
               "valid_from DATE NOT NULL, valid_to DATE NOT NULL, PERIOD FOR valid (valid_from, valid_to), "
               "UNIQUE (name, valid WITHOUT OVERLAPS))")
    db.execute("CREATE TABLE hist (id INTEGER PRIMARY KEY, v INTEGER, "
               "s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, e TIMESTAMP(6) GENERATED ALWAYS AS ROW END, "
               "PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING")
    db.execute("CREATE SCHEMA app")
    db.execute("CREATE DOMAIN app.pos AS INTEGER CHECK (VALUE > 0)")
    db.execute("CREATE TABLE app.box (n app.pos, m INTEGER CHECK (m < 5) NOT ENFORCED)")
    db.execute("CREATE UNIQUE INDEX box_n ON app.box (n)")
    db.execute("CREATE VIEW app.v AS SELECT n FROM app.box WHERE n > 1")
    texts = [show(db, "emp"), show(db, "hist"), db.execute("SHOW CREATE TABLE app.box")[0][1]]
    view = db.execute("SHOW CREATE VIEW app.v")
    assert view == [("v", 'CREATE VIEW "app"."v" AS SELECT n FROM app.box WHERE n > 1')], view
    again = dsadb.connect()
    again.execute("CREATE SCHEMA app")
    again.execute("CREATE DOMAIN app.pos AS INTEGER CHECK (VALUE > 0)")
    for text in texts:
        replay(again, text)
    assert [show(again, "emp"), show(again, "hist"), again.execute("SHOW CREATE TABLE app.box")[0][1]] == texts
    assert "WITH SYSTEM VERSIONING" in texts[1] and "PERIOD FOR \"valid\"" in texts[0], texts
    assert "NOT ENFORCED" in texts[2] and "\"app\".\"pos\"" in texts[2], texts
    for sql in ["SHOW CREATE TABLE nothing", "SHOW CREATE VIEW emp", "SHOW CREATE TABLE app.v"]:
        try:
            db.execute(sql)
        except dsadb.Error:
            continue
        raise AssertionError(sql)
    return 8


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 150
    checks = fixed(dsadb) + rounds(dsadb, count)
    print("SHOW CREATE checks passed: %d (tables made again from their text)" % checks)


if __name__ == "__main__":
    main()
