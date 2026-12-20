"""Cross-session foreign keys for snapshot isolation. No server required."""
import os
import sys
import tempfile

from concurrency import Database, Engine, Failure
from snapshots import Runner, check, CHECKS

NO_ORPHAN = ("SELECT count(*) FROM c LEFT JOIN p ON p.id = c.pid "
             "WHERE c.pid IS NOT NULL AND p.id IS NULL")


def exercise(engine, level, live):
    db = Database(engine, live)
    r = Runner(db)
    a, b = r.session("snapshot"), r.session("other")
    run = lambda text: r.q(a, text)
    other = lambda text: r.q(b, text)

    def start():
        run("BEGIN ISOLATION LEVEL " + level)
        run("SELECT count(*) FROM p")

    def retry(sql):
        r.fails(a, sql, "40001")
        run("ROLLBACK")
        check(other(NO_ORPHAN), [(0,)], sql)

    def referenced(sql):
        # A newer child among the latest rows: a violation, as
        # PostgreSQL's check reports it.
        r.fails(a, sql, "23503")
        run("ROLLBACK")
        check(other(NO_ORPHAN), [(0,)], sql)

    db.run("CREATE TABLE p(id INTEGER PRIMARY KEY, label TEXT, val INTEGER, UNIQUE(label, val))")
    db.run("CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id))")
    db.run("CREATE TABLE d(id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id) DEFERRABLE INITIALLY DEFERRED)")
    db.run("CREATE TABLE e(id INTEGER PRIMARY KEY, v INTEGER, k TEXT, FOREIGN KEY (v,k) "
           "REFERENCES p(val,label) MATCH FULL ON DELETE CASCADE ON UPDATE CASCADE)")
    db.run("INSERT INTO p VALUES (1,'a',1),(2,'b',2),(3,'c',3),(4,'d',4),(5,'e',5),(6,'f',6)")
    # The original implementation rejected this unrelated reference.
    start()
    other("DELETE FROM p WHERE id = 2")
    run("INSERT INTO c VALUES (101,1),(102,NULL)")
    run("COMMIT")
    check(other(NO_ORPHAN), [(0,)], "unrelated parent change")
    # Changed payload, then a different key in the same commit history.
    start()
    other("UPDATE p SET label='aa' WHERE id=1")
    other("UPDATE p SET val=11 WHERE id=1")
    run("INSERT INTO c VALUES (103,1)")
    run("COMMIT")
    start()
    other("UPDATE p SET id=30 WHERE id=3")
    retry("INSERT INTO c VALUES (104,3)")
    start()
    other("DELETE FROM p WHERE id=4")
    run("SAVEPOINT s")
    r.fails(a, "INSERT INTO c VALUES (104,4)", "40001")
    run("ROLLBACK TO s")
    run("INSERT INTO p VALUES (7,'g',7)")
    run("INSERT INTO c VALUES (104,7)")
    run("COMMIT")
    # A deferred constraint sees the final local row, including savepoint undo.
    start()
    other("DELETE FROM p WHERE id=5")
    run("INSERT INTO d VALUES (105,5)")
    r.fails(a, "COMMIT", "40001")
    check(other("SELECT count(*) FROM d"), [(0,)], "deferred rollback")
    start()
    other("UPDATE p SET id=60 WHERE id=6")
    run("INSERT INTO d VALUES (106,6)")
    r.fails(a, "SET CONSTRAINTS ALL IMMEDIATE", "40001")
    run("UPDATE d SET pid=1 WHERE id=106")
    run("COMMIT")
    # Parent actions must see newer child keys, including reparenting.
    start()
    other("INSERT INTO c VALUES (107,30)")
    referenced("DELETE FROM p WHERE id=30")
    start()
    other("UPDATE c SET pid=60 WHERE id=107")
    referenced("UPDATE p SET id=61 WHERE id=60")
    start()
    other("UPDATE c SET pid=30 WHERE id=107")
    run("INSERT INTO p VALUES (8,'h',8)")
    run("COMMIT")
    start()
    other("INSERT INTO c VALUES (108,1)")
    run("DELETE FROM p WHERE id=8")
    run("COMMIT")
    # A changed UNIQUE key in reversed column order and a hidden cascade target.
    start()
    other("UPDATE p SET val=22 WHERE id=1")
    retry("INSERT INTO e VALUES (1,11,'aa')")
    start()
    other("INSERT INTO e VALUES (2,22,'aa')")
    retry("UPDATE p SET val=23 WHERE id=1")
    check(other("SELECT v FROM e"), [(22,)], "cascade did not change hidden child")
    start()
    other("INSERT INTO e VALUES (3,7,'g')")
    retry("DELETE FROM p WHERE id=7")
    # A version a later commit replaced is no longer there: no retry.
    other("INSERT INTO p VALUES (9,'i',9)")
    start()
    other("INSERT INTO c VALUES (110,9)")
    other("UPDATE c SET pid=1 WHERE id=110")
    check(run("DELETE FROM p WHERE id=9 RETURNING id"), [(9,)], "an intermediate child version")
    run("ROLLBACK")
    # Reverse order. A reference-holding transaction parks, its parent
    # locked FOR KEY SHARE: the parent's deletion waits for it.
    start()
    run("INSERT INTO c VALUES (109,60)")
    try:
        other("DELETE FROM p WHERE id=60")
    except Failure as err:
        check((err.code, err.state), (-9, "55P03"), "parent writer waits")
    else:
        raise AssertionError("foreign key transaction gave up its guard")
    run("COMMIT")
    r.fails(b, "DELETE FROM p WHERE id=60", "23503")
    check(other(NO_ORPHAN), [(0,)], "final state")
    db.use(None)
    db.free(a)
    db.free(b)
    db.check()
    db.close()
    if live:
        db = Database(engine, live)
        db.check()
        check(db.run(NO_ORPHAN), [(0,)], "restart")
        check(db.run("SELECT pid FROM d"), [(1,)], "deferred correction")
        db.close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        for index, isolation in enumerate(("REPEATABLE READ", "SERIALIZABLE")):
            for path in (None, os.path.join(work, str(index))):
                exercise(Engine(sys.argv[1]), isolation, path)
    print("snapshot foreign keys: %d checks passed" % CHECKS[0])
