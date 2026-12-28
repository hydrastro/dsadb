"""Roles and privileges (SQL:2023 4.41, 12, 19.2, 19.3): GRANT and REVOKE
of table, column, sequence, domain and function privileges WITH GRANT
OPTION, GRANTED BY, RESTRICT and CASCADE; CREATE ROLE, DROP ROLE, role
authorizations WITH ADMIN OPTION; SET SESSION AUTHORIZATION and SET ROLE;
privilege checks on queries, changes, calls and DDL; the privilege views.

Random workloads switch between users and roles, grant and revoke, and
probe statements whose needs a Python model knows; the model predicts
which succeed, which are denied (42501), and every other SQLSTATE: unknown
roles, inapplicable roles (0P000), cycles (0LP01), dependent privileges
(2BP01). Grants rest on the objects' owners: revoking a grant option
abandons the grants made with it, which RESTRICT refuses and CASCADE
revokes, cycles of grants included. The information_schema views are
compared with the model, and some rounds are reopened from the live log,
a snapshot and the paged reader. Then the rules: definer's rights of
views, functions and triggers, DDL ownership, drops and renames carrying
grants, and what dsadb, the database owner, may do.
"""
import copy
import glob
import importlib.util
import os
import random
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

OWNER = "dsadb"
USERS = ["u1", "u2", "u3", "owner1"]
ROLES = ["r1", "r2", "r3"]
# Objects: key -> (kind, columns, owner).
OBJECTS = {
    "t1": ("T", ["a", "b", "c"], OWNER),
    "t2": ("T", ["a", "b"], OWNER),
    "v1": ("T", ["a", "b"], OWNER),
    "q": ("S", [], OWNER),
    "d": ("D", [], OWNER),
    "f": ("F", [], OWNER),
    "s.x": ("T", ["a", "b"], "owner1"),
}
TABLE_PRIVILEGES = ["SELECT", "INSERT", "UPDATE", "DELETE", "REFERENCES", "TRIGGER"]
COLUMN_PRIVILEGES = ["SELECT", "INSERT", "UPDATE", "REFERENCES"]
SETUP = [
    "CREATE TABLE t1 (a INTEGER, b INTEGER, c INTEGER)",
    "CREATE TABLE t2 (a INTEGER, b INTEGER)",
    "INSERT INTO t1 VALUES (1, 2, 3), (4, 5, 6)",
    "INSERT INTO t2 VALUES (1, 7)",
    "CREATE VIEW v1 AS SELECT a, b FROM t1",
    "CREATE SEQUENCE q",
    "CREATE DOMAIN d AS INTEGER CHECK (VALUE > 0)",
    "CREATE FUNCTION f(x INTEGER) RETURNS INTEGER RETURN x + 1",
    "CREATE SCHEMA s AUTHORIZATION owner1 CREATE TABLE x (a INTEGER, b INTEGER)",
]


def expect_error(db, sql, state, args=()):
    try:
        db.execute(sql, args) if args else db.execute(sql)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, state, str(error))
        return error
    raise AssertionError("no error: " + sql)


class Model:
    def __init__(self):
        self.roles = {}            # name -> creator
        self.members = set()       # (role, grantee, grantor, admin)
        self.grants = set()        # (grantee, grantor, object, column, privilege, grantable)
        self.user = OWNER
        self.role = None

    # -- identifiers --
    def closure(self, ids):
        ids = set(ids)
        grew = True
        while grew:
            grew = False
            for role, grantee, _, _ in self.members:
                if grantee in ids and role not in ids:
                    ids.add(role)
                    grew = True
        return ids

    def applicable(self, ident):
        return self.closure({ident, "PUBLIC"})

    def session(self):
        ids = {self.user, "PUBLIC"}
        if self.role in self.roles:
            ids |= self.closure({self.role})
        return ids

    # -- privileges --
    def holds(self, ids, obj, column, privilege, grantable=False):
        if OWNER in ids or OBJECTS[obj][2] in ids:
            return True
        for grantee, _, o, col, p, g in self.grants:
            if p != privilege or o != obj or grantee not in ids or (grantable and not g):
                continue
            if col is None or (col == column if column is not None else not grantable):
                return True
        return False

    def supported(self):
        """Grants and role authorizations that rest on an owner."""
        grants, members = set(), set()
        grew = True
        while grew:
            grew = False
            for g in self.grants:
                if g in grants:
                    continue
                ids = self.applicable(g[1])
                ok = OWNER in ids or OBJECTS[g[2]][2] in ids
                for h in grants:
                    if ok:
                        break
                    if h[5] and h[4] == g[4] and h[2] == g[2] and (h[3] is None or h[3] == g[3]) and h[0] in ids:
                        ok = True
                if ok:
                    grants.add(g)
                    grew = True
            for m in self.members:
                if m in members:
                    continue
                ids = self.applicable(m[2])
                ok = m[2] == "_SYSTEM" or OWNER in ids
                for h in members:
                    if ok:
                        break
                    if h[3] and h[0] == m[0] and h[1] in ids:
                        ok = True
                if ok:
                    members.add(m)
                    grew = True
        return grants, members

    def abandon(self, cascade):
        """None, or the SQLSTATE the revocation fails with."""
        grants, members = self.supported()
        if (grants != self.grants or members != self.members) and not cascade:
            return "2BP01"
        self.grants = grants
        self.members = members
        return None

    def administers(self, ids, role):
        return OWNER in ids or any(m[0] == role and m[3] and m[1] in ids for m in self.members)

    def allowed(self, needs, definer=None):
        ids = self.applicable(definer) if definer else self.session()
        return all(self.holds(ids, obj, col, p) for obj, col, p in needs)


