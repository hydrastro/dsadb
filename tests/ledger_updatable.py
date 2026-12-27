#!/usr/bin/env python3
"""Updatable ledger tables (ledger.c) against a model.

Each seed makes an updatable ledger table of random column types, keyed
or not, and runs random statements on it: inserts, updates of one row
and of many, deletes, upserts and MERGEs, alone or in transactions that
commit, roll back or roll back to a savepoint, with columns added and
renamed, between statements it must refuse (each leaving everything as
it was). A model keeps the table's rows in ROW_ID order and its history:
for each statement, each row it changed, in that order, a DELETE of the
version before it and an INSERT of the one after. The history table must
hold exactly those, each transaction's under one number of its own and
the numbers growing; dsadb_ledger and the digests must give the
history's rows and the hash the documentation defines, and every digest
taken must verify while the table changes.

Then copies made from the model: one as it is verifies, with operations
added after a digest too, in a live database reopened and in a dump
restored; ones with a row of the table changed, removed or added, or a
version of the history changed, are refused as they are linked, and
(linked anyway, with DSADB_TEST_LEDGER_LINK) fail verification with
XX001 naming the table.

    python3 tests/ledger_updatable.py MODULE CLI [SEEDS] [FIRST]
"""
import datetime
import hashlib
import json
import os
import random
import re
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ledger import TYPES, Checks, cell, different, failure, literal, load_module  # noqa: E402


def from_db(kind, v):
    """A value as the module returns it, as the model holds it."""
    return datetime.date.fromisoformat(v) if kind == "DATE" and isinstance(v, str) else v


def text_cell(v):
    return b"\x01" + struct.pack("<I", len(v.encode())) + v.encode()


class Model:
    def __init__(self, name, columns, keyed):
        self.name, self.keyed = name, keyed
        self.columns = list(columns)        # [(name, kind)]
        self.slots = []                     # rows in ROW_ID order, None where one went
        self.history = []                   # (operation, row, transaction tag)
        self.tag = 0                        # the current transaction's
        self.keys = set()

    def encode_cells(self, row):
        return [cell(kind, from_db(kind, v)) for (_, kind), v in zip(self.columns, row)]

    def same(self, a, b):
        return self.encode_cells(a) == self.encode_cells(b)

    def live(self):
        return [r for r in self.slots if r is not None]

    def state(self):
        return ([None if r is None else list(r) for r in self.slots], list(self.history), set(self.keys),
                list(self.columns))

    def restore(self, state):
        slots, history, keys, columns = state
        self.slots, self.history, self.keys = [None if r is None else list(r) for r in slots], list(history), \
            set(keys)
        self.columns = list(columns)

    def statement(self, change):
        """change mutates the slots; the history gains what it did."""
        before = [None if r is None else list(r) for r in self.slots]
        change()
        for i, now in enumerate(self.slots):
            old = before[i] if i < len(before) else None
            if old is not None and now is not None and self.same(old, now):
                continue
            if old is not None:
                self.history.append(("DELETE", old, self.tag))
            if now is not None:
                self.history.append(("INSERT", list(now), self.tag))

    def history_hash(self, transactions, rows=None):
        h = hashlib.sha256(b"dsadb ledger 1\n")
        for (op, row, _), number in list(zip(self.history, transactions))[:rows]:
            cells = [text_cell(op), b"\x01" + struct.pack("<q", number)] + self.encode_cells(row)
            while cells and cells[-1] == b"\x00":
                cells.pop()
            body = b"".join(cells)
            h.update(struct.pack(">I", len(body)) + body)
        return h.hexdigest()


def random_value(rng, kind):
    return None if rng.random() < 0.2 else TYPES[kind][0](rng)


