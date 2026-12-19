#!/usr/bin/env python3
"""Ledger tables (ledger.c) against a model.

Each seed makes ledger tables of random column types and adds random
rows, in transactions that commit or roll back, between statements a
ledger table must refuse (each with 42809, changing nothing) and
nullable columns added later. The model keeps each table's rows in the
order they were committed and computes the hash the documentation
gives: dsadb_ledger and dsadb_ledger_digest must agree with it, rows and
the digest's own hash included, and every digest taken along the way
must verify while the tables only grow, a renamed table included.

Then copies of the database are made from the model with one table's
rows tampered with (a cell changed, a row removed, a row put between
others, two rows swapped, all within what a digest counted): the digest
must fail against each, naming that table, and pass against a copy with
rows added after what it counted. Digests edited (a table's hash or
rows, the digest's own hash) must fail too.

Last, the paths a ledger must survive: a file database reopened and a
dump of it restored elsewhere keep the hashes, and a session that added
ledger rows keeps the database until its transaction ends.

    python3 tests/ledger.py MODULE CLI LIBRARY [SEEDS] [FIRST]
"""
import ctypes
import datetime
import decimal
import hashlib
import importlib.util
import json
import os
import random
import struct
import subprocess
import sys
import tempfile

D = decimal.Decimal


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# ---- column types: a value's SQL literal and its cell as snapshots store it

def text_value(rng, limit=None):
    alphabet = "abcxyz '\"\\%_-0123é€😀\t"
    n = rng.randint(0, limit if limit else 14)
    return "".join(rng.choice(alphabet) for _ in range(n))


TYPES = {
    "INTEGER": (lambda rng: rng.randint(-2 ** 31, 2 ** 31 - 1),
                str, lambda v: struct.pack("<i", v)),
    "SMALLINT": (lambda rng: rng.randint(-32768, 32767),
                 str, lambda v: struct.pack("<h", v)),
    "BIGINT": (lambda rng: rng.randint(-2 ** 62, 2 ** 62),
               str, lambda v: struct.pack("<q", v)),
    "TEXT": (lambda rng: text_value(rng),
             lambda v: "'" + v.replace("'", "''") + "'",
             lambda v: struct.pack("<I", len(v.encode())) + v.encode()),
    "VARCHAR(12)": (lambda rng: text_value(rng, 12),
                    lambda v: "'" + v.replace("'", "''") + "'",
                    lambda v: struct.pack("<I", len(v.encode())) + v.encode()),
    "BOOLEAN": (lambda rng: rng.random() < 0.5,
                lambda v: "TRUE" if v else "FALSE", lambda v: bytes([1 if v else 0])),
    "DOUBLE PRECISION": (lambda rng: rng.randint(-10 ** 9, 10 ** 9) / 2 ** rng.randint(0, 12),
                         lambda v: "CAST('%r' AS DOUBLE PRECISION)" % v, lambda v: struct.pack("<d", v)),
    "DECIMAL(9,2)": (lambda rng: D(rng.randint(-10 ** 9 + 1, 10 ** 9 - 1)).scaleb(-2),
                     lambda v: format(v, "f"), None),
    "DECIMAL(18,4)": (lambda rng: D(rng.randint(-10 ** 18 + 1, 10 ** 18 - 1)).scaleb(-4),
                      lambda v: format(v, "f"), None),
    "DATE": (lambda rng: datetime.date(1900, 1, 1) + datetime.timedelta(days=rng.randint(0, 73000)),
             lambda v: "DATE '%s'" % v.isoformat(), lambda v: struct.pack("<I", v.toordinal() - 1)),
}


