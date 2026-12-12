#!/usr/bin/env python3
"""Row-level security (CREATE POLICY), against a Python model of
PostgreSQL's rules.

Random rounds: a table in a schema alice owns, row security enabled (and
sometimes forced), random permissive and restrictive policies for random
commands and roles over random conditions; then random SELECT, INSERT,
UPDATE and DELETE statements by the database owner, the table's owner and
other users, each compared with the model: which rows a user sees, which
rows a change touches, and which new rows are refused (42501, the
statement undone). Then fixed cases: ALTER and DROP POLICY, DISABLE, a
policy over a view's reads, renamed and dropped tables, errors.

Usage: row_security.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import random
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def or3(a, b):
    if a is True or b is True:
        return True
    if a is None or b is None:
        return None
    return False


def and3(a, b):
    if a is False or b is False:
        return False
    if a is None or b is None:
        return None
    return True


# Conditions: SQL text, and the model over a row dict and the user.
CONDITIONS = [
    ("owner = CURRENT_USER", lambda r, u: r["owner"] == u),
    ("val > 5", lambda r, u: None if r["val"] is None else r["val"] > 5),
    ("flag", lambda r, u: r["flag"]),
    ("grp = 'a'", lambda r, u: r["grp"] == "a"),
    ("id % 2 = 0", lambda r, u: r["id"] % 2 == 0),
    ("val IS NULL OR val < 3", lambda r, u: r["val"] is None or r["val"] < 3),
    ("owner <> 'carol'", lambda r, u: r["owner"] != "carol"),
]

USERS = ["dsadb", "alice", "bob", "carol"]
HOLDS = {"dsadb": set(), "alice": {"staff"}, "bob": {"staff"}, "carol": set()}
COMMANDS = ["ALL", "SELECT", "INSERT", "UPDATE", "DELETE"]


class Model:
    def __init__(self):
        self.rows = {}
        self.enabled = False
        self.forced = False
        self.policies = []          # (name, permissive, command, roles, using, check)

    def limited(self, user):
        if not self.enabled or user == "dsadb":
            return False
        return self.forced or user != "alice"

    def applicable(self, user, command):
        out = []
        for p in self.policies:
            name, permissive, cmd, roles, using, check = p
            if cmd != "ALL" and cmd != command:
                continue
            if "PUBLIC" not in roles and user not in roles and not (HOLDS[user] & set(roles)):
                continue
            out.append(p)
        return out

    def visible(self, user, command, row):
        if not self.limited(user):
            return True
        result = False
        restrict = True
        for name, permissive, cmd, roles, using, check in self.applicable(user, command):
            if using is None:
                continue
            value = CONDITIONS[using][1](row, user)
            if permissive:
                result = or3(result, value)
            else:
                restrict = and3(restrict, value)
        return and3(result, restrict) is True

    def accepted(self, user, command, row):
        if not self.limited(user):
            return True
        result = False
        restrict = True
        for name, permissive, cmd, roles, using, check in self.applicable(user, command):
            test = check if check is not None else using
            if test is None:
                continue
            value = CONDITIONS[test][1](row, user)
            if permissive:
                result = or3(result, value)
            else:
                restrict = and3(restrict, value)
        return and3(result, restrict) is True


def as_user(db, user):
    if user == "dsadb":
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
    else:
        db.execute("SET SESSION AUTHORIZATION %s" % user)


def check_rows(db, model, user, context):
    as_user(db, user)
    got = [r[0] for r in db.execute("SELECT id FROM app.t ORDER BY id")]
    want = sorted(i for i, row in model.rows.items() if model.visible(user, "SELECT", row))
    assert got == want, (context, user, got, want, model.policies, model.enabled, model.forced)


def random_policy(rng, k):
    permissive = rng.random() < 0.7
    command = rng.choice(COMMANDS)
    roles = rng.choice([["PUBLIC"], ["alice"], ["bob"], ["staff"], ["carol", "bob"], ["PUBLIC"]])
    using = check = None
    if command != "INSERT":
        using = rng.randrange(len(CONDITIONS))
    if command in ("ALL", "INSERT", "UPDATE") and (command == "INSERT" or rng.random() < 0.4):
        check = rng.randrange(len(CONDITIONS))
    return ("p%d" % k, permissive, command, roles, using, check)


def policy_sql(p):
    name, permissive, command, roles, using, check = p
    text = "CREATE POLICY %s ON app.t AS %s FOR %s TO %s" % (
        name, "PERMISSIVE" if permissive else "RESTRICTIVE", command, ", ".join(roles))
    if using is not None:
        text += " USING (%s)" % CONDITIONS[using][0]
    if check is not None:
        text += " WITH CHECK (%s)" % CONDITIONS[check][0]
    return text


def setup(dsadb):
    db = dsadb.connect()
    for user in ("alice", "bob", "carol"):
        db.execute("CREATE USER %s" % user)
    db.execute("CREATE ROLE staff")
    db.execute("GRANT staff TO alice")
    db.execute("GRANT staff TO bob")
    db.execute("CREATE SCHEMA app AUTHORIZATION alice")
    db.execute("CREATE TABLE app.t (id INTEGER PRIMARY KEY, owner VARCHAR(10) NOT NULL, grp CHAR(1) NOT NULL, "
               "val INTEGER, flag BOOLEAN NOT NULL)")
    db.execute("GRANT SELECT, INSERT, UPDATE, DELETE ON app.t TO PUBLIC")
    return db


def new_row(rng, i):
    return {"id": i, "owner": rng.choice(USERS[1:]), "grp": rng.choice("ab"),
            "val": rng.choice([None, 0, 1, 2, 4, 6, 9]), "flag": rng.random() < 0.5}


def insert_sql(row):
    return "INSERT INTO app.t VALUES (%d, '%s', '%s', %s, %s)" % (
        row["id"], row["owner"], row["grp"], "NULL" if row["val"] is None else row["val"],
        "TRUE" if row["flag"] else "FALSE")


def rounds(dsadb, count):
    rng = random.Random(23)
    checks = 0
    for round_number in range(count):
        db = setup(dsadb)
        model = Model()
        for i in range(1, 13):
            row = new_row(rng, i)
            db.execute(insert_sql(row))
            model.rows[i] = row
        db.execute("SET SESSION AUTHORIZATION alice")
        db.execute("ALTER TABLE app.t ENABLE ROW LEVEL SECURITY")
        model.enabled = True
        if rng.random() < 0.3:
            db.execute("ALTER TABLE app.t FORCE ROW LEVEL SECURITY")
            model.forced = True
        for k in range(rng.randint(0, 5)):
            p = random_policy(rng, k)
            db.execute(policy_sql(p))
            model.policies.append(p)
        next_id = 100
        for step in range(25):
            user = rng.choice(USERS)
            kind = rng.randrange(5)
            context = (round_number, step)
            if kind == 0:
                check_rows(db, model, user, context)
            elif kind == 1:
                as_user(db, user)
                row = new_row(rng, next_id)
                next_id += 1
                ok = model.accepted(user, "INSERT", row)
                try:
                    db.execute(insert_sql(row))
                    assert ok, (context, "insert accepted", user, row, model.policies)
                    model.rows[row["id"]] = row
                except dsadb.Error as e:
                    assert not ok and e.sqlstate == "42501", (context, user, row, str(e), model.policies)
            elif kind == 2:
                as_user(db, user)
                where = rng.randrange(len(CONDITIONS))
                change = rng.choice([("val = val + 1", lambda r: dict(r, val=None if r["val"] is None else r["val"] + 1)),
                                     ("owner = 'bob'", lambda r: dict(r, owner="bob")),
                                     ("flag = NOT flag", lambda r: dict(r, flag=not r["flag"])),
                                     ("grp = 'b'", lambda r: dict(r, grp="b"))])
                target = [i for i, r in model.rows.items()
                          if CONDITIONS[where][1](r, user) is True and model.visible(user, "UPDATE", r)
                          and model.visible(user, "SELECT", r)]
                updated = {i: change[1](model.rows[i]) for i in target}
                ok = all(model.accepted(user, "UPDATE", r) for r in updated.values())
                try:
                    db.execute("UPDATE app.t SET %s WHERE %s" % (change[0], CONDITIONS[where][0]))
                    assert ok, (context, "update accepted", user, change[0], model.policies)
                    model.rows.update(updated)
                except dsadb.Error as e:
                    assert not ok and e.sqlstate == "42501", (context, user, change[0], str(e), model.policies)
            elif kind == 3:
                as_user(db, user)
                where = rng.randrange(len(CONDITIONS))
                target = [i for i, r in model.rows.items()
                          if CONDITIONS[where][1](r, user) is True and model.visible(user, "DELETE", r)
                          and model.visible(user, "SELECT", r)]
                db.execute("DELETE FROM app.t WHERE %s" % CONDITIONS[where][0])
                for i in target:
                    del model.rows[i]
            else:
                # Aggregates and joins read through the policies too.
                as_user(db, user)
                got = db.execute("SELECT count(*), coalesce(sum(val), 0) FROM app.t")[0]
                rows = [r for r in model.rows.values() if model.visible(user, "SELECT", r)]
                want = (len(rows), sum(r["val"] or 0 for r in rows))
                assert tuple(got) == want, (context, user, got, want)
                got = db.execute("SELECT count(*) FROM app.t a JOIN app.t b ON a.grp = b.grp")[0][0]
                want = sum(1 for a in rows for b in rows if a["grp"] == b["grp"])
                assert got == want, (context, user, got, want)
            checks += 1
        # Every user's view at the end, and the whole table for the owner.
        for user in USERS:
            check_rows(db, model, user, (round_number, "end"))
            checks += 1
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        got = [r[0] for r in db.execute("SELECT id FROM app.t ORDER BY id")]
        assert got == sorted(model.rows), (got, sorted(model.rows))
    return checks


def fixed(dsadb):
    db = setup(dsadb)
    db.execute("INSERT INTO app.t VALUES (1, 'alice', 'a', 1, TRUE), (2, 'bob', 'b', 7, FALSE), "
               "(3, 'carol', 'a', NULL, TRUE)")
    def raises(sql, state):
        try:
            db.execute(sql)
        except dsadb.Error as e:
            assert state is None or e.sqlstate == state, (sql, str(e), e.sqlstate)
            return
        raise AssertionError("expected an error: " + sql)
    # Only the table's owner (or the database owner) manages its security.
    db.execute("SET SESSION AUTHORIZATION bob")
    raises("ALTER TABLE app.t ENABLE ROW LEVEL SECURITY", "42501")
    raises("CREATE POLICY x ON app.t USING (TRUE)", "42501")
    db.execute("SET SESSION AUTHORIZATION alice")
    db.execute("ALTER TABLE app.t ENABLE ROW LEVEL SECURITY")
    # Enabled with no policy: others see nothing; the owner sees all.
    assert len(db.execute("SELECT * FROM app.t")) == 3
    db.execute("SET SESSION AUTHORIZATION bob")
    assert db.execute("SELECT * FROM app.t") == []
    db.execute("SET SESSION AUTHORIZATION alice")
    db.execute("CREATE POLICY mine ON app.t TO PUBLIC USING (owner = CURRENT_USER)")
    raises("CREATE POLICY mine ON app.t USING (TRUE)", "42710")
    raises("CREATE POLICY bad ON app.t USING (nope = 1)", None)
    raises("CREATE POLICY bad ON app.t USING (val + 1)", None)
    raises("CREATE POLICY bad ON app.t FOR INSERT USING (TRUE)", "42601")
    raises("CREATE POLICY bad ON app.t FOR SELECT WITH CHECK (TRUE)", "42601")
    db.execute("CREATE VIEW app.v AS SELECT id, owner FROM app.t")
    db.execute("GRANT SELECT ON app.v TO PUBLIC")
    db.execute("SET SESSION AUTHORIZATION bob")
    assert db.execute("SELECT id FROM app.t") == [(2,)]
    # A view reads the table under the policies of whoever reads the view.
    assert db.execute("SELECT id FROM app.v") == [(2,)]
    assert db.execute("SELECT id FROM app.t WHERE id IN (SELECT id FROM app.t)") == [(2,)]
    db.execute("SET SESSION AUTHORIZATION alice")
    db.execute("ALTER POLICY mine ON app.t USING (owner <> 'carol')")
    db.execute("SET SESSION AUTHORIZATION bob")
    assert db.execute("SELECT id FROM app.t ORDER BY id") == [(1,), (2,)]
    db.execute("SET SESSION AUTHORIZATION alice")
    db.execute("ALTER POLICY mine ON app.t RENAME TO theirs")
    raises("ALTER POLICY mine ON app.t USING (TRUE)", "42704")
    raises("DROP POLICY mine ON app.t", "42704")
    db.execute("DROP POLICY IF EXISTS mine ON app.t")
    db.execute("ALTER TABLE app.t FORCE ROW LEVEL SECURITY")
    # Forced: the owner reads through the policies too.
    assert db.execute("SELECT id FROM app.t ORDER BY id") == [(1,), (2,)]
    db.execute("ALTER TABLE app.t NO FORCE ROW LEVEL SECURITY")
    assert len(db.execute("SELECT id FROM app.t")) == 3
    db.execute("ALTER TABLE app.t RENAME TO u")
    db.execute("SET SESSION AUTHORIZATION bob")
    assert db.execute("SELECT id FROM app.u ORDER BY id") == [(1,), (2,)]
    db.execute("SET SESSION AUTHORIZATION alice")
    db.execute("ALTER TABLE app.u DISABLE ROW LEVEL SECURITY")
    db.execute("SET SESSION AUTHORIZATION bob")
    assert len(db.execute("SELECT id FROM app.u")) == 3
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("ALTER TABLE app.u ENABLE ROW LEVEL SECURITY")
    db.execute("DROP VIEW app.v")
    db.execute("DROP TABLE app.u")
    db.execute("CREATE TABLE app.u (id INTEGER)")
    db.execute("GRANT SELECT ON app.u TO PUBLIC")
    db.execute("INSERT INTO app.u VALUES (1)")
    db.execute("SET SESSION AUTHORIZATION bob")
    # A new table of the old name has no row security.
    assert db.execute("SELECT id FROM app.u") == [(1,)]
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    # A rolled-back policy is gone.
    db.execute("ALTER TABLE app.u ENABLE ROW LEVEL SECURITY")
    db.execute("START TRANSACTION")
    db.execute("CREATE POLICY all_rows ON app.u USING (TRUE)")
    db.execute("ROLLBACK")
    db.execute("SET SESSION AUTHORIZATION bob")
    assert db.execute("SELECT id FROM app.u") == []
    return 24


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    checks = fixed(dsadb) + rounds(dsadb, count)
    print("row security checks passed: %d" % checks)


if __name__ == "__main__":
    main()