class Run:
    def __init__(self, dsadb, rng, checks):
        self.dsadb, self.rng, self.checks = dsadb, rng, checks
        self.db = dsadb.connect()
        keyed = rng.random() < 0.6
        columns = [("k", "INTEGER")] if keyed else []
        for i in range(rng.randint(1, 4)):
            columns.append(("c%d" % i, rng.choice(sorted(TYPES))))
        self.m = Model("acc", columns, keyed)
        parts = ['"%s" %s%s' % (n, kind, " PRIMARY KEY" if i == 0 and keyed else "")
                 for i, (n, kind) in enumerate(columns)]
        self.db.execute('CREATE TABLE "acc" (%s) WITH (ledger = updatable)' % ", ".join(parts))
        self.digests = []                   # (text, history rows)
        self.in_transaction = False
        self.added = 0

    # ---- statements, each also applied to the model

    def run(self, sql, change):
        if not self.in_transaction:
            self.m.tag += 1
        self.db.execute(sql)
        self.m.statement(change)

    def new_row(self):
        row = []
        for i, (_, kind) in enumerate(self.m.columns):
            if i == 0 and self.m.keyed:
                k = self.rng.randint(1, 10 ** 6)
                while k in self.m.keys:
                    k = self.rng.randint(1, 10 ** 6)
                self.m.keys.add(k)
                row.append(k)
            else:
                row.append(random_value(self.rng, kind))
        return row

    def values(self, row):
        return "(" + ", ".join(literal(kind, v) for (_, kind), v in zip(self.m.columns, row)) + ")"

    def names(self):
        return ", ".join('"%s"' % n for n, _ in self.m.columns)

    def insert(self):
        rows = [self.new_row() for _ in range(self.rng.randint(1, 4))]
        self.run('INSERT INTO "acc" (%s) VALUES %s' % (self.names(), ", ".join(self.values(r) for r in rows)),
                 lambda: self.m.slots.extend(rows))

    def pick(self):
        live = [i for i, r in enumerate(self.m.slots) if r is not None]
        return self.rng.choice(live) if live else None

    def settable(self):
        return [c for c in range(len(self.m.columns)) if not (c == 0 and self.m.keyed)]

    def where(self, i):
        """A condition for the row at slot i alone, or None."""
        row = self.m.slots[i]
        if self.m.keyed:
            return '"k" = %d' % row[0]
        conds = []
        for (n, kind), v in zip(self.m.columns, row):
            conds.append('"%s" IS NULL' % n if v is None else
                         '"%s" = %s' % (n, literal(kind, v)) if kind != "DOUBLE PRECISION" else
                         '"%s" = %s' % (n, literal(kind, v)))
        cond = " AND ".join(conds)
        matching = [j for j, r in enumerate(self.m.slots) if r is not None and self.m.same(r, row)]
        return cond if len(matching) == 1 else None

    def update(self):
        i = self.pick()
        if i is None or not self.settable():
            return self.insert()
        cond = self.where(i)
        if cond is None:
            return
        c = self.rng.choice(self.settable())
        name, kind = self.m.columns[c]
        v = self.m.slots[i][c] if self.rng.random() < 0.2 else random_value(self.rng, kind)

        def change():
            self.m.slots[i][c] = v
        self.run('UPDATE "acc" SET "%s" = %s WHERE %s' % (name, literal(kind, v), cond), change)

    def update_many(self):
        if not self.m.keyed or not self.settable():
            return self.insert()
        c = self.rng.choice(self.settable())
        name, kind = self.m.columns[c]
        v = random_value(self.rng, kind)
        mod = self.rng.randint(2, 4)

        def change():
            for r in self.m.slots:
                if r is not None and r[0] % mod == 0:
                    r[c] = v
        self.run('UPDATE "acc" SET "%s" = %s WHERE "k" %% %d = 0' % (name, literal(kind, v), mod), change)

    def delete(self):
        i = self.pick()
        if i is None:
            return self.insert()
        cond = self.where(i)
        if cond is None:
            return

        def change():
            if self.m.keyed:
                self.m.keys.discard(self.m.slots[i][0])
            self.m.slots[i] = None
        self.run('DELETE FROM "acc" WHERE %s' % cond, change)

    def upsert(self):
        if not self.m.keyed or not self.settable():
            return self.insert()
        c = self.rng.choice(self.settable())
        name, kind = self.m.columns[c]
        i = self.pick()
        if i is not None and self.rng.random() < 0.6:
            row = list(self.m.slots[i])
            row[c] = random_value(self.rng, kind)
        else:
            row = self.new_row()

        def change():
            for r in self.m.slots:
                if r is not None and r[0] == row[0]:
                    r[c] = row[c]
                    return
            self.m.keys.add(row[0])
            self.m.slots.append(list(row))
        self.run('INSERT INTO "acc" (%s) VALUES %s ON CONFLICT ("k") DO UPDATE SET "%s" = EXCLUDED."%s"' %
                 (self.names(), self.values(row), name, name), change)

    def merge(self):
        if not self.m.keyed or not self.settable():
            return self.insert()
        c = self.rng.choice(self.settable())
        name, kind = self.m.columns[c]
        source = []
        live = [r for r in self.m.slots if r is not None]
        for _ in range(self.rng.randint(1, 3)):
            if live and self.rng.random() < 0.5:
                k = self.rng.choice(live)[0]
            else:
                k = self.rng.randint(1, 10 ** 6)
                while k in self.m.keys:
                    k = self.rng.randint(1, 10 ** 6)
            if k not in [s[0] for s in source]:
                source.append((k, random_value(self.rng, kind)))

        def change():
            for k, v in source:
                hit = [r for r in self.m.slots if r is not None and r[0] == k]
                if hit:
                    hit[0][c] = v
                else:
                    row = [None] * len(self.m.columns)
                    row[0], row[c] = k, v
                    self.m.keys.add(k)
                    self.m.slots.append(row)
        values = ", ".join("(%d, %s)" % (k, "CAST(%s AS %s)" % (literal(kind, v), kind)) for k, v in source)
        self.run('MERGE INTO "acc" USING (VALUES %s) AS s(k, v) ON "acc"."k" = s.k WHEN MATCHED THEN UPDATE SET '
                 '"%s" = s.v WHEN NOT MATCHED THEN INSERT ("k", "%s") VALUES (s.k, s.v)' % (values, name, name),
                 change)

    def transaction(self):
        rng = self.rng
        saved = self.m.state()
        self.m.tag += 1
        self.db.execute("BEGIN")
        self.in_transaction = True
        ops = [self.insert, self.update, self.update_many, self.delete, self.upsert, self.merge]
        for _ in range(rng.randint(1, 3)):
            rng.choice(ops)()
        point = None
        if rng.random() < 0.4:
            self.db.execute("SAVEPOINT p")
            point = self.m.state()
            for _ in range(rng.randint(1, 3)):
                rng.choice(ops)()
            if rng.random() < 0.6:
                self.db.execute("ROLLBACK TO SAVEPOINT p")
                self.m.restore(point)
        self.in_transaction = False
        if rng.random() < 0.7:
            self.db.execute("COMMIT")
        else:
            self.db.execute("ROLLBACK")
            self.m.restore(saved)

    def add_column(self):
        if len(self.m.columns) > 7:
            return
        self.added += 1
        name, kind = "n%d" % self.added, self.rng.choice(sorted(TYPES))
        self.db.execute('ALTER TABLE "acc" ADD COLUMN "%s" %s' % (name, kind))
        self.m.columns.append((name, kind))
        for r in self.m.slots:
            if r is not None:
                r.append(None)
        self.m.history = [(op, row + [None] * (len(self.m.columns) - len(row)), tag)
                          for op, row, tag in self.m.history]

    def rename_column(self):
        choices = self.settable()
        if not choices:
            return
        c = self.rng.choice(choices)
        self.added += 1
        name = "r%d" % self.added
        self.db.execute('ALTER TABLE "acc" RENAME COLUMN "%s" TO "%s"' % (self.m.columns[c][0], name))
        self.m.columns[c] = (name, self.m.columns[c][1])

    def refused(self):
        name, kind = self.m.columns[-1]
        width = len(self.m.columns) + 2
        row = ", ".join(["'INSERT'", "1"] + ["NULL"] * (width - 2))
        for sql, state in (('TRUNCATE "acc"', "42809"), ('ALTER TABLE "acc" DROP COLUMN "%s"' % name, "42809"),
                           ('ALTER TABLE "acc" ALTER COLUMN "%s" TYPE TEXT' % name, "42809"),
                           ('ALTER TABLE "acc" ADD COLUMN "z" INTEGER DEFAULT 1', "42809"),
                           ('ALTER TABLE "acc" ADD COLUMN "z" INTEGER NOT NULL', "42809"),
                           ('INSERT INTO "acc_ledger" VALUES (%s)' % row, "42809"),
                           ('UPDATE "acc_ledger" SET "ledger_operation" = \'DELETE\'', "42809"),
                           ('DELETE FROM "acc_ledger"', "42809"), ('TRUNCATE "acc_ledger"', "42809"),
                           ('ALTER TABLE "acc_ledger" ADD COLUMN "z" TEXT', "42809"),
                           ('DROP TABLE "acc_ledger"', "2BP01"),
                           ('ALTER TABLE "acc" SET (ledger = off)', "42809"),
                           ('ALTER TABLE "acc" SET (ledger = on)', "42809")):
            got = failure(self.db, sql)
            self.checks.eq(got and got[0], state, "refused: " + sql[:70])

    # ---- what the database must say

    def history_rows(self):
        names = ", ".join('"%s"' % n for n, _ in self.m.columns)
        return self.db.execute('SELECT "ledger_operation", "ledger_transaction", %s FROM "acc_ledger" '
                               'ORDER BY ROW_ID()' % names)

    def compare(self):
        names = ", ".join('"%s"' % n for n, _ in self.m.columns)
        got = self.db.execute('SELECT %s FROM "acc" ORDER BY ROW_ID()' % names)
        self.checks.eq([self.m.encode_cells(r) for r in got], [self.m.encode_cells(r) for r in self.m.live()],
                       "the table's rows")
        rows = self.history_rows()
        self.checks.eq([(r[0], self.m.encode_cells(r[2:])) for r in rows],
                       [(op, self.m.encode_cells(row)) for op, row, _ in self.m.history], "the history")
        numbers = [r[1] for r in rows]
        tags = [tag for _, _, tag in self.m.history]
        by_tag = {}
        for tag, number in zip(tags, numbers):
            by_tag.setdefault(tag, set()).add(number)
        self.checks.eq(all(len(v) == 1 for v in by_tag.values()), True, "one number a transaction")
        firsts = [min(by_tag[t]) for t in sorted(by_tag)]
        self.checks.eq(firsts == sorted(firsts) and len(set(firsts)) == len(firsts), True, "the numbers grow")
        columns = [r[0] for r in self.db.execute("SELECT column_name FROM information_schema.columns WHERE "
                                                 "table_name = 'acc_ledger' ORDER BY ordinal_position")]
        self.checks.eq(columns, ["ledger_operation", "ledger_transaction"] + [n for n, _ in self.m.columns],
                       "the history's columns")
        want = self.m.history_hash(numbers)
        got = self.db.execute("SELECT ledger_id, relname, rows, hash FROM dsadb_ledger")
        self.checks.eq([tuple(r[1:]) for r in got], [("acc", len(self.m.history), want)], "dsadb_ledger")
        return numbers

    def digest(self):
        numbers = self.compare()
        text = self.db.execute("SELECT dsadb_ledger_digest()")[0][0]
        parsed = json.loads(text)
        self.checks.eq([(e["table"], e["rows"], e["hash"]) for e in parsed["tables"]],
                       [("acc", len(self.m.history), self.m.history_hash(numbers))], "the digest")
        self.digests.append((text, len(self.m.history)))

    def verify(self):
        text, rows = self.rng.choice(self.digests)
        self.checks.eq(self.db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], rows, "a digest verifies")

    def step(self):
        r = self.rng.random()
        ops = ((0.20, self.insert), (0.33, self.update), (0.40, self.update_many), (0.50, self.delete),
               (0.56, self.upsert), (0.62, self.merge), (0.74, self.transaction), (0.77, self.add_column),
               (0.79, self.rename_column), (0.82, self.refused), (0.90, self.digest))
        for bound, op in ops:
            if r < bound:
                return op()
        if self.digests:
            self.verify()
        else:
            self.compare()