def decimal_cell(v, precision, scale):
    coefficient = int(v.scaleb(scale))
    digits = abs(coefficient)
    pairs = bytearray()
    for _ in range((precision + 1) // 2):
        pairs.append(digits % 100)
        digits //= 100
    assert digits == 0
    return bytes([1 if coefficient < 0 else 0]) + bytes(pairs)


def cell(kind, v):
    if v is None:
        return b"\x00"
    if kind.startswith("DECIMAL"):
        precision, scale = (int(x) for x in kind[8:-1].split(","))
        return b"\x01" + decimal_cell(v, precision, scale)
    return b"\x01" + TYPES[kind][2](v)


def literal(kind, v):
    return "NULL" if v is None else TYPES[kind][1](v)


# ---- the model --------------------------------------------------------------

class Table:
    def __init__(self, name, number, columns, keyed):
        self.name, self.number, self.keyed = name, number, keyed
        self.columns = list(columns)        # [(name, kind)]
        self.rows = []                      # committed, in order

    def encode(self, row):
        cells = [cell(kind, v) for (_, kind), v in zip(self.columns, row)]
        while cells and cells[-1] == b"\x00":
            cells.pop()
        body = b"".join(cells)
        return struct.pack(">I", len(body)) + body

    def hash(self, rows=None):
        h = hashlib.sha256(b"dsadb ledger 1\n")
        for row in self.rows[:rows] if rows is not None else self.rows:
            h.update(self.encode(row))
        return h.hexdigest()


def digest_hash(entries):
    h = hashlib.sha256(b"dsadb ledger digest 1\n")
    for e in sorted(entries, key=lambda e: (e["schema"].encode(), e["table"].encode())):
        h.update(struct.pack(">Q", e["id"]))
        for name in (e["schema"], e["table"]):
            h.update(struct.pack(">I", len(name.encode())) + name.encode())
        h.update(struct.pack(">Q", e["rows"]) + bytes.fromhex(e["hash"]))
    return h.hexdigest()


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, got, want, what):
        self.count += 1
        if got != want:
            raise AssertionError("%s: got %r, want %r" % (what, got, want))


def failure(db, sql, params=()):
    try:
        db.execute(sql, params) if params else db.execute(sql)
    except Exception as exc:
        return getattr(exc, "sqlstate", "?"), str(exc)
    return None


def random_row(rng, table, keys):
    row = []
    for i, (_, kind) in enumerate(table.columns):
        if i == 0 and table.keyed:
            k = rng.randint(1, 10 ** 6)
            while k in keys:
                k = rng.randint(1, 10 ** 6)
            keys.add(k)
            row.append(k)
        elif rng.random() < 0.2:
            row.append(None)
        else:
            row.append(TYPES[kind][0](rng))
    return row


def insert_sql(table, rows):
    names = ", ".join('"%s"' % c for c, _ in table.columns)
    values = ", ".join("(" + ", ".join(literal(kind, v) for (_, kind), v in zip(table.columns, row)) + ")"
                       for row in rows)
    return 'INSERT INTO "%s" (%s) VALUES %s' % (table.name, names, values)


def create_sql(table):
    parts = []
    for i, (name, kind) in enumerate(table.columns):
        parts.append('"%s" %s%s' % (name, kind, " PRIMARY KEY" if i == 0 and table.keyed else ""))
    return 'CREATE TABLE "%s" (%s) WITH (ledger = on)' % (table.name, ", ".join(parts))


