"""PostgreSQL's PL/pgSQL, read as SQL/PSM: functions, procedures and DO
blocks with variables, IF, CASE, every kind of loop with labels, EXIT and
CONTINUE, SELECT ... INTO (STRICT), FOUND, PERFORM, RAISE and its
conditions, ASSERT, exception handlers with SQLERRM and SQLSTATE, cursors,
EXECUTE and GET DIAGNOSTICS, each against what PostgreSQL gives."""
import importlib.util
import sys

CHECKS = [0]


def check(ok, context):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(context)


def main():
    spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    db = dsadb.connect()

    def run(sql, want=None, params=None):
        got = db.execute(sql) if params is None else db.execute(sql, params)
        if want is not None:
            check(got == want, (sql, got, want))
        else:
            CHECKS[0] += 1

    def fails(sql, sqlstate, text=None):
        try:
            db.execute(sql)
        except Exception as e:  # dsadb.Error
            check(getattr(e, "sqlstate", None) == sqlstate, (sql, getattr(e, "sqlstate", None), sqlstate, str(e)))
            check(text is None or text in str(e), (sql, str(e), text))
            return
        check(False, (sql, "no error", sqlstate))

    run("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
    run("INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)")

    # Variables, IF and CASE.
    run("CREATE FUNCTION f3(a int) RETURNS int AS $$ DECLARE r int := a * 3; BEGIN IF r > 5 THEN RETURN r; "
        "ELSIF r = 3 THEN RETURN -1; ELSE RETURN 0; END IF; END $$ LANGUAGE plpgsql")
    run("SELECT f3(2), f3(1), f3(0)", [(6, -1, 0)])
    run("CREATE FUNCTION cs(x int) RETURNS text LANGUAGE plpgsql AS $$ BEGIN CASE x WHEN 1 THEN RETURN 'one'; "
        "WHEN 2 THEN RETURN 'two'; ELSE RETURN 'many'; END CASE; END $$")
    run("SELECT cs(1), cs(2), cs(5)", [("one", "two", "many")])
    run("CREATE FUNCTION sc(x int) RETURNS text AS $$ BEGIN CASE WHEN x < 0 THEN RETURN 'neg'; "
        "WHEN x = 0 THEN RETURN 'zero'; END CASE; RETURN 'pos'; END $$ LANGUAGE plpgsql")
    run("SELECT sc(-1), sc(0)", [("neg", "zero")])
    fails("SELECT sc(1)", "20000")
    # $n, ALIAS, quoted strings, IMMUTABLE and STRICT.
    run("CREATE FUNCTION pos(int, int) RETURNS int AS $$ BEGIN RETURN $1 * 10 + $2; END $$ LANGUAGE plpgsql")
    run("SELECT pos(3, 4)", [(34,)])
    run("CREATE FUNCTION alias1(int) RETURNS int AS $$ DECLARE x ALIAS FOR $1; BEGIN RETURN x + 1; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT alias1(1)", [(2,)])
    run("CREATE FUNCTION q(a text) RETURNS text AS 'BEGIN RETURN a || ''!''; END;' LANGUAGE plpgsql")
    run("SELECT q('hi')", [("hi!",)])
    run("CREATE FUNCTION add3(a int) RETURNS int AS $body$ BEGIN RETURN a + 3; END; $body$ "
        "LANGUAGE plpgsql IMMUTABLE STRICT")
    run("SELECT add3(2), add3(NULL)", [(5, None)])

    # Loops: query, integer (BY, REVERSE), WHILE, LOOP, FOREACH; labels.
    run("CREATE FUNCTION total() RETURNS int AS $$ DECLARE s int := 0; r record; BEGIN "
        "FOR r IN SELECT v FROM t ORDER BY id LOOP s := s + r.v; END LOOP; RETURN s; END $$ LANGUAGE plpgsql")
    run("SELECT total()", [(60,)])
    run("CREATE FUNCTION pairs() RETURNS int AS $$ DECLARE a int; b int; s int := 0; BEGIN "
        "FOR a, b IN SELECT id, v FROM t LOOP s := s + a * b; END LOOP; RETURN s; END $$ LANGUAGE plpgsql")
    run("SELECT pairs()", [(140,)])
    run("CREATE FUNCTION fact(n int) RETURNS bigint AS $$ DECLARE acc bigint := 1; BEGIN "
        "FOR i IN 1 .. n LOOP acc := acc * i; END LOOP; RETURN acc; END $$ LANGUAGE plpgsql")
    run("SELECT fact(5), fact(0), fact(1)", [(120, 1, 1)])
    run("CREATE FUNCTION evens(n int) RETURNS int AS $$ DECLARE c int := 0; BEGIN FOR i IN 1..n LOOP "
        "CONTINUE WHEN i % 2 = 1; c := c + 1; END LOOP; RETURN c; END $$ LANGUAGE plpgsql")
    run("SELECT evens(10)", [(5,)])
    run("CREATE FUNCTION nested(n int) RETURNS int AS $$ DECLARE t int := 0; BEGIN FOR i IN 1..n LOOP "
        "FOR j IN REVERSE n..1 BY 2 LOOP t := t + j; EXIT WHEN j < 3; END LOOP; END LOOP; RETURN t; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT nested(5)", [(45,)])
    run("CREATE FUNCTION lbl(n int) RETURNS int AS $$ DECLARE t int := 0; BEGIN <<o>> FOR i IN 1..n LOOP "
        "<<inner>> FOR j IN 1..n LOOP CONTINUE o WHEN j > i; t := t + 1; END LOOP inner; END LOOP o; RETURN t; "
        "END $$ LANGUAGE plpgsql")
    run("SELECT lbl(4)", [(10,)])
    run("CREATE FUNCTION w(n int) RETURNS int AS $$ DECLARE i int := 0; BEGIN <<outer>> LOOP i := i + 1; "
        "EXIT outer WHEN i >= n; END LOOP; WHILE i < 10 LOOP i := i + 2; END LOOP; RETURN i; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT w(3)", [(11,)])
    run("CREATE FUNCTION blk(n int) RETURNS int AS $$ BEGIN <<b>> BEGIN IF n > 0 THEN EXIT b; END IF; "
        "RETURN -1; END b; RETURN 1; END $$ LANGUAGE plpgsql")
    run("SELECT blk(1), blk(0)", [(1, -1)])
    run("CREATE FUNCTION arr(a int[]) RETURNS int AS $$ DECLARE s int := 0; x int; BEGIN "
        "FOREACH x IN ARRAY a LOOP s := s + x; END LOOP; RETURN s; END $$ LANGUAGE plpgsql")
    run("SELECT arr(ARRAY[1,2,3]), arr(ARRAY[]::int[])", [(6, 0)])
    run("CREATE FUNCTION rev(s text) RETURNS text AS $$ DECLARE r text := ''; BEGIN "
        "FOR i IN 1..length(s) LOOP r := substr(s, i, 1) || r; END LOOP; RETURN r; END $$ LANGUAGE plpgsql")
    run("SELECT rev('abc')", [("cba",)])

    # SELECT ... INTO, STRICT and FOUND.
    run("CREATE FUNCTION look(k int) RETURNS int AS $$ DECLARE x int; BEGIN SELECT v INTO x FROM t "
        "WHERE id = k; IF NOT FOUND THEN RETURN -1; END IF; RETURN x; END $$ LANGUAGE plpgsql")
    run("SELECT look(2), look(9)", [(20, -1)])
    run("CREATE FUNCTION two(k int) RETURNS text AS $$ DECLARE a int; b int; BEGIN "
        "SELECT id, v FROM t WHERE id >= k ORDER BY id INTO a, b; RETURN a || '/' || b; END $$ LANGUAGE plpgsql")
    run("SELECT two(2), two(9)", [("2/20", None)])
    run("CREATE FUNCTION strict1(k int) RETURNS int AS $$ DECLARE x int; BEGIN "
        "SELECT v INTO STRICT x FROM t WHERE id >= k; RETURN x; END $$ LANGUAGE plpgsql")
    run("SELECT strict1(3)", [(30,)])
    fails("SELECT strict1(9)", "P0002", "query returned no rows")
    fails("SELECT strict1(1)", "P0003", "more than one row")

    # RAISE, its levels, conditions and options; ASSERT.
    run("CREATE FUNCTION boom(x int) RETURNS int AS $$ BEGIN IF x < 0 THEN "
        "RAISE EXCEPTION 'negative: % (%%)', x USING ERRCODE = 'check_violation'; END IF; "
        "RAISE NOTICE 'fine %', x; RAISE WARNING 'w'; RETURN x; END $$ LANGUAGE plpgsql")
    run("SELECT boom(1)", [(1,)])
    fails("SELECT boom(-4)", "23514", "negative: -4 (%)")
    fails("DO $$ BEGIN RAISE unique_violation; END $$", "23505", "unique_violation")
    fails("DO $$ BEGIN RAISE SQLSTATE '22012'; END $$", "22012")
    fails("DO $$ BEGIN RAISE EXCEPTION USING MESSAGE = 'custom ' || 1, ERRCODE = '23505'; END $$", "23505", "custom 1")
    fails("DO $$ BEGIN RAISE 'plain %', NULL; END $$", "P0001", "plain <NULL>")
    run("CREATE FUNCTION asrt(x int) RETURNS int AS $$ BEGIN ASSERT x > 0, 'x must be positive'; RETURN x; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT asrt(1)", [(1,)])
    fails("SELECT asrt(0)", "P0004", "x must be positive")

    # Exception handlers.
    run("CREATE FUNCTION safe_div(a int, b int) RETURNS text AS $$ BEGIN RETURN (a / b)::text; "
        "EXCEPTION WHEN division_by_zero THEN RETURN 'div: ' || SQLERRM || ' ' || SQLSTATE; END $$ LANGUAGE plpgsql")
    run("SELECT safe_div(6, 3), safe_div(1, 0)", [("2", "div: division by zero 22012")])
    run("CREATE FUNCTION catch(x int) RETURNS text AS $$ BEGIN BEGIN RAISE EXCEPTION 'inner %', x; "
        "EXCEPTION WHEN SQLSTATE '22012' THEN RETURN 'zero'; WHEN others THEN RETURN 'caught ' || SQLERRM; END; "
        "END $$ LANGUAGE plpgsql")
    run("SELECT catch(7)", [("caught inner 7",)])
    run("CREATE FUNCTION rethrow() RETURNS int AS $$ BEGIN RETURN 1 / 0; EXCEPTION WHEN others THEN RAISE; END $$ "
        "LANGUAGE plpgsql")
    fails("SELECT rethrow()", "22012")

    # Procedures: changes, FOUND after them, GET DIAGNOSTICS, INOUT, upserts.
    run("CREATE PROCEDURE bump(k int, d int) LANGUAGE plpgsql AS $$ BEGIN UPDATE t SET v = v + d WHERE id = k; "
        "IF NOT FOUND THEN RAISE EXCEPTION 'no row %', k; END IF; END $$")
    run("CALL bump(1, 5)")
    run("SELECT v FROM t WHERE id = 1", [(15,)])
    fails("CALL bump(99, 1)", "P0001", "no row 99")
    run("CREATE PROCEDURE up2(k int) LANGUAGE plpgsql AS $$ BEGIN BEGIN INSERT INTO t VALUES (k, 0); "
        "EXCEPTION WHEN unique_violation THEN UPDATE t SET v = v + 1 WHERE id = k; END; END $$")
    run("CALL up2(1)")
    run("CALL up2(4)")
    run("SELECT id, v FROM t ORDER BY id", [(1, 16), (2, 20), (3, 30), (4, 0)])
    run("CREATE PROCEDURE dbl(INOUT n int) LANGUAGE plpgsql AS $$ BEGIN n := n * 2; RETURN; END $$")
    run("CALL dbl(21)", [(42,)])
    run("CREATE PROCEDURE counted(OUT n int) LANGUAGE plpgsql AS $$ BEGIN UPDATE t SET v = v WHERE id > 1; "
        "GET DIAGNOSTICS n = ROW_COUNT; END $$")
    run("CALL counted(NULL)", [(3,)])

    # DO blocks, PERFORM, EXECUTE, cursors, void functions.
    run("DO $$ BEGIN RAISE NOTICE 'hello'; END $$")
    run("DO $$ DECLARE n int; BEGIN INSERT INTO t VALUES (5, 50); UPDATE t SET v = v + 1 WHERE id = 5; END $$")
    run("SELECT v FROM t WHERE id = 5", [(51,)])
    run("DO LANGUAGE plpgsql $$ BEGIN IF (SELECT count(*) FROM t) > 4 THEN DELETE FROM t WHERE id = 5; END IF; "
        "END $$")
    run("SELECT count(*) FROM t", [(4,)])
    run("DO $$ BEGIN PERFORM set_config('app.done', 'yes', false); PERFORM 1 FROM t WHERE id = 99; "
        "IF FOUND THEN RAISE EXCEPTION 'found?'; END IF; PERFORM 1 FROM t WHERE id = 1; "
        "IF NOT FOUND THEN RAISE EXCEPTION 'not found?'; END IF; END $$")
    run("SHOW app.done", [("yes",)])
    run("DO $$ BEGIN EXECUTE 'INSERT INTO t VALUES (7, 7)'; END $$")
    run("SELECT v FROM t WHERE id = 7", [(7,)])
    run("CREATE FUNCTION cur() RETURNS int AS $$ DECLARE c CURSOR FOR SELECT v FROM t ORDER BY v; x int; "
        "s int := 0; BEGIN OPEN c; LOOP FETCH c INTO x; EXIT WHEN NOT FOUND; s := s + x; END LOOP; CLOSE c; "
        "RETURN s; END $$ LANGUAGE plpgsql")
    run("SELECT cur()", [(16 + 20 + 30 + 0 + 7,)])
    run("CREATE FUNCTION nothing() RETURNS void AS $$ BEGIN PERFORM 1; RETURN; END $$ LANGUAGE plpgsql")
    run("SELECT nothing()", [(None,)])

    # What is refused, and syntax errors.
    fails("DO $$ BEGIN SELECT 1; END $$", "42601", "no destination")
    fails("DO $$ DECLARE r t%ROWTYPE; BEGIN NULL; END $$", "0A000", "%ROWTYPE")
    fails("DO $$ BEGIN RETURN NEXT 1; END $$", "0A000", "RETURN NEXT")
    fails("DO $$ BEGIN EXECUTE 'SELECT 1' INTO x; END $$", "0A000", "EXECUTE ... INTO")
    fails("DO $$ DECLARE n int; BEGIN INSERT INTO t VALUES (8, 8) RETURNING id INTO n; END $$", "0A000", "RETURNING")
    fails("DO $$ BEGIN x := ; END $$", "42601", "syntax error")
    fails("DO $$ BEGIN IF true THEN NULL; END $$", "42601", "end of input")
    fails("DO $$ BEGIN EXIT; END $$", "42601", "outside a loop")
    fails("DO $$ BEGIN RAISE no_such_condition; END $$", "42704")
    fails("CREATE FUNCTION trg() RETURNS trigger AS $$ BEGIN RETURN NEW; END $$ LANGUAGE plpgsql", "0A000")
    fails("DO LANGUAGE plperl $$ 1 $$", "0A000")
    db.close()
    print("plpgsql: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