# ---- copies --------------------------------------------------------------------

def create_copy(dsadb, run, history, rows, numbers, linked=True, live=None):
    """A database of the model's two tables, with the rows given, linked as
    a dump restores them."""
    m = run.m
    dump = run.db.dump()
    found = re.search(r'CREATE TABLE "acc_ledger" .*?ledger_id = (\d+)\);', dump, re.S)
    history_id = int(found.group(1))
    table_id = run.db.execute("SELECT ledger_id FROM dsadb_ledger")[0][0]
    db = dsadb.connect(live=live) if live else dsadb.connect()
    parts = ['"%s" %s' % (n, kind) for n, kind in m.columns]
    db.execute('CREATE TABLE "acc_ledger" ("ledger_operation" VARCHAR(6) NOT NULL, "ledger_transaction" BIGINT '
               'NOT NULL, %s) WITH (ledger = on, ledger_id = %d)' % (", ".join(parts), history_id))
    names = ", ".join('"%s"' % n for n, _ in m.columns)
    for i in range(0, len(history), 40):
        db.execute('INSERT INTO "acc_ledger" ("ledger_operation", "ledger_transaction", %s) VALUES %s' %
                   (names, ", ".join("('%s', %d, %s)" % (op, number, ", ".join(literal(kind, v) for (_, kind), v
                                                                              in zip(m.columns, row)))
                                     for (op, row, _), number in zip(history[i:i + 40], numbers[i:i + 40]))))
    keyed = ['"k" INTEGER PRIMARY KEY'] if m.keyed else []
    db.execute('CREATE TABLE "acc" (%s)' % ", ".join(keyed + parts[1 if m.keyed else 0:]))
    for i in range(0, len(rows), 40):
        db.execute('INSERT INTO "acc" (%s) VALUES %s' % (names, ", ".join(run.values(r) for r in rows[i:i + 40])))
    if linked:
        db.execute('ALTER TABLE "acc" SET (ledger = updatable, ledger_history = "acc_ledger", ledger_id = %d)' %
                   table_id)
    return db