class Run:
    def __init__(self, rng, db):
        self.rng = rng
        self.db = db
        self.model = Model()
        self.statements = self.probes = self.denied = self.errors = 0

    def run(self, sql, state=None, apply=None):
        self.statements += 1
        if state:
            expect_error(self.db, sql, state)
            if state == "42501":
                self.denied += 1
            else:
                self.errors += 1
            return False
        self.db.execute(sql)
        if apply:
            apply()
        return True

    def grantee(self):
        return self.rng.choice(USERS + ROLES + ["PUBLIC"])

    def as_someone(self):
        rng, m = self.rng, self.model
        if rng.random() < 0.5:
            user = rng.choice([OWNER] + USERS)
            self.run("SET SESSION AUTHORIZATION '%s'" % user)
            m.user, m.role = user, None
        else:
            role = rng.choice(ROLES + ["NONE"])
            if role == "NONE":
                self.run("SET ROLE NONE")
                m.role = None
                return
            if role not in m.roles:
                self.run("SET ROLE %s" % role, "0P000")
            elif m.user != OWNER and role not in m.applicable(m.user):
                self.run("SET ROLE %s" % role, "0P000")
            else:
                self.run("SET ROLE %s" % role)
                m.role = role

    def role_change(self):
        rng, m = self.rng, self.model
        kind = rng.randrange(5)
        role = rng.choice(ROLES)
        ids = m.session()
        if kind == 0:
            if role in m.roles:
                self.run("CREATE ROLE %s" % role, "42710")
                return
            creator = m.user

            def apply():
                m.roles[role] = creator
                m.members.add((role, creator, "_SYSTEM", True))
            self.run("CREATE ROLE %s" % role, apply=apply)
        elif kind == 1:
            if role not in m.roles:
                self.run("DROP ROLE %s" % role, "42704")
            elif not m.administers(ids, role):
                self.run("DROP ROLE %s" % role, "42501")
            else:
                def apply():
                    del m.roles[role]
                    m.members = set(x for x in m.members if role not in (x[0], x[1], x[2]))
                    m.grants = set(g for g in m.grants if role not in (g[0], g[1]))
                    m.abandon(True)
                    if m.role == role:
                        m.role = None
                self.run("DROP ROLE %s" % role, apply=apply)
        elif kind in (2, 3):
            grantee = self.grantee()
            admin = rng.random() < 0.4
            sql = "GRANT %s TO %s%s" % (role, grantee, " WITH ADMIN OPTION" if admin else "")
            if role not in m.roles:
                self.run(sql, "42704")
            elif not m.administers(ids, role):
                self.run(sql, "42501")
            elif grantee in m.closure({role}):
                self.run(sql, "0LP01")
            else:
                def apply():
                    old = [x for x in m.members if x[:3] == (role, grantee, m.user)]
                    if old and (old[0][3] or not admin):
                        return
                    for x in old:
                        m.members.discard(x)
                    m.members.add((role, grantee, m.user, admin))
                self.run(sql, apply=apply)
        else:
            grantee = self.grantee()
            option = rng.random() < 0.3
            cascade = rng.random() < 0.5
            sql = "REVOKE %s%s FROM %s%s" % ("ADMIN OPTION FOR " if option else "", role, grantee,
                                           " CASCADE" if cascade else rng.choice(["", " RESTRICT"]))
            saved = (set(m.members), set(m.grants))
            for x in [x for x in m.members if x[:3] == (role, grantee, m.user)]:
                m.members.discard(x)
                if option:
                    m.members.add(x[:3] + (False,))
            state = m.abandon(cascade)
            if state:
                m.members, m.grants = saved
            self.run(sql, state)

    def privileges(self, obj):
        kind, columns, _ = OBJECTS[obj]
        if kind != "T":
            return [("USAGE" if kind in "SD" else "EXECUTE", [])]
        chosen = self.rng.sample(TABLE_PRIVILEGES, self.rng.randrange(1, 3))
        out = []
        for p in chosen:
            cols = []
            if p in COLUMN_PRIVILEGES and self.rng.random() < 0.4:
                cols = self.rng.sample(columns, self.rng.randrange(1, len(columns) + 1))
            out.append((p, cols))
        return out

    def object_sql(self, obj):
        kind = OBJECTS[obj][0]
        prefix = {"T": self.rng.choice(["", "TABLE "]), "S": "SEQUENCE ", "D": "DOMAIN ", "F": "FUNCTION "}[kind]
        return prefix + obj

    def grant(self):
        rng, m = self.rng, self.model
        obj = rng.choice(list(OBJECTS))
        privileges = self.privileges(obj)
        grantees = rng.sample(USERS + ROLES + ["PUBLIC"], rng.randrange(1, 3))
        option = rng.random() < 0.4
        by_role = m.role is not None and m.role in m.roles and rng.random() < 0.3
        text = ", ".join(p + (" (%s)" % ", ".join(c) if c else "") for p, c in privileges)
        if rng.random() < 0.15 and OBJECTS[obj][0] == "T":
            text = "ALL PRIVILEGES"
            privileges = [(p, []) for p in TABLE_PRIVILEGES]
        sql = "GRANT %s ON %s TO %s%s%s" % (text, self.object_sql(obj), ", ".join(grantees),
                                           " WITH GRANT OPTION" if option else "",
                                           " GRANTED BY CURRENT_ROLE" if by_role else "")
        grantor = m.role if by_role else m.user
        ids = m.applicable(grantor) if by_role else m.session()
        granted = []
        for p, cols in privileges:
            if cols:
                if not all(m.holds(ids, obj, c, p, True) for c in cols):
                    self.run(sql, "42501")
                    return
                granted += [(p, c) for c in cols]
            elif m.holds(ids, obj, None, p, True):
                granted.append((p, None))
            elif text != "ALL PRIVILEGES":
                self.run(sql, "42501")
                return
        if not granted:
            self.run(sql, "42501")
            return

        def apply():
            for p, c in granted:
                for grantee in grantees:
                    old = [g for g in m.grants if g[:5] == (grantee, grantor, obj, c, p)]
                    if old and (old[0][5] or not option):
                        continue
                    for g in old:
                        m.grants.discard(g)
                    m.grants.add((grantee, grantor, obj, c, p, option))
        self.run(sql, apply=apply)

    def revoke(self):
        rng, m = self.rng, self.model
        obj = rng.choice(list(OBJECTS))
        privileges = self.privileges(obj)
        grantees = rng.sample(USERS + ROLES + ["PUBLIC"], rng.randrange(1, 3))
        option = rng.random() < 0.3
        cascade = rng.random() < 0.5
        text = ", ".join(p + (" (%s)" % ", ".join(c) if c else "") for p, c in privileges)
        sql = "REVOKE %s%s ON %s FROM %s%s" % ("GRANT OPTION FOR " if option else "", text, self.object_sql(obj),
                                             ", ".join(grantees),
                                             " CASCADE" if cascade else rng.choice(["", " RESTRICT"]))
        saved = (set(m.members), set(m.grants))
        for p, cols in privileges:
            for grantee in grantees:
                for g in list(m.grants):
                    if g[:3] != (grantee, m.user, obj) or g[4] != p or (cols and g[3] not in cols):
                        continue
                    m.grants.discard(g)
                    if option:
                        m.grants.add(g[:5] + (False,))
        state = m.abandon(cascade)
        if state:
            m.members, m.grants = saved
        self.run(sql, state)

    def probe(self):
        """A statement whose needs the model knows."""
        rng, m = self.rng, self.model
        probes = [
            ("SELECT a FROM t1", [("t1", None, "SELECT"), ("t1", "a", "SELECT")]),
            ("SELECT * FROM t1", [("t1", None, "SELECT")] + [("t1", c, "SELECT") for c in "abc"]),
            ("SELECT COUNT(*) FROM t1", [("t1", None, "SELECT")]),
            ("SELECT t1.a, t2.b FROM t1, t2 WHERE t1.a = t2.a",
             [("t1", None, "SELECT"), ("t1", "a", "SELECT"), ("t2", None, "SELECT"), ("t2", "a", "SELECT"),
              ("t2", "b", "SELECT")]),
            ("SELECT b FROM t1 WHERE a IN (SELECT a FROM t2)",
             [("t1", None, "SELECT"), ("t1", "a", "SELECT"), ("t1", "b", "SELECT"), ("t2", None, "SELECT"),
              ("t2", "a", "SELECT")]),
            ("INSERT INTO t1 (a) VALUES (1)", [("t1", "a", "INSERT")]),
            ("INSERT INTO t2 VALUES (8, 9)", [("t2", "a", "INSERT"), ("t2", "b", "INSERT")]),
            ("UPDATE t1 SET b = 1", [("t1", "b", "UPDATE")]),
            ("UPDATE t1 SET b = a WHERE c > 0", [("t1", "b", "UPDATE"), ("t1", "a", "SELECT"), ("t1", "c", "SELECT")]),
            ("DELETE FROM t2 WHERE a = 0", [("t2", None, "DELETE"), ("t2", "a", "SELECT")]),
            ("DELETE FROM t2 WHERE FALSE", [("t2", None, "DELETE")]),
            ("SELECT * FROM v1", [("v1", None, "SELECT"), ("v1", "a", "SELECT"), ("v1", "b", "SELECT")]),
            ("SELECT b FROM v1", [("v1", None, "SELECT"), ("v1", "b", "SELECT")]),
            ("SELECT NEXT VALUE FOR q", [("q", None, "USAGE")]),
            ("SELECT f(1)", [("f", None, "EXECUTE")]),
            ("SELECT CAST(1 AS d)", [("d", None, "USAGE")]),
            ("SELECT a FROM s.x", [("s.x", None, "SELECT"), ("s.x", "a", "SELECT")]),
            ("UPDATE s.x SET b = 2", [("s.x", "b", "UPDATE")]),
            ("INSERT INTO t1 (a, b) SELECT a, b FROM t2",
             [("t1", "a", "INSERT"), ("t1", "b", "INSERT"), ("t2", None, "SELECT"), ("t2", "a", "SELECT"),
              ("t2", "b", "SELECT")]),
            ("MERGE INTO t2 USING (VALUES (1, 5)) AS s(a, b) ON t2.a = s.a WHEN MATCHED THEN UPDATE SET b = s.b "
             "WHEN NOT MATCHED THEN INSERT (a, b) VALUES (s.a, s.b)",
             [("t2", None, "SELECT"), ("t2", "a", "SELECT"), ("t2", "b", "UPDATE"), ("t2", "a", "INSERT"),
              ("t2", "b", "INSERT")]),
            ("MERGE INTO t2 USING (VALUES (1)) AS s(a) ON t2.a = s.a WHEN MATCHED THEN DELETE",
             [("t2", None, "SELECT"), ("t2", "a", "SELECT"), ("t2", None, "DELETE")]),
            ("TRUNCATE t2", [("t2", None, "DELETE")]),
            ("SELECT COUNT(*) FROM t1 CROSS JOIN t2", [("t1", None, "SELECT"), ("t2", None, "SELECT")]),
            ("UPDATE t2 SET b = 9 RETURNING a", [("t2", "b", "UPDATE"), ("t2", "a", "SELECT")]),
            ("DELETE FROM t1 WHERE FALSE RETURNING c", [("t1", None, "DELETE"), ("t1", "c", "SELECT")]),
            ("SELECT x.a FROM t1 AS x JOIN v1 AS y ON x.a = y.a",
             [("t1", None, "SELECT"), ("t1", "a", "SELECT"), ("v1", None, "SELECT"), ("v1", "a", "SELECT")]),
        ]
        sql, needs = rng.choice(probes)
        self.probes += 1
        if m.allowed(needs):
            # Changes of probes are kept small: they roll back.
            self.db.execute("BEGIN")
            self.db.execute(sql)
            self.db.execute("ROLLBACK")
            self.statements += 3
        else:
            expect_error(self.db, sql, "42501")
            self.denied += 1

    def views(self):
        """The privilege views against the model."""
        m = self.model
        visible = m.grants if m.user == OWNER else \
            set(g for g in m.grants if g[0] in m.session() or g[1] in m.session())
        expected = sorted((g[1], g[0], "public" if "." not in g[2] else g[2].split(".")[0], g[2].split(".")[-1],
                           g[4], "YES" if g[5] else "NO")
                          for g in visible if OBJECTS[g[2]][0] == "T" and g[3] is None)
        got = sorted(self.db.execute("SELECT grantor, grantee, table_schema, table_name, privilege_type, "
                                     "is_grantable FROM information_schema.table_privileges"))
        assert got == expected, (got, expected)
        expected = sorted((g[1], g[0], g[2].split(".")[-1], g[3], g[4], "YES" if g[5] else "NO")
                          for g in visible if g[3] is not None)
        got = sorted(self.db.execute("SELECT grantor, grantee, table_name, column_name, privilege_type, "
                                     "is_grantable FROM information_schema.column_privileges"))
        assert got == expected, (got, expected)
        expected = sorted((g[1], g[0], g[2], "SEQUENCE" if g[2] == "q" else "DOMAIN", "YES" if g[5] else "NO")
                          for g in visible if OBJECTS[g[2]][0] in "SD")
        got = sorted(self.db.execute("SELECT grantor, grantee, object_name, object_type, is_grantable "
                                     "FROM information_schema.usage_privileges"))
        assert got == expected, (got, expected)
        expected = sorted((g[1], g[0], g[2], g[4], "YES" if g[5] else "NO")
                          for g in visible if OBJECTS[g[2]][0] == "F")
        got = sorted(self.db.execute("SELECT grantor, grantee, routine_name, privilege_type, is_grantable "
                                     "FROM information_schema.routine_privileges"))
        assert got == expected, (got, expected)
        enabled = m.session() - {m.user, "PUBLIC"}
        expected = sorted((g[1], g[0], g[2].split(".")[-1], g[4], "YES" if g[5] else "NO",
                           "YES" if g[4] == "SELECT" else "NO")
                          for g in m.grants if OBJECTS[g[2]][0] == "T" and g[3] is None and
                          (g[0] in enabled or g[1] in enabled))
        got = sorted(self.db.execute("SELECT grantor, grantee, table_name, privilege_type, is_grantable, "
                                     "with_hierarchy FROM information_schema.role_table_grants"))
        assert got == expected, (got, expected)
        ids = m.applicable(m.user)
        expected = sorted((x[1], x[0], "YES" if x[3] else "NO") for x in m.members if x[1] in ids)
        got = sorted(self.db.execute("SELECT grantee, role_name, is_grantable FROM information_schema.applicable_roles"))
        assert got == expected, (got, expected)
        expected = sorted((r,) for r in m.session() - {m.user, "PUBLIC"})
        got = sorted(self.db.execute("SELECT role_name FROM information_schema.enabled_roles"))
        assert got == expected, (got, expected)
        self.probes += 7

    def step(self):
        kind = self.rng.randrange(100)
        if kind < 18:
            self.as_someone()
        elif kind < 30:
            self.role_change()
        elif kind < 52:
            self.grant()
        elif kind < 64:
            self.revoke()
        elif kind < 67:
            self.views()
        else:
            self.probe()


