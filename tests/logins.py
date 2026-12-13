#!/usr/bin/env python3
"""Password logins (login.c, authorization.c's ".logins").

A SCRAM-SHA-256 client written here from RFC 5802 and 7677 (hashlib's
PBKDF2 and HMAC, its own nonces) runs the exchange against
db_login_start and db_login_scram for random users and passwords, and
checks the server's signature as a real client does; db_login_password
is the password method. Whether a login succeeds is predicted from a
model of the roles: their passwords, LOGIN or NOLOGIN, VALID UNTIL,
ALTER ROLE by the owner and by the role itself, rolled back changes,
DROP ROLE, verifiers given as passwords (PostgreSQL's SCRAM form and its
md5 hashes), SASLprep of non-ASCII passwords. Malformed client messages
must fail as malformed, never succeed. db_session_login and SET SESSION
AUTHORIZATION follow PostgreSQL's rules. A live database is reopened,
and dumped into another, between rounds: the logins must survive both.

Usage: logins.py LIBDSADB.so PROGRAM [rounds [seed]]
"""
import base64
import ctypes
import hashlib
import hmac
import os
import random
import subprocess
import sys
import tempfile
import unicodedata

DB_OK, DB_ROW, DB_DONE = 0, 1, 2
DB_SYNTAX, DB_NOT_FOUND, DB_DENIED = -4, -7, -16
CHECKS = [0]


def check(got, want, context):
    assert got == want, (context, got, want)
    CHECKS[0] += 1


class Text(ctypes.Structure):
    _fields_ = [("data", ctypes.c_char_p), ("size", ctypes.c_size_t)]


class Vector(ctypes.Structure):
    _fields_ = [("type", ctypes.c_int), ("valid", ctypes.POINTER(ctypes.c_ubyte)),
                ("integers", ctypes.POINTER(ctypes.c_long)), ("texts", ctypes.POINTER(Text)),
                ("reals", ctypes.POINTER(ctypes.c_double))]


class Batch(ctypes.Structure):
    _fields_ = [("row_count", ctypes.c_size_t), ("column_count", ctypes.c_size_t),
                ("columns", ctypes.POINTER(Vector))]


class Error(ctypes.Structure):
    _fields_ = [("code", ctypes.c_int), ("offset", ctypes.c_size_t), ("message", ctypes.c_char * 192),
                ("sqlstate", ctypes.c_char * 6)]