def tamper(dsadb, run, checks, cli):
    rng = run.rng
    m = run.m
    numbers = [r[1] for r in run.history_rows()]
    text, counted = run.digests[-1]
    rows = [list(r) for r in m.live()]
    history = list(m.history)
    # As it is, and with operations after what the digest counted.
    db = create_copy(dsadb, run, history, rows, numbers)
    checks.eq(db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], counted, "a faithful copy verifies")
    db.close()
    extra = run.new_row()
    db = create_copy(dsadb, run, history + [("INSERT", extra, 0)], rows + [extra], numbers + [numbers[-1] + 1])
    checks.eq(db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], counted, "operations added after it")
    db.close()
    # Tampered: refused as linked, and failing verification when linked anyway.
    variants = []
    settable = [c for c in range(len(m.columns)) if not (c == 0 and m.keyed)]
    if rows and settable:
        i, c = rng.randrange(len(rows)), rng.choice(settable)
        changed = [list(r) for r in rows]
        changed[i][c] = different(rng, m.columns[c][1], changed[i][c])
        variants.append(("a row changed", history, changed))
    if rows:
        variants.append(("a row removed", history, rows[:-1]))
    variants.append(("a row added", history, rows + [run.new_row()]))
    if history and counted:
        j = rng.randrange(counted)
        op, row, tag = history[j]
        cs = [c for c in range(len(m.columns)) if not (c == 0 and m.keyed)]
        if cs:
            c = rng.choice(cs)
            row = list(row)
            row[c] = different(rng, m.columns[c][1], row[c])
            variants.append(("a version changed", history[:j] + [(op, row, tag)] + history[j + 1:], rows))
        flipped = "DELETE" if op == "INSERT" else "INSERT"
        variants.append(("an operation flipped", history[:j] + [(flipped, history[j][1], tag)] + history[j + 1:],
                         rows))
    for what, h, r in variants:
        db = create_copy(dsadb, run, h, r, numbers, linked=False)
        got = failure(db, 'ALTER TABLE "acc" SET (ledger = updatable, ledger_history = "acc_ledger")')
        if what == "a version changed" and got is None:
            # Its replay may still hold (the version's other copies): the hash catches it.
            pass
        else:
            checks.eq(got and got[0], "42809", "the link refuses %s" % what)
        db.close()
        os.environ["DSADB_TEST_LEDGER_LINK"] = "1"
        try:
            db = create_copy(dsadb, run, h, r, numbers)
        finally:
            del os.environ["DSADB_TEST_LEDGER_LINK"]
        got = failure(db, "SELECT dsadb_ledger_verify(?)", (text,))
        checks.eq(got and got[0], "XX001", "verification fails with %s" % what)
        checks.eq(got and "acc" in got[1], True, "the failure names the table: %r" % (got,))
        db.close()
    # A live database reopened, and its dump restored, verify.
    with tempfile.TemporaryDirectory(prefix="dsadb-ledger-") as work:
        first, second = os.path.join(work, "first"), os.path.join(work, "second")
        create_copy(dsadb, run, history, rows, numbers, live=first).close()
        with dsadb.connect(live=first) as db:
            checks.eq(db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], counted, "reopened")
            if rows and m.keyed and settable:
                c = settable[0]
                db.execute('UPDATE "acc" SET "%s" = NULL WHERE "k" = %d' % (m.columns[c][0], rows[0][0]))
        with dsadb.connect(live=first) as db:
            checks.eq(db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], counted, "updated, reopened")
        dump = subprocess.run([cli, "--database", first, "--dump"], capture_output=True, timeout=60, check=True)
        script = os.path.join(work, "dump.sql")
        with open(script, "wb") as f:
            f.write(dump.stdout)
        subprocess.run([cli, "--database", second, "-X", "-1", "-v", "ON_ERROR_STOP=1", "-f", script],
                       capture_output=True, timeout=60, check=True)
        with dsadb.connect(live=second) as db:
            checks.eq(db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], counted, "a dump restored")
            got = failure(db, 'TRUNCATE "acc"')
            checks.eq(got and got[0], "42809", "a restored table stays updatable")


def main():
    module, cli = sys.argv[1:3]
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    first = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    dsadb = load_module(module)
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks)
        try:
            for _ in range(rng.randint(5, 10)):
                run.insert()
            for _ in range(rng.randint(40, 90)):
                run.step()
            run.digest()
            for text, rows in run.digests:
                checks.eq(run.db.execute("SELECT dsadb_ledger_verify(?)", (text,))[0][0], rows,
                          "every digest verifies")
            tamper(dsadb, run, checks, cli)
            # Dropped, the table's digests say so; its history is a ledger table of its own.
            run.db.execute('DROP TABLE "acc"')
            got = failure(run.db, "SELECT dsadb_ledger_verify(?)", (run.digests[-1][0],))
            checks.eq(got and "was dropped" in got[1], True, "a dropped table fails: %r" % (got,))
            checks.eq([r[1] for r in run.db.execute("SELECT ledger_id, relname FROM dsadb_ledger")], ["acc_ledger"],
                      "the history stays a ledger table")
            run.db.execute('DROP TABLE "acc_ledger"')
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    print("updatable ledger tables: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