def workload(rng, rounds, folder):
    totals = [0, 0, 0, 0]
    reopened = 0
    for round_number in range(rounds):
        live = os.path.join(folder, "live%d" % round_number) if round_number % 10 == 0 else None
        db = dsadb.connect(live=live) if live else dsadb.connect()
        for sql in SETUP:
            db.execute(sql)
        run = Run(rng, db)
        for _ in range(rng.randrange(80, 240)):
            run.step()
        # PostgreSQL's has_table_privilege, as the model holds them: a
        # table's own privileges (not its columns'), with grant option too.
        for user in USERS:
            ids = run.model.applicable(user)
            for obj in ("t1", "t2", "v1", "s.x"):
                for privilege in ("SELECT", "INSERT", "UPDATE", "DELETE"):
                    for grantable in (False, True):
                        wanted = run.model.holds(ids, obj, "", privilege, grantable)
                        text = privilege + (" WITH GRANT OPTION" if grantable else "")
                        got = db.execute("SELECT has_table_privilege(?, ?, ?)", (user, obj, text))[0][0]
                        assert got == wanted, (user, obj, text, got, wanted)
                        run.probes += 1
            for role in ROLES:
                if role in run.model.roles:
                    got = db.execute("SELECT pg_has_role(?, ?, 'MEMBER')", (user, role))[0][0]
                    assert got == (role in ids), (user, role, got)
                    run.probes += 1
        totals[0] += run.statements
        totals[1] += run.probes
        totals[2] += run.denied
        totals[3] += run.errors
        if live:
            # The roles and grants outlive the session.
            snap = os.path.join(folder, "round%d.snap" % round_number)
            db.execute("SET SESSION AUTHORIZATION 'dsadb'")
            run.model.user, run.model.role = OWNER, None
            expected = [sorted(db.execute("SELECT grantor, grantee, table_name, privilege_type, is_grantable "
                                          "FROM information_schema.table_privileges")),
                        sorted(db.execute("SELECT * FROM information_schema.applicable_roles"))]
            db.save(snap)
            db.close()
            for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
                got = [sorted(opened.execute("SELECT grantor, grantee, table_name, privilege_type, is_grantable "
                                             "FROM information_schema.table_privileges")),
                       sorted(opened.execute("SELECT * FROM information_schema.applicable_roles"))]
                assert got == expected, (got, expected)
                # Privileges still decide, as the model says.
                for user in USERS:
                    opened.execute("SET SESSION AUTHORIZATION '%s'" % user)
                    run.model.user = user
                    needs = [("t1", None, "SELECT"), ("t1", "a", "SELECT")]
                    if run.model.allowed(needs):
                        opened.execute("SELECT a FROM t1")
                    else:
                        expect_error(opened, "SELECT a FROM t1", "42501")
                run.model.user = OWNER
                opened.integrity_check()
                opened.close()
                reopened += 1
        else:
            db.close()
    return totals, reopened