class Run:
    def __init__(self, dsadb, rng, checks):
        self.dsadb, self.rng, self.checks = dsadb, rng, checks
        self.db = dsadb.connect()
        self.tables = []
        self.keys = {}
        self.digests = []                   # (text, {number: (rows, hash)})
        self.number = 0
        self.renames = 0

    def refuse(self, sql, state, what, params=()):
        got = failure(self.db, sql, params)
        self.checks.eq(got and got[0], state, what + ": " + sql[:80])
        return got

    def create(self):
        rng = self.rng
        keyed = rng.random() < 0.5
        kinds = list(TYPES)
        columns = [("k", "INTEGER")] if keyed else []
        for i in range(rng.randint(1, 5)):
            columns.append(("c%d" % i, rng.choice(kinds)))
        self.number += 1
        t = Table("t%d" % self.number, self.number, columns, keyed)
        self.db.execute(create_sql(t))
        self.tables.append(t)
        self.keys[t.number] = set()

    def insert(self, t, count):
        rows = [random_row(self.rng, t, self.keys[t.number]) for _ in range(count)]
        self.db.execute(insert_sql(t, rows))
        return rows

    def transaction(self):
        rng = self.rng
        self.db.execute("BEGIN")
        added = []
        for _ in range(rng.randint(1, 3)):
            t = rng.choice(self.tables)
            added.append((t, self.insert(t, rng.randint(1, 3))))
        if rng.random() < 0.3:
            self.db.execute("SAVEPOINT s")
            t = rng.choice(self.tables)
            rows = self.insert(t, rng.randint(1, 2))
            self.db.execute("ROLLBACK TO s")
            for row in rows:
                if t.keyed:
                    self.keys[t.number].discard(row[0])
        if rng.random() < 0.2:
            self.refuse("SELECT dsadb_ledger_digest()", "25001", "a digest beside uncommitted ledger rows")
        if rng.random() < 0.7:
            self.db.execute("COMMIT")
            for t, rows in added:
                t.rows.extend(rows)
        else:
            self.db.execute("ROLLBACK")
            for t, rows in added:
                for row in rows:
                    if t.keyed:
                        self.keys[t.number].discard(row[0])

    def refused(self):
        rng, t = self.rng, self.rng.choice(self.tables)
        before = t.hash()
        column = rng.choice(t.columns)[0]
        choices = [
            'UPDATE "%s" SET "%s" = "%s"' % (t.name, column, column),
            'DELETE FROM "%s" WHERE TRUE' % t.name,
            'TRUNCATE "%s"' % t.name,
            'ALTER TABLE "%s" ALTER COLUMN "%s" TYPE TEXT' % (t.name, column),
            'ALTER TABLE "%s" ADD COLUMN x%d INTEGER DEFAULT 1' % (t.name, rng.randint(0, 99)),
            'ALTER TABLE "%s" ADD COLUMN x%d INTEGER NOT NULL' % (t.name, rng.randint(0, 99)),
            'ALTER TABLE "%s" SET (ledger = off)' % t.name,
        ]
        if len(t.columns) > 1:
            choices.append('ALTER TABLE "%s" DROP COLUMN "%s"' % (t.name, t.columns[-1][0]))
        if t.keyed and t.rows:
            row = rng.choice(t.rows)
            choices.append('INSERT INTO "%s" (k) VALUES (%d) ON CONFLICT (k) DO UPDATE SET k = excluded.k'
                           % (t.name, row[0]))
        sql = rng.choice(choices)
        self.refuse(sql, "42809", "refused")
        # Changes that only meet a ledger row as they run fail as they end.
        if t.rows:
            self.refuse('MERGE INTO "%s" USING (VALUES (1)) AS s(x) ON TRUE WHEN MATCHED THEN DELETE' % t.name,
                        "42809", "MERGE")
            self.refuse('CREATE TRIGGER purge AFTER INSERT ON events FOR EACH ROW DELETE FROM "%s"' % t.name,
                        "42809", "a trigger deleting from a ledger table")
        else:
            self.db.execute('MERGE INTO "%s" USING (VALUES (1)) AS s(x) ON TRUE WHEN MATCHED THEN DELETE'
                            % t.name)
        self.checks.eq(t.hash(), before, "unchanged")

    def add_column(self):
        t = self.rng.choice(self.tables)
        if len(t.columns) >= 12:
            return
        name, kind = "a%d" % len(t.columns), self.rng.choice(list(TYPES))
        self.db.execute('ALTER TABLE "%s" ADD COLUMN "%s" %s' % (t.name, name, kind))
        t.columns.append((name, kind))
        for row in t.rows:
            row.append(None)

    def expression_index(self):
        t = self.rng.choice(self.tables)
        self.db.execute('CREATE INDEX ON "%s" (("%s" IS NULL))' % (t.name, self.rng.choice(t.columns)[0]))

    def rename(self):
        t = self.rng.choice(self.tables)
        self.renames += 1
        new = "r%d_%s" % (self.renames, t.name)
        self.db.execute('ALTER TABLE "%s" RENAME TO "%s"' % (t.name, new))
        t.name = new

    def expected(self):
        return sorted(({"id": t.number, "schema": "public", "table": t.name, "rows": len(t.rows),
                        "hash": t.hash()} for t in self.tables), key=lambda e: e["table"].encode())

    def compare(self):
        rows = self.db.execute("SELECT ledger_id, schemaname, relname, rows, hash FROM dsadb_ledger")
        self.checks.eq([dict(zip(("id", "schema", "table", "rows", "hash"), r)) for r in rows],
                       self.expected(), "dsadb_ledger")
        for t in self.tables:
            self.checks.eq(self.db.execute('SELECT count(*) FROM "%s"' % t.name)[0][0], len(t.rows), "rows")

    def digest(self):
        text = self.db.execute("SELECT dsadb_ledger_digest()")[0][0]
        parsed = json.loads(text)
        want = self.expected()
        self.checks.eq(parsed["tables"], want, "digest tables")
        self.checks.eq(parsed["hash"], digest_hash(want), "digest hash")
        self.digests.append((text, {t.number: (len(t.rows), t.hash()) for t in self.tables}))

    def verify(self):
        text, counted = self.rng.choice(self.digests)
        got = self.db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0]
        self.checks.eq(got, sum(rows for rows, _ in counted.values()), "verified rows")

    def step(self):
        r = self.rng.random()
        if r < 0.30:
            t = self.rng.choice(self.tables)
            t.rows.extend(self.insert(t, self.rng.randint(1, 4)))
        elif r < 0.45:
            self.transaction()
        elif r < 0.55:
            self.refused()
        elif r < 0.60:
            self.add_column()
        elif r < 0.63:
            self.expression_index()
        elif r < 0.66:
            self.rename()
        elif r < 0.70 and len(self.tables) < 4:
            self.create()
        elif r < 0.82:
            self.digest()
        elif r < 0.92 and self.digests:
            self.verify()
        else:
            self.compare()


