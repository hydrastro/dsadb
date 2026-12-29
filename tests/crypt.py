#!/usr/bin/env python3
"""pgcrypto's crypt() and gen_salt(): bcrypt, md5crypt and SHA-crypt.

Known answers first: Openwall's bcrypt tests, PostgreSQL's own regression
outputs for md5crypt, sha256crypt and sha512crypt, Ulrich Drepper's
SHA-crypt examples. Then gen_salt's salts, each hash checking its
password (crypt(pw, hash) = hash), pgcrypto's errors, and a statement
timeout stopping a costly hash. Where libc's crypt() (libxcrypt) has all
three methods, random passwords and salts are compared with it too.

Usage: crypt.py DSADB_MODULE.so
"""
import ctypes
import ctypes.util
import importlib.util
import random
import re
import sys

KNOWN = [
    # Openwall's crypt_blowfish tests.
    ("U*U", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.E5YPO9kmyuRGyh0XouQYb4YMJKvyOeW"),
    ("U*U*", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.VGOzA784oUp/Z0DY336zx7pLYAy0lwK"),
    ("", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.", "$2a$05$CCCCCCCCCCCCCCCCCCCCC.7uG0VCzI2bS7j6ymqJi9CdcdxiRTWNy"),
    # PostgreSQL's pgcrypto regression outputs.
    ("", "$1$Szzz0yzz", "$1$Szzz0yzz$To38XrR3BsbXQW2ZpfKjF1"),
    ("foox", "$1$Szzz0yzz", "$1$Szzz0yzz$IYL49cd3t9bllsA7Jmz1M1"),
    ("", "$5$Szzz0yzz", "$5$Szzz0yzz$cA.ZFZKqblRYjdsbrWtVTYa/qSwPQnt2uh0LBtyYAAD"),
    ("foox", "$5$Szzz0yzz", "$5$Szzz0yzz$7hI0rUWkO2QdBkzamh.vP.MIPlbZiwSvu2smhSi6064"),
    ("", "$6$Szzz0yzz", "$6$Szzz0yzz$EGj.JLAovFyAtCJx3YD1DXD1yTXoO9gv4qgLyHBsJJ1lkpnLB8ZPHekm1qXjJCOBc/8thCuHpxNN"
                        "8Y5xzRYU5."),
    # Ulrich Drepper's SHA-crypt examples.
    ("Hello world!", "$5$saltstring", "$5$saltstring$5B8vYYiY.CVt1RlTTf8KbXBH3hsxY/GNooZaBBGWEc5"),
    ("Hello world!", "$6$saltstring", "$6$saltstring$svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3uBnIFNjnQJuesI68u4OTL"
                                      "iBFdcbYEdFCoEOfaS35inz1"),
    ("Hello world!", "$5$rounds=10000$saltstringsaltstring",
     "$5$rounds=10000$saltstringsaltst$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"),
]

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def fails(dsadb, db, sql, params, state, text):
    try:
        db.execute(sql, params)
    except dsadb.Error as e:
        check(e.sqlstate == state and text in str(e), (sql, params, e.sqlstate, str(e)))
        return
    raise AssertionError(("expected an error", sql, params))


def libc_crypt():
    """libc's crypt(), when it makes all three methods' hashes."""
    for name in ("crypt", "xcrypt"):
        path = ctypes.util.find_library(name)
        if not path:
            continue
        try:
            lib = ctypes.CDLL(path)
            function = lib.crypt
        except (OSError, AttributeError):
            continue
        function.restype = ctypes.c_char_p
        function.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
        try:
            if all(function(k.encode(), s.encode()) == h.encode() for k, s, h in KNOWN[:1] + KNOWN[3:4] + KNOWN[5:6]):
                return function
        except (OSError, ValueError):
            continue
    return None


def main():
    dsadb = load(sys.argv[1])
    db = dsadb.connect()
    crypt = lambda key, salt: db.execute("SELECT crypt(?, ?)", (key, salt))[0][0]
    for key, salt, want in KNOWN:
        check(crypt(key, salt) == want, (key, salt, crypt(key, salt), want))
        # A hash given as the salt makes itself again: how a password checks.
        check(crypt(key, want) == want, ("check", key, want))
    # The salt's last character keeps only what its bits say.
    check(crypt("U*U", "$2a$05$CCCCCCCCCCCCCCCCCCCCC/") == KNOWN[0][2][:28] + "." + KNOWN[0][2][29:], "salt bits")
    # Rounds outside 1000..999999999 are taken as the nearest, as PostgreSQL takes them.
    check(crypt("pw", "$5$rounds=10$short").startswith("$5$rounds=1000$short$"), "rounds below")
    # gen_salt: each method's salt, as pgcrypto writes them.
    patterns = {("bf", None): r"\$2a\$06\$[./A-Za-z0-9]{22}", ("bf", 4): r"\$2a\$04\$[./A-Za-z0-9]{22}",
                ("md5", None): r"\$1\$[./A-Za-z0-9]{8}", ("sha256crypt", None): r"\$5\$rounds=5000\$[./A-Za-z0-9]{16}",
                ("sha512crypt", 1000): r"\$6\$rounds=1000\$[./A-Za-z0-9]{16}",
                ("sha256crypt", 1234): r"\$5\$rounds=1234\$[./A-Za-z0-9]{16}"}
    for (kind, rounds), pattern in patterns.items():
        sql = "SELECT gen_salt(?)" if rounds is None else "SELECT gen_salt(?, ?)"
        params = (kind,) if rounds is None else (kind, rounds)
        salts = {db.execute(sql, params)[0][0] for _ in range(20)}
        check(len(salts) == 20 and all(re.fullmatch(pattern, s) for s in salts), (kind, rounds, salts))
        if rounds is None or rounds < 5000:
            salt = salts.pop()
            hashed = crypt("correct horse", salt)
            check(crypt("correct horse", hashed) == hashed and crypt("wrong horse", hashed) != hashed, (salt, hashed))
    check(db.execute("SELECT count(DISTINCT crypt('pw', gen_salt('md5'))) FROM generate_series(1, 50)") == [(50,)],
          "a salt per row")
    for args, text in ((("bf", 3), "Incorrect number of rounds"), (("bf", 32), "Incorrect number of rounds"),
                       (("md5", 5), "Incorrect number of rounds"), (("sha256crypt", 10), "Incorrect number of rounds"),
                       (("sha512crypt", 1000000000), "Incorrect number of rounds")):
        fails(dsadb, db, "SELECT gen_salt(?, ?)", args, "22023", "gen_salt: " + text)
    fails(dsadb, db, "SELECT gen_salt(?)", ("nope",), "22023", "gen_salt: Unknown salt algorithm")
    fails(dsadb, db, "SELECT gen_salt(?)", ("des",), "0A000", "not supported")
    for salt in ("$2a$06$short", "$2a$99$CCCCCCCCCCCCCCCCCCCCC.", "$2a$03$CCCCCCCCCCCCCCCCCCCCC.",
                 "$2q$05$CCCCCCCCCCCCCCCCCCCCC.", "$2a$05$CCCCCCCCCCCCCCCCCCCC*.", "$5$rounds=x$abc"):
        fails(dsadb, db, "SELECT crypt('pw', ?)", (salt,), "39000", "crypt(3) returned NULL")
    fails(dsadb, db, "SELECT crypt('pw', ?)", ("ab",), "0A000", "DES-based")
    check(db.execute("SELECT crypt(NULL, gen_salt('md5')), crypt('a', NULL)") == [(None, None)], "strict")
    # A costly hash stops at the statement's timeout.
    db.execute("SET statement_timeout = 200")
    fails(dsadb, db, "SELECT crypt('pw', gen_salt('bf', 24))", (), "57014", "statement timeout")
    fails(dsadb, db, "SELECT crypt('pw', '$6$rounds=999999999$abc')", (), "57014", "statement timeout")
    db.execute("SET statement_timeout = 0")
    compared = 0
    function = libc_crypt()
    if function:
        rng = random.Random(1)
        bf64 = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
        it64 = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
        for _ in range(250):
            size = rng.choice([0, 1, 7, 8, 16, 31, 32, 55, 64, 71, 72, 73, 90])
            key = "".join(rng.choice("ab9 Z~£ÿé€😀") if rng.random() < 0.2 else chr(rng.randint(32, 126))
                          for _ in range(size))
            kind = rng.choice(["2a", "2b", "2x", "2y", "1", "5", "6"])
            if kind.startswith("2"):
                salt = "$%s$04$" % kind + "".join(rng.choice(bf64) for _ in range(22))
            elif kind == "1":
                salt = "$1$" + "".join(rng.choice(it64) for _ in range(rng.randint(0, 8)))
            else:
                salt = "$%s$%s" % (kind, rng.choice(["", "rounds=1000$", "rounds=1777$"])) + \
                       "".join(rng.choice(it64) for _ in range(rng.randint(0, 16)))
            want = function(key.encode(), salt.encode())
            check(want is not None and crypt(key, salt) == want.decode(), (key, salt, crypt(key, salt), want))
            compared += 1
    db.close()
    print("crypt: %d checks passed (%s)" % (CHECKS[0], "%d compared with libc's crypt" % compared if function
                                            else "libc's crypt without the three methods: known answers only"))


if __name__ == "__main__":
    main()
