#!/usr/bin/env python3
"""Many threads writing one database from Python (Connection.pool).

Four threads, each in a PoolSession of its own, insert rows keyed by a
serial column (RETURNING the id), bump counters they share, move money
between accounts in transaction blocks (trying again after a deadlock or
a lost validation), and read the accounts' total, which every read must
see whole. Then every id is there once and each thread's rose, the
counters add up and the total holds; the copies answered reads and
applied writes. The connection refuses statements while its pool is
open and runs them again once it is closed; a closed session or pool
refuses them; errors carry their SQLSTATE.

Usage: pool.py DSADB_MODULE
"""

import importlib.util
import os
import sys
import tempfile
import threading

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def main():
    dsadb = load(os.path.abspath(sys.argv[1]))
    threads, rounds, accounts = 4, 150, 20
    with tempfile.TemporaryDirectory() as root:
        c = dsadb.connect(live=os.path.join(root, "db"))
        for sql in ("CREATE TABLE log (id serial PRIMARY KEY, who int, n int)",
                    "CREATE TABLE counters (id int PRIMARY KEY, n int)",
                    "INSERT INTO counters SELECT x, 0 FROM generate_series(1, 8) x",
                    "CREATE TABLE acct (id int PRIMARY KEY, bal int)",
                    "INSERT INTO acct SELECT x, 1000 FROM generate_series(1, %d) x" % accounts):
            c.execute(sql)
        pool = c.pool(copies=2)
        try:
            c.execute("SELECT 1")
            check("ran", "refused", "the connection while its pool is open")
        except dsadb.Error as e:
            check(e.sqlstate, "55000", "the connection while its pool is open")
        results = [None] * threads

        def work(k):
            import random
            rng = random.Random(k)
            s = pool.session()
            ids, bumps, bad, retries = [], 0, 0, 0
            for i in range(rounds):
                ids.append(s.execute("INSERT INTO log (who, n) VALUES (?, ?) RETURNING id", (k, i))[0][0])
                s.execute("UPDATE counters SET n = n + 1 WHERE id = ?", (rng.randint(1, 8),))
                bumps += 1
                if i % 5 == 0:
                    a, b = rng.randint(1, accounts), rng.randint(1, accounts)
                    while True:
                        try:
                            s.execute("BEGIN")
                            s.execute("UPDATE acct SET bal = bal - 3 WHERE id = ?", (a,))
                            s.execute("UPDATE acct SET bal = bal + 3 WHERE id = ?", (b,))
                            s.execute("COMMIT")
                            break
                        except dsadb.Error as e:
                            assert e.sqlstate in ("40P01", "40001", "55P03"), (e.sqlstate, str(e))
                            s.execute("ROLLBACK")
                            retries += 1
                if i % 3 == 0:
                    if s.execute("SELECT sum(bal), count(*) FROM acct") != [(1000 * accounts, accounts)]:
                        bad += 1
                    check(s.execute("SELECT count(*) FROM log WHERE who = ?", (k,))[0][0] >= len(ids), True,
                          "a thread reads its own inserts")
            s.close()
            results[k] = (ids, bumps, bad, retries)

        workers = [threading.Thread(target=work, args=(k,)) for k in range(threads)]
        for t in workers:
            t.start()
        for t in workers:
            t.join()
        every = []
        for k in range(threads):
            check(results[k] is not None, True, ("the thread finished", k))
            ids, bumps, bad, retries = results[k]
            check(ids, sorted(ids), ("a thread's ids rise", k))
            check(bad, 0, ("every read saw the total whole", k))
            every += ids
        check(len(set(every)), threads * rounds, "every id once")
        s = pool.session()
        check(s.execute("SELECT count(*), count(DISTINCT id) FROM log"), [(threads * rounds, threads * rounds)],
              "the rows")
        check(s.execute("SELECT sum(n) FROM counters"), [(sum(r[1] for r in results),)], "the counters")
        check(s.execute("SELECT sum(bal) FROM acct"), [(1000 * accounts,)], "the total")
        for sql, state in (("SELECT 1 / (n - n) FROM counters", "22012"), ("INSERT INTO acct VALUES (1, 0)", "23505"),
                           ("SELECT nope FROM acct", "42703")):
            try:
                s.execute(sql)
                check("ran", "failed", sql)
            except dsadb.Error as e:
                check(e.sqlstate, state, sql)
        stats = pool.stats()
        check(stats["copies"], 2, "the copies follow")
        check(stats["reads"] > 0 and stats["applied"] > 0, True, ("the copies answered", stats))
        pool.close()
        for call in (lambda: s.execute("SELECT 1"), lambda: pool.session()):
            try:
                call()
                check("ran", "refused", "after the pool closed")
            except dsadb.Error as e:
                check(e.sqlstate, "08003", "after the pool closed")
        check(c.execute("SELECT count(*) FROM log"), [(threads * rounds,)], "the connection's again")
        c.close()
    print("pool: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