def copy_database(dsadb, run, tables_rows, skip=None):
    """A database holding tables_rows for each of run's tables, created in
    the same order (so with the same numbers)."""
    db = dsadb.connect()
    for t in run.tables:
        if t is skip:
            # Its number taken, then left by DROP.
            db.execute('CREATE TABLE "gap%d" (x INTEGER) WITH (ledger = on)' % t.number)
            db.execute('DROP TABLE "gap%d"' % t.number)
            continue
        db.execute(create_sql(t))
        rows = tables_rows[t.number]
        for i in range(0, len(rows), 50):
            db.execute(insert_sql(t, rows[i:i + 50]))
    return db


def different(rng, kind, v):
    for _ in range(100):
        w = None if (v is not None and rng.random() < 0.3) else TYPES[kind][0](rng)
        if cell(kind, w) != cell(kind, v):
            return w
    raise AssertionError("no different value")


def tamper(dsadb, run, checks):
    rng = run.rng
    text, counted = run.digests[-1]
    candidates = [t for t in run.tables if counted.get(t.number, (0, ""))[0] > 0]
    if not candidates:
        return
    t = rng.choice(candidates)
    n = counted[t.number][0]
    base = {x.number: [list(r) for r in x.rows] for x in run.tables}
    kinds = ["change", "remove", "between", "append", "none", "gone"]
    if n >= 2:
        kinds.append("swap")
    for kind in kinds:
        rows = {k: [list(r) for r in v] for k, v in base.items()}
        mine = rows[t.number]
        skip = None
        if kind == "change":
            i = rng.randrange(n)
            choices = [c for c in range(len(t.columns)) if not (c == 0 and t.keyed)]
            if not choices:
                continue
            c = rng.choice(choices)
            mine[i][c] = different(rng, t.columns[c][1], mine[i][c])
        elif kind == "remove":
            del mine[rng.randrange(n)]
        elif kind == "between":
            keys = {r[0] for r in mine} if t.keyed else set()
            mine.insert(rng.randrange(n), random_row(rng, t, keys))
        elif kind == "swap":
            pairs = [(i, j) for i in range(n) for j in range(i + 1, n) if t.encode(mine[i]) != t.encode(mine[j])]
            if not pairs:
                continue
            i, j = rng.choice(pairs)
            mine[i], mine[j] = mine[j], mine[i]
        elif kind == "append":
            keys = {r[0] for r in mine} if t.keyed else set()
            mine.extend(random_row(rng, t, keys) for _ in range(rng.randint(1, 3)))
        elif kind == "gone":
            skip = t
        db = copy_database(dsadb, run, rows, skip)
        got = failure(db, "SELECT dsadb_ledger_verify(?)", (text,))
        if kind in ("append", "none"):
            checks.eq(got, None, "untouched copy verifies")
        else:
            checks.eq(got and got[0], "XX001", "tampered copy (%s) fails" % kind)
            checks.eq(t.name in got[1], True, "the failure names the table: %s" % got[1])
        db.close()
    # The digest edited.
    parsed = json.loads(text)
    entry = next(e for e in parsed["tables"] if e["id"] == t.number)
    flipped = "0" if entry["hash"][0] != "0" else "1"
    entry["hash"] = flipped + entry["hash"][1:]
    got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (json.dumps(parsed),))
    checks.eq(got and "digest's hash" in got[1], True, "an edited digest fails its own hash")
    del parsed["hash"]
    got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (json.dumps(parsed),))
    checks.eq(got and got[0], "XX001", "an edited table hash fails")
    parsed = json.loads(text)
    del parsed["hash"]
    entry = next(e for e in parsed["tables"] if e["id"] == t.number)
    entry["rows"] -= 1
    got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (json.dumps(parsed),))
    checks.eq(got and got[0], "XX001", "an edited row count fails")
    for bad in ("", "{}", "[]", '{"tables": [{"table": "x"}]}', text[:-1], text + "x"):
        got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (bad,))
        checks.eq(got and got[0], "22P02", "not a digest: %r" % bad[:20])