def rules(folder):
    db = dsadb.connect()
    checks = 0

    def ok(sql, expected=None):
        nonlocal checks
        got = db.execute(sql)
        if expected is not None:
            assert got == expected, (sql, got, expected)
        checks += 1

    def fails(sql, state):
        nonlocal checks
        expect_error(db, sql, state)
        checks += 1

    def be(user):
        db.execute("SET SESSION AUTHORIZATION '%s'" % user)

    for sql in SETUP:
        db.execute(sql)
    # The database owner holds everything; others start with nothing.
    ok("SELECT CURRENT_USER, SYSTEM_USER", [("dsadb", "dsadb")])
    be("ann")
    for sql in ["SELECT a FROM t1", "INSERT INTO t1 (a) VALUES (1)", "UPDATE t1 SET a = 1", "DELETE FROM t1",
                "TRUNCATE t1", "SELECT NEXT VALUE FOR q", "SELECT f(1)", "SELECT CAST(1 AS d)", "SELECT * FROM v1",
                "CREATE TABLE ann_t (x INTEGER)", "DROP TABLE t1", "ALTER TABLE t1 ADD COLUMN z INTEGER",
                "CREATE INDEX t1a ON t1 (a)", "CREATE VIEW w AS SELECT 1 AS one",
                "CREATE SCHEMA other AUTHORIZATION bob", "GRANT SELECT ON t1 TO bob"]:
        fails(sql, "42501")
    # Users may create their own schemas, and own what is in them.
    ok("CREATE SCHEMA ann")
    ok("CREATE TABLE ann.mine (x INTEGER)")
    ok("SELECT table_schema, table_name FROM information_schema.tables", [("ann", "mine")])
    ok("INSERT INTO ann.mine VALUES (1)")
    ok("GRANT SELECT ON ann.mine TO bob")
    be("bob")
    ok("SELECT x FROM ann.mine", [(1,)])
    fails("INSERT INTO ann.mine VALUES (2)", "42501")
    fails("DROP TABLE ann.mine", "42501")
    fails("DROP SCHEMA ann CASCADE", "42501")
    be("dsadb")
    ok("SELECT schema_owner FROM information_schema.schemata WHERE schema_name = 'ann'", [("ann",)])

    # information_schema shows each user what it may use.
    be("bob")
    ok("SELECT table_schema, table_name FROM information_schema.tables ORDER BY 1, 2", [("ann", "mine")])
    ok("SELECT column_name FROM information_schema.columns", [("x",)])
    be("dsadb")
    ok("SELECT COUNT(*) FROM information_schema.tables WHERE table_name IN ('mine', 't1')", [(2,)])

    # Views, functions and triggers use their owner's privileges.
    ok("CREATE TABLE ann.log (m TEXT)")
    ok("GRANT SELECT (a) ON t1 TO ann")
    be("ann")
    ok("CREATE VIEW ann.va AS SELECT a FROM t1")
    fails("CREATE VIEW ann.vb AS SELECT b FROM t1", "42501")
    ok("CREATE FUNCTION ann.total() RETURNS INTEGER RETURN (SELECT SUM(a) FROM t1)")
    ok("GRANT SELECT ON ann.va TO cy")
    ok("GRANT EXECUTE ON FUNCTION ann.total TO cy")
    be("cy")
    ok("SELECT a FROM ann.va ORDER BY a", [(1,), (4,)])
    ok("SELECT ann.total()", [(5,)])
    fails("SELECT a FROM t1", "42501")
    # The owner losing a privilege takes it from the definitions.
    be("dsadb")
    ok("REVOKE SELECT (a) ON t1 FROM ann")
    be("cy")
    fails("SELECT a FROM ann.va", "42501")
    fails("SELECT ann.total()", "42501")
    be("dsadb")
    ok("GRANT SELECT ON t1 TO ann")
    be("cy")
    ok("SELECT COUNT(*) FROM ann.va", [(2,)])
    # A trigger runs with its owner's privileges, on its owner's TRIGGER.
    be("ann")
    fails("CREATE TRIGGER ann.audit AFTER INSERT ON t2 FOR EACH ROW INSERT INTO ann.log VALUES ('row')", "42501")
    be("dsadb")
    ok("GRANT TRIGGER, INSERT ON t2 TO ann")
    be("ann")
    ok("CREATE TRIGGER ann.audit AFTER INSERT ON t2 FOR EACH ROW INSERT INTO ann.log VALUES ('row')")
    ok("INSERT INTO t2 VALUES (5, 5)")
    ok("SELECT COUNT(*) FROM ann.log", [(1,)])
    be("dsadb")
    ok("INSERT INTO t2 VALUES (6, 6)")
    ok("SELECT COUNT(*) FROM ann.log", [(2,)])

    # REFERENCES and USAGE in definitions.
    be("ann")
    fails("CREATE TABLE ann.child (k INTEGER REFERENCES t2 (a))", "42501")
    fails("CREATE TABLE ann.typed (k d)", "42501")
    be("dsadb")
    ok("GRANT REFERENCES (a) ON t2 TO ann")
    ok("GRANT USAGE ON DOMAIN d TO ann")
    be("ann")
    ok("CREATE TABLE ann.typed (k d)")
    fails("CREATE TABLE ann.child (k INTEGER REFERENCES t2 (b))", "42501")
    be("dsadb")
    ok("CREATE TABLE keyed (k INTEGER PRIMARY KEY)")
    be("ann")
    fails("CREATE TABLE ann.child (k INTEGER REFERENCES keyed)", "42501")
    be("dsadb")
    ok("GRANT REFERENCES ON keyed TO ann")
    be("ann")
    ok("CREATE TABLE ann.child (k INTEGER REFERENCES keyed)")

    # Grant options, GRANTED BY, and chains that rest on the owner.
    be("dsadb")
    ok("GRANT SELECT ON t2 TO bob WITH GRANT OPTION")
    be("bob")
    ok("GRANT SELECT ON t2 TO cy WITH GRANT OPTION")
    be("cy")
    ok("GRANT SELECT ON t2 TO dee")
    ok("GRANT SELECT ON t2 TO bob")
    be("dsadb")
    fails("REVOKE SELECT ON t2 FROM bob", "2BP01")
    fails("REVOKE SELECT ON t2 FROM bob RESTRICT", "2BP01")
    ok("REVOKE GRANT OPTION FOR SELECT ON t2 FROM bob CASCADE")
    # cy's grants rested on bob's option: dee's goes, and so does cy's to
    # bob, as no cycle supports itself.
    ok("SELECT grantor, grantee, is_grantable FROM information_schema.table_privileges "
       "WHERE table_name = 't2' AND privilege_type = 'SELECT' ORDER BY 1, 2", [("dsadb", "bob", "NO")])
    be("bob")
    fails("GRANT SELECT ON t2 TO zed", "42501")
    be("dsadb")
    ok("GRANT SELECT (a) ON t1 TO bob WITH GRANT OPTION")
    be("bob")
    ok("GRANT SELECT (a) ON t1 TO cy")
    fails("GRANT SELECT ON t1 TO cy", "42501")
    fails("GRANT SELECT (b) ON t1 TO cy", "42501")
    be("dsadb")

    # Roles: ADMIN OPTION, nesting, cycles, SET ROLE and enabled roles.
    ok("CREATE ROLE clerk")
    ok("CREATE ROLE manager")
    fails("CREATE ROLE clerk", "42710")
    fails("CREATE ROLE PUBLIC", "42939")
    ok("GRANT clerk TO manager")
    fails("GRANT manager TO clerk", "0LP01")
    fails("GRANT clerk TO clerk", "0LP01")
    ok("GRANT DELETE ON t2 TO clerk")
    ok("GRANT manager TO eve WITH ADMIN OPTION")
    be("eve")
    fails("DELETE FROM t2 WHERE a = 0", "42501")
    ok("SET ROLE manager")
    ok("SELECT role_name FROM information_schema.enabled_roles ORDER BY 1", [("clerk",), ("manager",)])
    ok("DELETE FROM t2 WHERE FALSE")
    ok("GRANT manager TO fay")
    fails("GRANT clerk TO fay", "42501")
    fails("SET ROLE nobody", "0P000")
    ok("SET ROLE NONE")
    # A role that an applicable role contains is applicable too (4.41.4).
    ok("SET ROLE clerk")
    ok("SELECT role_name FROM information_schema.enabled_roles", [("clerk",)])
    be("dsadb")
    ok("REVOKE manager FROM eve CASCADE")
    ok("SELECT grantee, role_name FROM information_schema.applicable_roles WHERE role_name = 'manager' "
       "ORDER BY 1", [("dsadb", "manager")])
    be("eve")
    fails("SET ROLE manager", "0P000")
    be("dsadb")
    ok("DROP ROLE manager")
    ok("SELECT COUNT(*) FROM information_schema.applicable_roles WHERE role_name = 'manager'", [(0,)])
    fails("DROP ROLE manager", "42704")
    ok("CREATE SCHEMA owned AUTHORIZATION clerk")
    fails("DROP ROLE clerk", "2BP01")
    ok("DROP SCHEMA owned")
    ok("DROP ROLE clerk")

    # Drops revoke, renames carry along, and new objects start clean.
    ok("CREATE TABLE gone (a INTEGER, b INTEGER)")
    ok("GRANT SELECT ON gone TO bob")
    ok("GRANT UPDATE (b) ON gone TO bob")
    ok("ALTER TABLE gone RENAME COLUMN b TO c")
    ok("SELECT column_name FROM information_schema.column_privileges WHERE table_name = 'gone'", [("c",)])
    ok("ALTER TABLE gone RENAME TO kept")
    ok("SELECT table_name FROM information_schema.table_privileges WHERE grantee = 'bob' AND table_name "
       "IN ('gone', 'kept')", [("kept",)])
    ok("ALTER TABLE kept DROP COLUMN c")
    ok("SELECT COUNT(*) FROM information_schema.column_privileges WHERE table_name = 'kept'", [(0,)])
    ok("DROP TABLE kept")
    ok("SELECT COUNT(*) FROM information_schema.table_privileges WHERE table_name = 'kept'", [(0,)])
    ok("CREATE TABLE kept (a INTEGER)")
    be("bob")
    fails("SELECT a FROM kept", "42501")
    be("dsadb")
    # A rolled-back grant is gone, and its privilege with it.
    ok("BEGIN")
    ok("GRANT SELECT ON kept TO bob")
    ok("ROLLBACK")
    be("bob")
    fails("SELECT a FROM kept", "42501")
    # ...and so is a rolled-back role, though the session saw it.
    ok("BEGIN")
    ok("CREATE ROLE fleeting")
    ok("SELECT role_name FROM information_schema.applicable_roles WHERE role_name = 'fleeting'", [("fleeting",)])
    ok("ROLLBACK")
    fails("SET ROLE fleeting", "0P000")
    be("dsadb")

    # Hidden tables are no statement's, and GRANT is checked like any.
    ok("SELECT COUNT(*) FROM information_schema.columns WHERE column_name IN ('creator', 'grantable')", [(0,)])
    fails('SELECT * FROM ".grants"', "42P01")
    fails('DROP TABLE ".roles"', "42P01")
    fails("GRANT SELECT ON nothing TO bob", "42P01")
    fails("GRANT USAGE ON t1 TO bob", "0LP01")
    fails("GRANT SELECT ON SEQUENCE t1 TO bob", "42P01")
    fails("GRANT SELECT ON q TO bob", "42P01")
    fails("GRANT EXECUTE ON TABLE f TO bob", "42P01")
    fails("GRANT USAGE ON TABLE d TO bob", "42P01")
    ok("DECLARE LOCAL TEMPORARY TABLE tt (x INTEGER)")
    fails("GRANT SELECT ON MODULE.tt TO bob", "42P01")
    # GRANT is a schema element (11.1), run in the new schema.
    ok("CREATE SCHEMA se CREATE TABLE e (x INTEGER) GRANT SELECT ON e TO bob")
    be("bob")
    ok("SELECT COUNT(*) FROM se.e", [(0,)])
    be("dsadb")
    fails("GRANT SELECT (nothing) ON t1 TO bob", "42703")
    fails("GRANT ADMIN OPTION FOR clerk TO bob", "42601")
    fails("GRANT SELECT ON t1 TO bob WITH ADMIN OPTION", "42601")
    fails("GRANT clerk TO bob WITH GRANT OPTION", "42601")
    fails("GRANT SELECT ON t1 TO bob GRANTED BY CURRENT_ROLE", "0L000")
    ok("BEGIN READ ONLY")
    fails("GRANT SELECT ON t1 TO bob", "25006")
    # A temporary table is still the session's to drop.
    ok("DECLARE LOCAL TEMPORARY TABLE scratch2 (x INTEGER)")
    ok("DROP TABLE MODULE.scratch2")
    ok("ROLLBACK")
    # An index is its table's owner's.
    ok("CREATE INDEX t1b ON t1 (b)")
    be("ann")
    fails("DROP INDEX t1b", "42501")
    be("dsadb")
    ok("DROP INDEX t1b")
    # A drop that fails leaves no transaction behind.
    fails("DROP TABLE keyed", "2BP01")
    ok("BEGIN")
    ok("ROLLBACK")
    ok("SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY")
    fails("GRANT SELECT ON t1 TO bob", "25006")
    fails("CREATE ROLE readers", "25006")
    ok("SET SESSION CHARACTERISTICS AS TRANSACTION READ WRITE")
    ok("SET TRANSACTION READ ONLY")
    fails("REVOKE SELECT ON t1 FROM bob", "25006")

    # A statement prepared once is checked again for each user and grant.
    ok("SELECT a FROM public.t2")
    be("nat")
    fails("SELECT a FROM public.t2", "42501")
    be("dsadb")
    ok("GRANT SELECT ON public.t2 TO PUBLIC")
    be("nat")
    ok("SELECT a FROM public.t2")
    be("dsadb")
    ok("REVOKE SELECT ON public.t2 FROM PUBLIC")
    be("nat")
    fails("SELECT a FROM public.t2", "42501")
    be("bob")

    # A session's temporary tables and cursors are its own.
    ok("DECLARE LOCAL TEMPORARY TABLE scratch (x INTEGER) ON COMMIT PRESERVE ROWS")
    ok("INSERT INTO MODULE.scratch VALUES (7)")
    ok("SELECT x FROM MODULE.scratch", [(7,)])
    be("dsadb")
    ok("GRANT SELECT (a) ON t1 TO bob")
    be("bob")
    ok("DECLARE c CURSOR FOR SELECT a FROM t1 ORDER BY a")
    ok("OPEN c")
    ok("FETCH NEXT FROM c", [(1,)])
    ok("CLOSE c")
    ok("DECLARE d CURSOR FOR SELECT b FROM t1")
    fails("OPEN d", "42501")

    # A schema a role owns is its enabled members'.
    be("dsadb")
    ok("CREATE ROLE builders")
    ok("CREATE SCHEMA bs AUTHORIZATION builders")
    ok("GRANT builders TO gil")
    be("gil")
    fails("CREATE TABLE bs.t (x INTEGER)", "42501")
    ok("SET ROLE builders")
    ok("CREATE TABLE bs.t (x INTEGER)")
    ok("INSERT INTO bs.t VALUES (1)")

    # Dropping a role takes what its grant options supported, and the
    # session's role if it was the one.
    be("dsadb")
    ok("CREATE ROLE lender")
    ok("GRANT SELECT ON t2 TO lender WITH GRANT OPTION")
    ok("GRANT lender TO hal")
    be("hal")
    fails("GRANT SELECT ON t2 TO ida", "42501")
    ok("SET ROLE lender")
    ok("GRANT SELECT ON t2 TO ida")
    # A grant by the role is the role's, and so is a role table grant.
    ok("GRANT SELECT ON t2 TO jo GRANTED BY CURRENT_ROLE")
    ok("SELECT grantor, grantee, privilege_type FROM information_schema.role_table_grants WHERE grantee = 'jo'",
       [("lender", "jo", "SELECT")])
    be("dsadb")
    ok("SELECT COUNT(*) FROM information_schema.table_privileges WHERE grantee = 'ida'", [(1,)])
    ok("SET ROLE lender")
    ok("SELECT CURRENT_ROLE", [("lender",)])
    ok("DROP ROLE lender")
    ok("SELECT CURRENT_ROLE", [(None,)])
    ok("SELECT COUNT(*) FROM information_schema.table_privileges WHERE grantee = 'ida'", [(0,)])

    # ADMIN OPTION, granted again, is added; revoked, it takes what it
    # supported; only it makes an authorization administrable.
    ok("CREATE ROLE desk")
    ok("GRANT desk TO jo")
    ok("SELECT grantee, is_grantable FROM information_schema.applicable_roles WHERE role_name = 'desk' "
       "AND grantee = 'jo'", [])
    ok("GRANT desk TO jo WITH ADMIN OPTION")
    be("jo")
    ok("SELECT role_name, is_grantable FROM information_schema.applicable_roles WHERE grantee = 'jo'",
       [("desk", "YES")])
    ok("SELECT role_name FROM information_schema.administrable_role_authorizations", [("desk",)])
    ok("GRANT desk TO kim")
    be("kim")
    ok("SELECT COUNT(*) FROM information_schema.administrable_role_authorizations", [(0,)])
    ok("SELECT role_name FROM information_schema.applicable_roles", [("desk",)])
    be("dsadb")
    fails("REVOKE ADMIN OPTION FOR desk FROM jo", "2BP01")
    ok("REVOKE ADMIN OPTION FOR desk FROM jo CASCADE")
    be("jo")
    ok("SELECT role_name, is_grantable FROM information_schema.applicable_roles WHERE grantee = 'jo'",
       [("desk", "NO")])
    be("kim")
    ok("SELECT COUNT(*) FROM information_schema.applicable_roles", [(0,)])
    be("dsadb")

    # A column's grant option supports grants of that column only; REVOKE
    # of a column leaves the others.
    ok("GRANT SELECT (a, b) ON t2 TO lee WITH GRANT OPTION")
    be("lee")
    ok("GRANT SELECT (b) ON t2 TO mo")
    be("dsadb")
    fails("REVOKE GRANT OPTION FOR SELECT (b) ON t2 FROM lee", "2BP01")
    ok("REVOKE SELECT (a) ON t2 FROM lee")
    ok("SELECT grantee, column_name, is_grantable FROM information_schema.column_privileges "
       "WHERE table_name = 't2' AND grantee IN ('lee', 'mo') ORDER BY 1, 2", [("lee", "b", "YES"), ("mo", "b", "NO")])
    # What others are granted is not shown; the session's temporary
    # tables are.
    be("mo")
    ok("SELECT table_name FROM information_schema.tables ORDER BY 1", [("scratch",), ("t2",), ("tt",)])

    # A table's own rules (CHECK, generation, defaults, keys) read nothing
    # for the user; ON CONFLICT DO UPDATE needs UPDATE of what it sets,
    # INSERT ... DEFAULT VALUES INSERT on some column of the table.
    be("dsadb")
    ok("CREATE TABLE kv (k INTEGER PRIMARY KEY, v INTEGER CHECK (v < 100), w INTEGER GENERATED ALWAYS AS (v * 2), "
       "z INTEGER DEFAULT 5)")
    ok("GRANT INSERT (k, v) ON kv TO pat")
    ok("CREATE TABLE plain (z INTEGER DEFAULT 1)")
    ok("GRANT INSERT (z) ON plain TO pat")
    be("pat")
    ok("INSERT INTO kv (k, v) VALUES (1, 1)")
    fails("INSERT INTO kv (k, v) VALUES (2, 200)", "23514")
    fails("INSERT INTO kv (k, v) VALUES (1, 2) ON CONFLICT (k) DO UPDATE SET v = 3", "42501")
    ok("INSERT INTO plain DEFAULT VALUES")
    ok("INSERT INTO plain (z) VALUES (2)")
    ok("WITH t1 AS (SELECT 1 AS a) SELECT a FROM t1", [(1,)])
    be("dsadb")
    ok("GRANT UPDATE (v) ON kv TO pat")
    be("pat")
    ok("INSERT INTO kv (k, v) VALUES (1, 2) ON CONFLICT (k) DO UPDATE SET v = 3")
    be("dsadb")
    ok("SELECT k, v, w, z FROM kv", [(1, 3, 6, 5)])

    # MERGE needs INSERT for what it inserts and UPDATE for what it sets.
    ok("CREATE TABLE m (a INTEGER, b INTEGER)")
    ok("INSERT INTO m VALUES (1, 1)")
    ok("GRANT SELECT (a), UPDATE (a, b) ON m TO quin")
    ok("GRANT SELECT (a), INSERT (a, b) ON m TO rex")
    merge = ("MERGE INTO m USING (VALUES (%d, 5)) AS s(a, b) ON m.a = s.a WHEN MATCHED THEN UPDATE SET b = s.b "
             "WHEN NOT MATCHED THEN INSERT (a, b) VALUES (s.a, s.b)")
    be("quin")
    fails(merge % 2, "42501")
    ok("MERGE INTO m USING (VALUES (1, 5)) AS s(a, b) ON m.a = s.a WHEN MATCHED THEN UPDATE SET b = s.b")
    be("rex")
    fails(merge % 2, "42501")
    ok("MERGE INTO m USING (VALUES (2, 5)) AS s(a, b) ON m.a = s.a WHEN NOT MATCHED THEN INSERT (a, b) "
       "VALUES (s.a, s.b)")
    be("dsadb")
    ok("SELECT a, b FROM m ORDER BY a", [(1, 5), (2, 5)])

    # A change through a view needs the view's privilege; its owner needs
    # the base table's.
    ok("GRANT UPDATE ON v1 TO sal")
    ok("GRANT SELECT ON v1 TO sal")
    be("sal")
    ok("UPDATE v1 SET b = 9 WHERE a = 1")
    fails("UPDATE t1 SET b = 9", "42501")
    fails("DELETE FROM v1", "42501")
    fails("INSERT INTO v1 VALUES (7, 7)", "42501")
    be("dsadb")
    ok("SELECT b FROM t1 WHERE a = 1", [(9,)])
    ok("GRANT UPDATE ON v1 TO tia")
    be("tia")
    fails("UPDATE v1 SET b = 8 WHERE a = 1", "42501")
    ok("UPDATE v1 SET b = 8")
    be("dsadb")

    # PostgreSQL's schema privileges are kept and reported; ON ALL ... IN
    # SCHEMA grants on each object there now; a schema's grants go with it.
    ok("CREATE SCHEMA shop")
    ok("CREATE TABLE shop.items (id INTEGER)")
    ok("CREATE VIEW shop.cheap AS SELECT id FROM shop.items")
    ok("CREATE SEQUENCE shop.numbers")
    ok("CREATE FUNCTION shop.one() RETURNS INTEGER RETURN 1")
    ok("CREATE FUNCTION shop.one(x INTEGER) RETURNS INTEGER RETURN x")
    ok("CREATE PROCEDURE shop.nothing() BEGIN END")
    ok("GRANT USAGE ON SCHEMA shop TO dee")
    ok("GRANT ALL ON SCHEMA shop TO eve WITH GRANT OPTION")
    ok("SELECT has_schema_privilege('dee', 'shop', 'USAGE'), has_schema_privilege('dee', 'shop', 'CREATE'), "
       "has_schema_privilege('eve', 'shop', 'CREATE WITH GRANT OPTION')", [(True, False, True)])
    ok("GRANT SELECT ON ALL TABLES IN SCHEMA shop TO dee")
    ok("GRANT USAGE ON ALL SEQUENCES IN SCHEMA shop TO dee")
    ok("GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA shop TO dee")
    ok("SELECT table_name FROM information_schema.table_privileges WHERE grantee = 'dee' ORDER BY 1",
       [("cheap",), ("items",)])
    be("dee")
    ok("SELECT id FROM shop.cheap", [])
    ok("SELECT shop.one(), shop.one(2)", [(1, 2)])
    ok("SELECT NEXT VALUE FOR shop.numbers", [(1,)])
    fails("CALL shop.nothing()", "42501")
    fails("INSERT INTO shop.items VALUES (1)", "42501")
    # CREATE on a schema is kept, but creating there needs owning the
    # schema: its objects are its owner's.
    be("eve")
    fails("CREATE TABLE shop.mine (x INTEGER)", "42501")
    be("dsadb")
    fails("GRANT USAGE ON ALL TABLES IN SCHEMA shop TO dee", "0LP01")
    fails("GRANT SELECT (id) ON ALL TABLES IN SCHEMA shop TO dee", "42601")
    fails("GRANT USAGE ON SCHEMA nowhere TO dee", "3F000")
    ok("GRANT EXECUTE ON ALL PROCEDURES IN SCHEMA shop TO dee")
    be("dee")
    ok("CALL shop.nothing()")
    be("dsadb")
    ok("REVOKE SELECT ON ALL TABLES IN SCHEMA shop FROM dee")
    ok("SELECT count(*) FROM information_schema.table_privileges WHERE grantee = 'dee'", [(0,)])
    ok("REVOKE CREATE ON SCHEMA shop FROM eve")
    ok("SELECT has_schema_privilege('eve', 'shop', 'CREATE'), has_schema_privilege('eve', 'shop', 'USAGE')",
       [(False, True)])
    ok("DROP SCHEMA shop CASCADE")
    ok("CREATE SCHEMA shop")
    ok("SELECT has_schema_privilege('eve', 'shop', 'USAGE'), has_schema_privilege('dee', 'shop', 'USAGE')",
       [(False, False)])

    # PostgreSQL's ALTER DEFAULT PRIVILEGES: what a creator's new objects
    # get, everywhere or in a schema, granted by the creator.
    ok("CREATE SCHEMA shelf")
    ok("ALTER DEFAULT PRIVILEGES IN SCHEMA shelf GRANT SELECT ON TABLES TO fay")
    ok("ALTER DEFAULT PRIVILEGES GRANT USAGE ON SEQUENCES TO fay WITH GRANT OPTION")
    ok("ALTER DEFAULT PRIVILEGES GRANT EXECUTE ON FUNCTIONS TO PUBLIC")
    ok("ALTER DEFAULT PRIVILEGES GRANT USAGE ON SCHEMAS TO fay")
    fails("ALTER DEFAULT PRIVILEGES IN SCHEMA shelf GRANT USAGE ON SCHEMAS TO fay", "0LP01")
    fails("ALTER DEFAULT PRIVILEGES GRANT EXECUTE ON TABLES TO fay", "0LP01")
    fails("ALTER DEFAULT PRIVILEGES GRANT SELECT (id) ON TABLES TO fay", "42601")
    ok("CREATE TABLE shelf.books (id INTEGER)")
    ok("CREATE TABLE loose (id INTEGER)")
    ok("CREATE SEQUENCE shelf.numbers")
    ok("CREATE FUNCTION shelf.two() RETURNS INTEGER RETURN 2")
    ok("CREATE SCHEMA rack")
    ok("SELECT pg_get_userbyid(defaclrole), defaclobjtype, defaclacl FROM pg_default_acl ORDER BY 2",
       [("dsadb", "S", ["fay=U*/dsadb"]), ("dsadb", "f", ["=X/dsadb"]), ("dsadb", "n", ["fay=U/dsadb"]),
        ("dsadb", "r", ["fay=r/dsadb"])])
    be("fay")
    ok("SELECT id FROM shelf.books", [])
    fails("SELECT id FROM loose", "42501")
    ok("SELECT NEXT VALUE FOR shelf.numbers", [(1,)])
    ok("GRANT USAGE ON SEQUENCE shelf.numbers TO gus")
    ok("SELECT shelf.two()", [(2,)])
    ok("SELECT has_schema_privilege('rack', 'USAGE'), has_schema_privilege('shelf', 'USAGE')", [(True, False)])
    fails("ALTER DEFAULT PRIVILEGES FOR ROLE dsadb GRANT SELECT ON TABLES TO fay", "42501")
    ok("ALTER DEFAULT PRIVILEGES GRANT SELECT ON TABLES TO gus")
    be("dsadb")
    ok("ALTER DEFAULT PRIVILEGES IN SCHEMA shelf REVOKE SELECT ON TABLES FROM fay")
    ok("CREATE TABLE shelf.more (id INTEGER)")
    be("fay")
    fails("SELECT id FROM shelf.more", "42501")
    be("dsadb")
    ok("ALTER DEFAULT PRIVILEGES REVOKE EXECUTE ON FUNCTIONS FROM PUBLIC")
    ok("ALTER DEFAULT PRIVILEGES REVOKE GRANT OPTION FOR USAGE ON SEQUENCES FROM fay")
    ok("SELECT defaclacl FROM pg_default_acl WHERE defaclobjtype = 'S'", [(["fay=U/dsadb"],)])
    ok("ALTER DEFAULT PRIVILEGES REVOKE ALL ON SEQUENCES FROM fay")
    ok("ALTER DEFAULT PRIVILEGES REVOKE ALL ON SCHEMAS FROM fay")
    ok("SELECT defaclobjtype, defaclacl FROM pg_default_acl", [("r", ["gus=r/fay"])])

    # Everything persists: live log, snapshot, paged reader.
    live = os.path.join(folder, "rules-live")
    kept = dsadb.connect(live=live)
    for sql in SETUP + ["CREATE ROLE reader", "GRANT reader TO bob", "GRANT SELECT (a) ON t1 TO reader",
                        "GRANT EXECUTE ON FUNCTION f TO PUBLIC", "CREATE SCHEMA kept",
                        "GRANT USAGE ON SCHEMA kept TO bob",
                        "ALTER DEFAULT PRIVILEGES IN SCHEMA kept GRANT SELECT ON TABLES TO bob"]:
        kept.execute(sql)
    snap = os.path.join(folder, "rules.snap")
    kept.save(snap)
    kept.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        opened.execute("SET SESSION AUTHORIZATION 'bob'")
        expect_error(opened, "SELECT a FROM t1", "42501")
        opened.execute("SET ROLE reader")
        assert opened.execute("SELECT a FROM t1 ORDER BY a") == [(1,), (4,)]
        expect_error(opened, "SELECT b FROM t1", "42501")
        assert opened.execute("SELECT f(41)") == [(42,)]
        assert opened.execute("SELECT has_schema_privilege('bob', 'kept', 'USAGE')") == [(True,)]
        assert opened.execute("SELECT defaclacl FROM pg_default_acl") == [(["bob=r/dsadb"],)]
        opened.close()
        checks += 6
    db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "9701")))
    with tempfile.TemporaryDirectory() as folder:
        totals, reopened = workload(rng, int(os.environ.get("DSADB_ROUNDS", "300")), folder)
        checks = rules(folder)
    print("privileges: %d statements and %d probes over the model, %d denied, %d other expected errors, "
          "%d reopened databases, %d rule checks" % (totals[0], totals[1], totals[2], totals[3], reopened, checks))


if __name__ == "__main__":
    main()