def load(path):
    lib = ctypes.CDLL(path)
    vp = ctypes.c_void_p
    for name, args, res in (
            ("db_open", [vp, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_open_live", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_close", [vp], ctypes.c_int),
            ("db_prepare", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_execute", [vp], ctypes.c_int),
            ("db_next", [vp, ctypes.POINTER(ctypes.POINTER(Batch))], ctypes.c_int),
            ("db_finalize", [vp], None),
            ("db_session_new", [vp, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_session_use", [vp, vp], ctypes.c_int),
            ("db_session_free", [vp, vp], ctypes.c_int),
            ("db_session_login", [vp, ctypes.c_char_p], ctypes.c_int),
            ("db_login_start", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
            ("db_login_scram", [vp, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
                                ctypes.POINTER(ctypes.c_int)], ctypes.c_int),
            ("db_login_password", [vp, ctypes.c_char_p], ctypes.c_int),
            ("db_login_free", [vp], None),
            ("db_last_error", [vp], ctypes.POINTER(Error))):
        f = getattr(lib, name)
        f.argtypes = args
        f.restype = res
    return lib


class Failure(Exception):
    def __init__(self, code, state, message):
        Exception.__init__(self, "%s %s %s" % (code, state, message))
        self.code, self.state, self.message = code, state, message


class Database:
    def __init__(self, lib, live=None):
        self.lib = lib
        self.handle = ctypes.c_void_p()
        status = (lib.db_open_live(None, live.encode(), ctypes.byref(self.handle)) if live
                  else lib.db_open(None, ctypes.byref(self.handle)))
        assert status == DB_OK, status

    def failure(self):
        e = self.lib.db_last_error(self.handle).contents
        return Failure(e.code, e.sqlstate.decode(), e.message.decode())

    def run(self, sql):
        stmt = ctypes.c_void_p()
        if self.lib.db_prepare(self.handle, sql.encode(), ctypes.byref(stmt)) != DB_OK:
            raise self.failure()
        try:
            if self.lib.db_execute(stmt) != DB_OK:
                raise self.failure()
            rows = []
            batch = ctypes.POINTER(Batch)()
            while True:
                status = self.lib.db_next(stmt, ctypes.byref(batch))
                if status == DB_DONE:
                    return rows
                if status != DB_ROW:
                    raise self.failure()
                b = batch.contents
                for r in range(b.row_count):
                    row = []
                    for c in range(b.column_count):
                        v = b.columns[c]
                        row.append(None if not v.valid[r] else v.integers[r] if v.integers
                                   else v.texts[r].data[:v.texts[r].size].decode())
                    rows.append(tuple(row))
        finally:
            self.lib.db_finalize(stmt)

    def fails(self, sql):
        try:
            self.run(sql)
        except Failure as f:
            return f
        raise AssertionError(("did not fail", sql))

    def close(self):
        assert self.lib.db_close(self.handle) == DB_OK


# ---- the client's side of SCRAM-SHA-256 ------------------------------------

def saslprep(password):
    """What libpq sends: NFKC after mapping (ASCII as it is)."""
    if all(ord(ch) < 128 for ch in password):
        return password.encode()
    spaces = {0xA0, 0x1680, 0x202F, 0x205F, 0x3000} | set(range(0x2000, 0x200C))
    nothing = {0xAD, 0x34F, 0x1806, 0x180B, 0x180C, 0x180D, 0x200C, 0x200D, 0x2060, 0xFEFF} | \
        set(range(0xFE00, 0xFE10))
    mapped = "".join(" " if ord(ch) in spaces else "" if ord(ch) in nothing else ch for ch in password)
    return unicodedata.normalize("NFKC", mapped).encode()


def b64(data):
    return base64.b64encode(data).decode()


class Login:
    def __init__(self, db, user):
        self.db = db
        self.handle = ctypes.c_void_p()
        assert db.lib.db_login_start(db.handle, user.encode(), ctypes.byref(self.handle)) == DB_OK

    def step(self, message):
        out = ctypes.create_string_buffer(600)
        done = ctypes.c_int(0)
        data = message.encode() if isinstance(message, str) else message
        status = self.db.lib.db_login_scram(self.handle, data, len(data), out, 600, ctypes.byref(done))
        return status, out.value.decode(), done.value

    def password(self, password):
        return self.db.lib.db_login_password(self.handle, password.encode())

    def free(self):
        self.db.lib.db_login_free(self.handle)


def scram(db, user, password, rng):
    """A full exchange; True when the server accepted, after checking its signature."""
    login = Login(db, user)
    try:
        nonce = b64(bytes(rng.randrange(256) for _ in range(rng.randint(8, 30)))).replace(",", "")
        gs2 = rng.choice(["n,,", "y,,"])
        bare = "n=,r=" + nonce
        status, first, done = login.step(gs2 + bare)
        check((status, done), (DB_OK, 0), ("server-first", user))
        fields = dict(f.split("=", 1) for f in first.split(","))
        check(fields["r"].startswith(nonce) and len(fields["r"]) > len(nonce), True, "the nonce continues ours")
        salt, iterations = base64.b64decode(fields["s"]), int(fields["i"])
        salted = hashlib.pbkdf2_hmac("sha256", saslprep(password), salt, iterations)
        client_key = hmac.new(salted, b"Client Key", "sha256").digest()
        stored = hashlib.sha256(client_key).digest()
        without = "c=" + b64(gs2.encode()) + ",r=" + fields["r"]
        auth = (bare + "," + first + "," + without).encode()
        signature = hmac.new(stored, auth, "sha256").digest()
        proof = bytes(a ^ b for a, b in zip(client_key, signature))
        status, final, done = login.step(without + ",p=" + b64(proof))
        if status != DB_OK:
            check(status, DB_DENIED, ("a refused proof", user))
            check(db.lib.db_last_error(db.handle).contents.sqlstate.decode(), "28P01", "its SQLSTATE")
            return False
        check(done, 1, "done")
        server_key = hmac.new(salted, b"Server Key", "sha256").digest()
        check(final, "v=" + b64(hmac.new(server_key, auth, "sha256").digest()), "the server's signature")
        return True
    finally:
        login.free()


def plain(db, user, password):
    login = Login(db, user)
    try:
        status = login.password(password)
        check(status in (DB_OK, DB_DENIED), True, ("password method", status))
        return status == DB_OK
    finally:
        login.free()


def malformed(db, rng):
    """Broken client messages fail as malformed (or refused), never succeed."""
    user = "u0"
    firsts = ["", "x", "n", "n,", "p=tls-server-end-point,,n=,r=abc", "n,a=me,n=,r=abc", "n,,", "n,,n=",
              "n,,n=,r=", "n,,r=abc", "n,,n=,r=a,b", "q,,n=,r=abc", "n,,n=,r=" + "x" * 300,
              "n,,n=,r=ab\x01c", "n,,n=,r=" + "y" * 2000]
    for message in firsts:
        login = Login(db, user)
        status, _, done = login.step(message)
        check((status != DB_OK or message.startswith("n,,n=,r=a,b")) and not done, True, ("first", message[:40]))
        login.free()
    good = "n,,n=,r=clientnonce"
    for final in ["", "c=biws", "c=eSws,r=x,p=" + b64(b"0" * 32), "c=biws,r=clientnonce,p=" + b64(b"0" * 32),
                  "c=biws,r={nonce}", "c=biws,r={nonce},p=!!!!", "c=biws,r={nonce},p=" + b64(b"0" * 31),
                  "c=biws,r={nonce}x,p=" + b64(b"0" * 32), "c=biws,r={nonce},p=" + b64(b"0" * 32),
                  "c=biws,r={nonce},p=" + b64(bytes(rng.randrange(256) for _ in range(32)))]:
        login = Login(db, user)
        status, first, _ = login.step(good)
        check(status, DB_OK, "a good first message")
        nonce = first.split(",")[0][2:]
        status, _, done = login.step(final.replace("{nonce}", nonce))
        check(status in (DB_SYNTAX, DB_DENIED) and not done, True, ("final", final[:40]))
        status, _, done = login.step(good)
        check(status != DB_OK and not done, True, "nothing after the end")
        login.free()


class Model:
    """Roles: name -> [password or None, can_login, valid ('past', 'future', None), md5]."""

    def __init__(self):
        self.roles = {}
        self.owner = None           # The owner's password.

    def accepts(self, user, password, method):
        if user == "dsadb":
            return self.owner is not None and self.owner == password and method != "md5-only"
        r = self.roles.get(user)
        if not r or r[0] is None or r[2] == "past":
            return False
        if r[3]:
            return method == "plain" and r[0] == password
        return r[0] == password


PASSWORDS = ["secret", "s3cr3t!", "with space", "x", "correct horse battery staple", "ünïcödé",
             "café", "café", "ＡＢ", "ﬁne", "a b", "a b", "­soft", "soft",
             "'quoted'", "back\\slash", "日本語のパスワード", "emoji 🔑"]


def same(a, b):
    return saslprep(a) == saslprep(b)


def literal(text):
    return "'" + text.replace("'", "''") + "'"


def round_(db, model, rng, n_ops):
    for _ in range(n_ops):
        op = rng.random()
        name = "u%d" % rng.randrange(6)
        password = rng.choice(PASSWORDS)
        if op < 0.18:
            if name in model.roles:
                f = db.fails("CREATE USER %s PASSWORD %s" % (name, literal(password)))
                check(f.code != DB_OK, True, "a role twice")
                continue
            kind = rng.choice(["user", "role", "role login", "user nologin", "role nopass"])
            sql = {"user": "CREATE USER %s PASSWORD %s", "role": "CREATE ROLE %s PASSWORD %s",
                   "role login": "CREATE ROLE %s WITH LOGIN PASSWORD %s",
                   "user nologin": "CREATE USER %s NOLOGIN PASSWORD %s",
                   "role nopass": "CREATE ROLE %s LOGIN"}[kind]
            db.run(sql % (name, literal(password)) if "%s PASSWORD" in sql or sql.count("%s") == 2 else sql % name)
            model.roles[name] = [None if kind == "role nopass" else password,
                                 kind in ("user", "role login", "role nopass"), None, False]
        elif op < 0.32 and name in model.roles:
            db.run("ALTER ROLE %s PASSWORD %s" % (name, literal(password)))
            model.roles[name][0] = password
            model.roles[name][3] = False
        elif op < 0.38 and name in model.roles:
            login = rng.random() < 0.5
            db.run("ALTER USER %s WITH %s" % (name, "LOGIN" if login else "NOLOGIN"))
            model.roles[name][1] = login
        elif op < 0.44 and name in model.roles:
            when = rng.choice(["past", "future", "infinity"])
            text = {"past": "2001-02-03 04:05:06+00", "future": "2999-01-01", "infinity": "infinity"}[when]
            db.run("ALTER ROLE %s VALID UNTIL %s" % (name, literal(text)))
            model.roles[name][2] = "past" if when == "past" else "future"
        elif op < 0.48 and name in model.roles:
            db.run("ALTER ROLE %s PASSWORD NULL" % name)
            model.roles[name][0] = None
        elif op < 0.53 and name in model.roles:
            db.run("DROP ROLE %s" % name)
            del model.roles[name]
        elif op < 0.58 and name in model.roles:
            # A verifier made elsewhere (as PostgreSQL's dumps carry them).
            salt = bytes(rng.randrange(256) for _ in range(16))
            iterations = rng.choice([4096, 1000, 10000])
            salted = hashlib.pbkdf2_hmac("sha256", saslprep(password), salt, iterations)
            ck = hmac.new(salted, b"Client Key", "sha256").digest()
            verifier = "SCRAM-SHA-256$%d:%s$%s:%s" % (iterations, b64(salt), b64(hashlib.sha256(ck).digest()),
                                                      b64(hmac.new(salted, b"Server Key", "sha256").digest()))
            db.run("ALTER ROLE %s PASSWORD %s" % (name, literal(verifier)))
            model.roles[name][0] = password
            model.roles[name][3] = False
        elif op < 0.61 and name in model.roles:
            md5 = "md5" + hashlib.md5((password + name).encode()).hexdigest()
            db.run("ALTER ROLE %s PASSWORD %s" % (name, literal(md5)))
            model.roles[name][0] = password
            model.roles[name][3] = True
        elif op < 0.65:
            db.run("BEGIN")
            if name in model.roles:
                db.run("ALTER ROLE %s PASSWORD 'rolled back'" % name)
            db.run("ALTER ROLE dsadb PASSWORD 'rolled back'")
            db.run("ROLLBACK")
        elif op < 0.69:
            db.run("ALTER ROLE dsadb PASSWORD %s" % literal(password))
            model.owner = password
        else:
            # Log in: SCRAM or the password, with the right one or another.
            users = list(model.roles) + ["dsadb", "nobody"]
            user = rng.choice(users)
            truth = model.roles.get(user, [None])[0] if user != "dsadb" else model.owner
            tried = truth if truth is not None and rng.random() < 0.6 else rng.choice(PASSWORDS)
            r = model.roles.get(user)
            md5_stored = bool(r and r[3])
            if rng.random() < 0.5 and not md5_stored:
                want = model.accepts(user, tried, "scram") or (
                    truth is not None and same(tried, truth) and model.accepts(user, truth, "scram"))
                check(scram(db, user, tried, rng), want, ("scram", user, tried, truth))
            else:
                want = model.accepts(user, tried, "plain") or (
                    not md5_stored and truth is not None and same(tried, truth) and model.accepts(user, truth, "plain"))
                check(plain(db, user, tried), want, ("plain", user, tried, truth))


def sessions(db):
    """db_session_login and SET SESSION AUTHORIZATION, PostgreSQL's way."""
    lib = db.lib
    db.run("CREATE USER alice PASSWORD 'a'")
    db.run("CREATE ROLE bob PASSWORD 'b'")
    db.run("CREATE ROLE carol LOGIN")
    db.run("CREATE TABLE secrets (v INTEGER)")
    db.run("INSERT INTO secrets VALUES (1)")
    db.run("CREATE TABLE notes (v INTEGER)")
    db.run("GRANT SELECT ON notes TO alice")
    s = ctypes.c_void_p()
    assert lib.db_session_new(db.handle, ctypes.byref(s)) == DB_OK
    assert lib.db_session_use(db.handle, s) == DB_OK
    check(lib.db_session_login(db.handle, b"nobody"), DB_NOT_FOUND, "no such role")
    check(lib.db_session_login(db.handle, b"bob"), DB_DENIED, "NOLOGIN")
    check(db.failure().state, "28000", "its SQLSTATE")
    check(lib.db_session_login(db.handle, b"alice"), DB_OK, "alice logs in")
    check(db.run("SELECT CURRENT_USER, SESSION_USER"), [("alice", "alice")], "who")
    check(db.fails("SELECT * FROM secrets").state, "42501", "alice's privileges")
    check(db.run("SELECT count(*) FROM notes"), [(0,)], "what alice may read")
    check(db.fails("SET SESSION AUTHORIZATION dsadb").state, "42501", "no other user")
    check(db.fails("SET SESSION AUTHORIZATION carol").state, "42501", "no other user, either")
    db.run("SET SESSION AUTHORIZATION alice")
    db.run("RESET SESSION AUTHORIZATION")
    check(db.run("SELECT CURRENT_USER"), [("alice",)], "RESET comes back to the login")
    check(db.fails("ALTER ROLE carol PASSWORD 'x'").state, "42501", "another's password")
    check(db.fails("ALTER ROLE alice NOLOGIN").state, "42501", "its own LOGIN")
    check(db.fails("ALTER ROLE alice VALID UNTIL 'infinity'").state, "42501", "its own VALID UNTIL")
    db.run("ALTER ROLE CURRENT_USER PASSWORD 'new'")
    check(plain(db, "alice", "new"), True, "its own new password")
    check(plain(db, "alice", "a"), False, "not the old one")
    assert lib.db_session_use(db.handle, None) == DB_OK
    t = ctypes.c_void_p()
    assert lib.db_session_new(db.handle, ctypes.byref(t)) == DB_OK
    assert lib.db_session_use(db.handle, t) == DB_OK
    check(lib.db_session_login(db.handle, b"dsadb"), DB_OK, "the owner logs in")
    db.run("SET SESSION AUTHORIZATION carol")
    check(db.run("SELECT CURRENT_USER"), [("carol",)], "the owner may become anyone")
    db.run("RESET SESSION AUTHORIZATION")
    check(db.run("SELECT CURRENT_USER, count(*) FROM secrets"), [("dsadb", 1)], "and come back")
    db.run("BEGIN")
    check(lib.db_session_login(db.handle, b"alice") != DB_OK, True, "no login inside a transaction")
    db.run("ROLLBACK")
    assert lib.db_session_use(db.handle, None) == DB_OK
    assert lib.db_session_free(db.handle, s) == DB_OK
    assert lib.db_session_free(db.handle, t) == DB_OK
    check(db.run("SELECT CURRENT_USER"), [("dsadb",)], "the handle's own session")
    for name in ("alice", "bob", "carol"):
        db.run("DROP ROLE %s" % name)
    db.run("DROP TABLE secrets")
    db.run("DROP TABLE notes")


def dumped(program, directory, target):
    dump = subprocess.run([program, "--database", directory, "--dump"], check=True, capture_output=True).stdout
    subprocess.run([program, "--database", target], input=dump, check=True, capture_output=True)


def main():
    lib = load(sys.argv[1])
    program = sys.argv[2]
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    rng = random.Random(int(sys.argv[4]) if len(sys.argv) > 4 else 20261213)
    memory = Database(lib)
    sessions(memory)
    malformed(memory, rng)
    model = Model()
    round_(memory, model, rng, 400)
    memory.close()
    with tempfile.TemporaryDirectory() as root:
        directory = os.path.join(root, "live")
        model = Model()
        db = Database(lib, directory)
        for k in range(rounds):
            round_(db, model, rng, 150)
            db.close()
            if k % 2:
                target = os.path.join(root, "copy%d" % k)
                dumped(program, directory, target)
                directory = target
            db = Database(lib, directory)
            # The reopened (or dumped and loaded) logins: every one checked.
            for user in list(model.roles) + ["dsadb"]:
                truth = model.roles[user][0] if user != "dsadb" else model.owner
                if truth is not None:
                    md5_stored = user != "dsadb" and model.roles[user][3]
                    want = model.accepts(user, truth, "plain")
                    check(plain(db, user, truth), want, ("after reopening", user))
                    if not md5_stored:
                        check(scram(db, user, truth, rng), model.accepts(user, truth, "scram"),
                              ("scram after reopening", user))
        db.close()
    print("login checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