def persistence(dsadb, run, cli, checks):
    with tempfile.TemporaryDirectory(prefix="dsadb-ledger-") as work:
        first, second = os.path.join(work, "first"), os.path.join(work, "second")
        with dsadb.connect(live=first) as db:
            for t in run.tables:
                db.execute(create_sql(t))
                for i in range(0, len(t.rows), 50):
                    db.execute(insert_sql(t, t.rows[i:i + 50]))
            text = db.execute("SELECT dsadb_ledger_digest()")[0][0]
        want = run.expected()
        with dsadb.connect(live=first) as db:
            checks.eq(json.loads(db.execute("SELECT dsadb_ledger_digest()")[0][0])["tables"], want, "reopened")
            db.execute("SELECT dsadb_ledger_verify(?)", (text,))
        dump = subprocess.run([cli, "--database", first, "--dump"], capture_output=True, timeout=60, check=True)
        script = os.path.join(work, "dump.sql")
        with open(script, "wb") as f:
            f.write(dump.stdout)
        subprocess.run([cli, "--database", second, "-X", "-1", "-v", "ON_ERROR_STOP=1", "-f", script],
                       capture_output=True, timeout=60, check=True)
        with dsadb.connect(live=second) as db:
            got = json.loads(db.execute("SELECT dsadb_ledger_digest()")[0][0])["tables"]
            checks.eq([(e["table"], e["rows"], e["hash"]) for e in got],
                      [(e["table"], e["rows"], e["hash"]) for e in want], "restored")
            checks.eq(failure(db, "SELECT dsadb_ledger_verify(?)", (text,)), None, "a restored copy verifies")
            got = failure(db, 'UPDATE "%s" SET "%s" = NULL' % (run.tables[0].name, run.tables[0].columns[-1][0]))
            checks.eq(got and got[0], "42809", "a restored ledger table stays one")


def indirect(dsadb, checks):
    """Changes no statement names: a cascade, a view's, a MERGE's."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE parent (id INTEGER PRIMARY KEY)",
                "CREATE TABLE child (id INTEGER PRIMARY KEY, p INTEGER REFERENCES parent (id) ON DELETE CASCADE, "
                "v TEXT) WITH (ledger = on)",
                "INSERT INTO parent VALUES (1), (2), (3)",
                "INSERT INTO child VALUES (1, 1, 'a'), (2, NULL, 'b')",
                "CREATE VIEW children AS SELECT id, v FROM child WHERE v <> 'zzz'"):
        db.execute(sql)
    before = db.execute("SELECT hash FROM dsadb_ledger")
    for sql, state in (("DELETE FROM parent WHERE id = 1", "42809"),
                       ("UPDATE children SET v = 'c'", "42809"),
                       ("DELETE FROM children", "42809"),
                       ("MERGE INTO child USING (VALUES (2)) AS s(i) ON child.id = s.i WHEN MATCHED THEN "
                        "UPDATE SET v = 'm'", "42809"),
                       ("MERGE INTO child USING (VALUES (2)) AS s(i) ON child.id = s.i WHEN MATCHED THEN DELETE",
                        "42809"),
                       ("CREATE PROCEDURE wipe() BEGIN ATOMIC DELETE FROM child; END", "42809"),
                       ("ALTER TABLE child RENAME COLUMN v TO w", None),
                       ("DELETE FROM parent WHERE id = 3", None),
                       ("MERGE INTO child USING (VALUES (7)) AS s(i) ON child.id = s.i WHEN MATCHED THEN DELETE "
                        "WHEN NOT MATCHED THEN INSERT VALUES (s.i, 2, 'n')", None)):
        got = failure(db, sql)
        checks.eq(got and got[0], state, sql)
    checks.eq(db.execute("SELECT id, p, w FROM child ORDER BY id"), [(1, 1, "a"), (2, None, "b"), (7, 2, "n")],
              "only the MERGE's insert")
    checks.eq(db.execute("SELECT count(*) FROM parent")[0][0], 2, "the parents left")
    after = db.execute("SELECT hash FROM dsadb_ledger")
    checks.eq(after != before, True, "the insert changed the hash")
    db.close()


# ---- sessions, through the C API --------------------------------------------

DB_OK, DB_ROW, DB_DONE, DB_BUSY = 0, 1, 2, -9


def sessions(library, checks):
    lib = ctypes.CDLL(library)
    vp = ctypes.c_void_p
    for name, args, res in (("db_open", [vp, ctypes.POINTER(vp)], ctypes.c_int),
                            ("db_close", [vp], ctypes.c_int),
                            ("db_prepare", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
                            ("db_execute", [vp], ctypes.c_int),
                            ("db_finalize", [vp], None),
                            ("db_session_new", [vp, ctypes.POINTER(vp)], ctypes.c_int),
                            ("db_session_use", [vp, vp], ctypes.c_int),
                            ("db_session_free", [vp, vp], ctypes.c_int)):
        f = getattr(lib, name)
        f.argtypes, f.restype = args, res
    db = vp()
    assert lib.db_open(None, ctypes.byref(db)) == DB_OK

    def run(sql):
        stmt = vp()
        status = lib.db_prepare(db, sql.encode(), ctypes.byref(stmt))
        if status != DB_OK:
            return status
        status = lib.db_execute(stmt)
        lib.db_finalize(stmt)
        return status

    a, b = vp(), vp()
    assert lib.db_session_new(db, ctypes.byref(a)) == DB_OK
    assert lib.db_session_new(db, ctypes.byref(b)) == DB_OK
    assert lib.db_session_use(db, a) == DB_OK
    for sql in ("CREATE TABLE l (x INTEGER) WITH (ledger = on)", "CREATE TABLE p (x INTEGER)"):
        checks.eq(run(sql), DB_OK, sql)
    # A transaction that only wrote a plain table parks; one that added
    # ledger rows keeps the database until it ends.
    checks.eq(run("BEGIN"), DB_OK, "BEGIN")
    checks.eq(run("INSERT INTO p VALUES (1)"), DB_OK, "plain insert")
    checks.eq(lib.db_session_use(db, b), DB_OK, "parks beside a plain write")
    checks.eq(run("INSERT INTO l VALUES (1)"), DB_OK, "the other session adds a ledger row")
    checks.eq(lib.db_session_use(db, a), DB_OK, "back")
    checks.eq(run("INSERT INTO l VALUES (2)"), DB_OK, "ledger insert in a transaction")
    checks.eq(lib.db_session_use(db, b), DB_BUSY, "keeps the database")
    checks.eq(run("COMMIT"), DB_OK, "COMMIT")
    checks.eq(lib.db_session_use(db, b), DB_OK, "released")
    checks.eq(run("INSERT INTO l VALUES (3)"), DB_OK, "after it")
    for s in (a, b):
        lib.db_session_free(db, s)
    lib.db_close(db)


def main():
    module, cli, library = sys.argv[1:4]
    seeds = int(sys.argv[4]) if len(sys.argv) > 4 else 16
    first = int(sys.argv[5]) if len(sys.argv) > 5 else 1
    dsadb = load_module(module)
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks)
        try:
            run.db.execute("CREATE TABLE events (name TEXT)")
            for _ in range(rng.randint(1, 3)):
                run.create()
            for _ in range(rng.randint(40, 90)):
                run.step()
            run.compare()
            run.digest()
            for text, counted in run.digests:
                got = run.db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0]
                checks.eq(got, sum(rows for rows, _ in counted.values()), "every digest verifies")
            tamper(dsadb, run, checks)
            if seed % 4 == first % 4:
                persistence(dsadb, run, cli, checks)
            # Dropping a table: digests naming it say so.
            t = rng.choice(run.tables)
            run.db.execute('DROP TABLE "%s"' % t.name)
            got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (run.digests[-1][0],))
            checks.eq(got and got[0], "XX001", "a dropped table fails")
            checks.eq(got and "was dropped" in got[1], True, "the failure says it was dropped")
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    indirect(dsadb, checks)
    sessions(library, checks)
    print("ledger tables: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
