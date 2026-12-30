"""PostgreSQL's PL/pgSQL, read as SQL/PSM: functions, procedures and DO
blocks with variables, IF, CASE, every kind of loop with labels, EXIT and
CONTINUE, SELECT ... INTO (STRICT), FOUND, PERFORM, RAISE and its
conditions, ASSERT, exception handlers with SQLERRM and SQLSTATE, cursors,
EXECUTE and GET DIAGNOSTICS, trigger functions with NEW, OLD, the TG_
variables and RETURN NULL, and assignments of values of other types and
of rows, each against what PostgreSQL gives."""
import decimal
import importlib.util
import os
import shutil
import sys
import tempfile

CHECKS = [0]


def check(ok, context):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(context)


def changing_functions(run, fails):
    """Functions that change data, as PostgreSQL's VOLATILE function may:
    PL/pgSQL and LANGUAGE sql bodies, called by queries over the tables
    they change (which read the rows they started with), by PERFORM and
    assignments, by triggers; STABLE and IMMUTABLE ones may not. The
    expected values are PostgreSQL 17's."""
    run("CREATE TABLE wf_b (id int PRIMARY KEY, w int)")
    run("INSERT INTO wf_b VALUES (1, 10), (2, 20), (3, 30)")
    run("CREATE TABLE wf_log (id serial PRIMARY KEY, msg text)")
    run("CREATE FUNCTION wf_bump(k int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN UPDATE wf_b SET w = w + 1 "
        "WHERE id = k; INSERT INTO wf_log(msg) VALUES ('bump ' || k); RETURN (SELECT w FROM wf_b WHERE id = k); "
        "END $$")
    # The query reads the rows as they were when it started; the function sees its own changes.
    run("SELECT wf_bump(id), w FROM wf_b ORDER BY id", [(11, 10), (21, 20), (31, 30)])
    run("SELECT * FROM wf_b ORDER BY id", [(1, 11), (2, 21), (3, 31)])
    run("SELECT msg FROM wf_log ORDER BY id", [("bump 1",), ("bump 2",), ("bump 3",)])
    run("SELECT wf_bump(1)", [(12,)])
    run("SELECT wf_bump(x) FROM (VALUES (2), (3)) AS v(x)", [(22,), (32,)])
    run("SELECT b.id, wf_bump(b.id) FROM wf_b AS b JOIN wf_b AS c ON c.id = b.id WHERE b.id = 2", [(2, 23)])
    # LANGUAGE sql: a change's RETURNING, several statements, void, SETOF, the first row.
    run("CREATE FUNCTION wf_ins(m text) RETURNS int LANGUAGE sql AS $$ INSERT INTO wf_log(msg) VALUES (m) "
        "RETURNING id $$")
    run("SELECT wf_ins('hello')", [(8,)])
    run("CREATE FUNCTION wf_two(m text) RETURNS bigint LANGUAGE sql AS $$ INSERT INTO wf_log(msg) VALUES (m); "
        "SELECT count(*) FROM wf_log $$")
    run("SELECT wf_two('x')", [(9,)])
    run("CREATE FUNCTION wf_void(m text) RETURNS void LANGUAGE sql AS $$ DELETE FROM wf_log WHERE msg = m $$")
    run("SELECT wf_void('hello')", [(None,)])
    run("SELECT count(*) FROM wf_log", [(8,)])
    run("CREATE FUNCTION wf_set(k int) RETURNS SETOF int LANGUAGE sql AS $$ INSERT INTO wf_log(msg) "
        "SELECT 'g' || g FROM generate_series(1, k) g RETURNING id $$")
    run("SELECT * FROM wf_set(2)", [(10,), (11,)])
    run("CREATE FUNCTION wf_first() RETURNS int LANGUAGE sql AS $$ SELECT id FROM wf_b ORDER BY id DESC $$")
    run("SELECT wf_first()", [(3,)])
    # STABLE and IMMUTABLE change nothing; pg_proc says which is which.
    run("CREATE FUNCTION wf_st(k int) RETURNS int STABLE LANGUAGE plpgsql AS $$ BEGIN UPDATE wf_b SET w = 0 "
        "WHERE id = k; RETURN 1; END $$")
    fails("SELECT wf_st(1)", "0A000", "UPDATE is not allowed in a non-volatile function")
    run("CREATE FUNCTION wf_im(k int) RETURNS int IMMUTABLE LANGUAGE plpgsql AS $$ BEGIN INSERT INTO wf_log(msg) "
        "VALUES ('i'); RETURN 1; END $$")
    fails("SELECT wf_im(1)", "0A000", "INSERT is not allowed in a non-volatile function")
    run("CREATE FUNCTION wf_st2(k int) RETURNS int STABLE LANGUAGE sql AS $$ DELETE FROM wf_log WHERE id = k "
        "RETURNING 1 $$")
    fails("SELECT wf_st2(1)", "0A000", "DELETE is not allowed in a non-volatile function")
    run("SELECT proname, provolatile FROM pg_proc WHERE proname IN ('wf_bump', 'wf_st', 'wf_im') ORDER BY 1",
        [("wf_bump", "v"), ("wf_im", "i"), ("wf_st", "s")])
    # A failing query takes its functions' changes with it.
    run("CREATE FUNCTION wf_fail() RETURNS int LANGUAGE plpgsql AS $$ BEGIN INSERT INTO wf_log(msg) "
        "VALUES ('lost'); RAISE EXCEPTION 'no'; END $$")
    fails("SELECT wf_fail()", "P0001", "no")
    run("SELECT count(*) FROM wf_log WHERE msg = 'lost'", [(0,)])
    # PERFORM, assignments and functions inside functions.
    run("DO $$ BEGIN PERFORM wf_bump(2); END $$")
    run("SELECT w FROM wf_b WHERE id = 2", [(24,)])
    run("CREATE FUNCTION wf_outer() RETURNS int LANGUAGE plpgsql AS $$ DECLARE n int; BEGIN n := wf_bump(3); "
        "PERFORM wf_ins('o'); RETURN n; END $$")
    run("SELECT wf_outer()", [(33,)])
    run("SELECT count(*) FROM wf_log WHERE msg = 'o'", [(1,)])
    # FOR over a change's RETURNING rows, into a record or variables.
    run("DO $$ DECLARE r record; BEGIN FOR r IN INSERT INTO wf_log(msg) VALUES ('a'), ('b') RETURNING id, msg "
        "LOOP INSERT INTO wf_log(msg) VALUES (r.msg || '!'); END LOOP; END $$")
    run("SELECT msg FROM wf_log WHERE msg IN ('a', 'b', 'a!', 'b!') ORDER BY id", [("a",), ("b",), ("a!",), ("b!",)])
    run("DO $$ DECLARE i int; v int; t int := 0; BEGIN FOR i, v IN UPDATE wf_b SET w = w + 100 WHERE id < 3 "
        "RETURNING id, w LOOP t := t + i * v; END LOOP; INSERT INTO wf_log(msg) VALUES ('t=' || t); END $$")
    run("SELECT msg FROM wf_log WHERE msg LIKE 't=%'", [("t=360",)])
    # A trigger's function calls one that changes data.
    run("CREATE FUNCTION wf_audit(t text) RETURNS void LANGUAGE plpgsql AS $$ BEGIN INSERT INTO wf_log(msg) "
        "VALUES ('audit ' || t); END $$")
    run("CREATE FUNCTION wf_trg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM wf_audit(TG_OP); "
        "RETURN NEW; END $$")
    run("CREATE TRIGGER wf_t AFTER INSERT OR UPDATE ON wf_b FOR EACH ROW EXECUTE FUNCTION wf_trg()")
    run("INSERT INTO wf_b VALUES (5, 50)")
    run("UPDATE wf_b SET w = w + 1 WHERE id = 5")
    run("SELECT msg FROM wf_log WHERE msg LIKE 'audit%' ORDER BY id", [("audit INSERT",), ("audit UPDATE",)])
    run("SELECT * FROM wf_b ORDER BY id", [(1, 112), (2, 124), (3, 33), (5, 51)])
    # A function a change calls changes data too, as PostgreSQL's may: other rows of an
    # INSERT's table, other tables of an UPDATE's (whose own table waits: 27000).
    run("DELETE FROM wf_log")
    run("INSERT INTO wf_b VALUES (6, wf_bump(1))")
    run("SELECT * FROM wf_b ORDER BY id", [(1, 113), (2, 124), (3, 33), (5, 51), (6, 113)])
    run("SELECT msg FROM wf_log ORDER BY id", [("audit UPDATE",), ("bump 1",), ("audit INSERT",)])
    fails("UPDATE wf_b SET w = wf_bump(1) WHERE id = 5", "27000", "is being changed by the statement")
    run("DELETE FROM wf_log")
    run("CREATE FUNCTION wf_note(m text) RETURNS int LANGUAGE plpgsql AS $$ BEGIN INSERT INTO wf_log(msg) "
        "VALUES (m); RETURN length(m); END $$")
    run("UPDATE wf_b SET w = wf_note('set ' || id) WHERE id > 4")
    run("SELECT * FROM wf_b ORDER BY id", [(1, 113), (2, 124), (3, 33), (5, 5), (6, 5)])
    run("SELECT msg FROM wf_log ORDER BY id", [("set 5",), ("set 6",), ("audit UPDATE",), ("audit UPDATE",)])
    run("DELETE FROM wf_b WHERE id = 6")
    run("UPDATE wf_b SET w = 51 WHERE id = 5")
    run("UPDATE wf_b SET w = 112 WHERE id = 1")
    run("SELECT * FROM wf_b ORDER BY id", [(1, 112), (2, 124), (3, 33), (5, 51)])
    # SQL's own: a function that does not say MODIFIES SQL DATA changes nothing.
    fails("CREATE FUNCTION wf_std() RETURNS INTEGER BEGIN DELETE FROM wf_log; RETURN 1; END", "2F002")
    run("CREATE FUNCTION wf_mod() RETURNS INTEGER MODIFIES SQL DATA BEGIN INSERT INTO wf_log(msg) VALUES ('m'); "
        "RETURN 1; END")
    run("SELECT wf_mod()", [(1,)])
    run("SELECT count(*) FROM wf_log WHERE msg = 'm'", [(1,)])


def merge_variables(run, fails):
    """MERGE in a routine reads the routine's variables and parameters in
    its ON, WHEN conditions, SET and VALUES, as PostgreSQL 17's does."""
    run("CREATE TABLE mv_t (id int PRIMARY KEY, v int)")
    run("CREATE TABLE mv_s (id int, x int)")
    run("INSERT INTO mv_t VALUES (1, 1), (2, 2), (3, 3)")
    run("INSERT INTO mv_s VALUES (2, 20), (4, 40)")
    run("CREATE PROCEDURE mv_p(d int) LANGUAGE plpgsql AS $$ BEGIN MERGE INTO mv_t t USING mv_s s "
        "ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = s.x + d; END $$")
    run("CALL mv_p(5)")
    run("SELECT * FROM mv_t ORDER BY id", [(1, 1), (2, 25), (3, 3)])
    run("CREATE FUNCTION mv_f(d int) RETURNS int LANGUAGE plpgsql AS $$ DECLARE n int; lim int := d * 2; BEGIN "
        "MERGE INTO mv_t t USING mv_s s ON t.id = s.id AND s.x > lim WHEN MATCHED AND t.v > d THEN "
        "UPDATE SET v = t.v - d WHEN NOT MATCHED THEN INSERT VALUES (s.id, d); "
        "GET DIAGNOSTICS n = ROW_COUNT; RETURN n; END $$")
    run("SELECT mv_f(3)", [(2,)])
    run("SELECT * FROM mv_t ORDER BY id", [(1, 1), (2, 22), (3, 3), (4, 3)])


def triggers(run, fails):
    """Trigger functions, as PostgreSQL runs them."""
    # NEW, TG_OP and its kin; a BEFORE trigger's NEW is the row stored.
    run("CREATE TABLE tt (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, note TEXT)")
    run("CREATE FUNCTION stamp() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.name := upper(NEW.name); "
        "NEW.note := TG_OP || ' ' || TG_WHEN || ' ' || TG_LEVEL || ' ' || TG_TABLE_NAME || ' ' || TG_NAME; "
        "RETURN NEW; END $$")
    run("CREATE TRIGGER tt_stamp BEFORE INSERT OR UPDATE ON tt FOR EACH ROW EXECUTE FUNCTION stamp()")
    run("INSERT INTO tt VALUES (1, 'ann', 1, NULL)")
    run("SELECT name, note FROM tt", [("ANN", "INSERT BEFORE ROW tt tt_stamp")])
    run("UPDATE tt SET n = 2")
    run("SELECT name, n, note FROM tt", [("ANN", 2, "UPDATE BEFORE ROW tt tt_stamp")])
    fails("SELECT stamp()", "0A000", "only be called as triggers")
    # RETURN NULL leaves the row out: INSERT, UPDATE, DELETE, upserts, MERGE.
    run("CREATE FUNCTION guard() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "IF TG_OP = 'DELETE' THEN IF OLD.n = 0 THEN RETURN NULL; END IF; RETURN OLD; END IF; "
        "IF NEW.n < 0 THEN RETURN NULL; END IF; RETURN NEW; END $$")
    run("CREATE TRIGGER tt_guard BEFORE INSERT OR UPDATE OR DELETE ON tt FOR EACH ROW EXECUTE FUNCTION guard()")
    run("INSERT INTO tt VALUES (2, 'bob', -1, NULL), (3, 'cy', 0, NULL)")
    run("SELECT id FROM tt ORDER BY id", [(1,), (3,)])
    run("UPDATE tt SET n = -5 WHERE id = 3")
    run("SELECT n FROM tt WHERE id = 3", [(0,)])
    run("DELETE FROM tt")
    run("SELECT id FROM tt", [(3,)])
    run("INSERT INTO tt VALUES (3, 'x', -9, NULL) ON CONFLICT (id) DO UPDATE SET n = excluded.n")
    run("INSERT INTO tt VALUES (3, 'x', 9, NULL) ON CONFLICT (id) DO UPDATE SET n = -excluded.n")
    run("SELECT n FROM tt WHERE id = 3", [(0,)])
    run("MERGE INTO tt USING (VALUES (3, 7), (4, -1), (5, 5)) AS s(id, n) ON tt.id = s.id "
        "WHEN MATCHED THEN UPDATE SET n = s.n WHEN NOT MATCHED THEN INSERT VALUES (s.id, 'm', s.n, NULL)")
    run("SELECT id, n FROM tt ORDER BY id", [(3, 7), (5, 5)])
    run("MERGE INTO tt USING (VALUES (3), (5)) AS s(id) ON tt.id = s.id AND tt.n = 7 WHEN MATCHED THEN DELETE")
    run("SELECT id FROM tt ORDER BY id", [(5,)])
    # RETURN OLD keeps an updated row as it was; no RETURN at all fails.
    run("CREATE TABLE ko (id INTEGER PRIMARY KEY, n INTEGER)")
    run("CREATE FUNCTION keep() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF NEW.n > 100 THEN RETURN OLD; "
        "END IF; RETURN NEW; END $$")
    run("CREATE TRIGGER ko_keep BEFORE UPDATE ON ko FOR EACH ROW EXECUTE FUNCTION keep()")
    run("INSERT INTO ko VALUES (1, 1), (2, 2)")
    run("UPDATE ko SET n = n * 100")
    run("SELECT n FROM ko ORDER BY id", [(100,), (2,)])
    run("CREATE FUNCTION noret() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.n := 0; END $$")
    run("CREATE TRIGGER ko_noret BEFORE INSERT ON ko FOR EACH ROW EXECUTE FUNCTION noret()")
    fails("INSERT INTO ko VALUES (3, 3)", "2F005", "without RETURN")
    run("DROP TRIGGER ko_noret")
    # AFTER triggers: arguments, OLD and NEW as JSON, NEW.*.
    run("CREATE TABLE audit (op TEXT, args TEXT, before JSONB, after JSONB, doc JSON)")
    run("CREATE TABLE copied (id INTEGER, n INTEGER)")
    run("CREATE FUNCTION log_change() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO audit VALUES "
        "(TG_OP, TG_ARGV[0] || ',' || TG_ARGV[1] || ',' || coalesce(TG_ARGV[2], 'none') || ',' || TG_NARGS, "
        "to_jsonb(OLD), to_jsonb(NEW), row_to_json(NEW)); "
        "IF TG_OP = 'INSERT' THEN INSERT INTO copied VALUES (NEW.*); INSERT INTO copied SELECT NEW.*; END IF; "
        "RETURN NULL; END $$")
    run("CREATE TRIGGER ko_log AFTER INSERT OR UPDATE OR DELETE ON ko FOR EACH ROW "
        "EXECUTE FUNCTION log_change(a, 'b c')")
    run("INSERT INTO ko VALUES (5, 50)")
    run("UPDATE ko SET n = 51 WHERE id = 5")
    run("DELETE FROM ko WHERE id = 5")
    run("SELECT op, args, before, after, doc FROM audit", [
        ("INSERT", "a,b c,none,2", None, '{"n": 50, "id": 5}', '{"id":5,"n":50}'),
        ("UPDATE", "a,b c,none,2", '{"n": 50, "id": 5}', '{"n": 51, "id": 5}', '{"id":5,"n":51}'),
        ("DELETE", "a,b c,none,2", '{"n": 51, "id": 5}', None, None)])
    run("SELECT * FROM copied", [(5, 50), (5, 50)])
    run("CREATE TABLE argv (id INTEGER PRIMARY KEY, s TEXT)")
    run("CREATE FUNCTION show_args() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE a text; BEGIN "
        "NEW.s := ''; FOREACH a IN ARRAY TG_ARGV LOOP NEW.s := NEW.s || a || ';'; END LOOP; RETURN NEW; END $$")
    run("CREATE TRIGGER argv_t BEFORE INSERT ON argv FOR EACH ROW EXECUTE FUNCTION show_args(Word, \"Quoted\", "
        "'it''s', 3.5, -2)")
    run("INSERT INTO argv VALUES (1, NULL)")
    run("SELECT s FROM argv", [("word;Quoted;it's;3.5;-2;",)])
    # A statement trigger reads its transition table.
    run("CREATE TABLE totals (n INTEGER)")
    run("INSERT INTO totals VALUES (0)")
    run("CREATE FUNCTION add_rows() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE c int; BEGIN "
        "SELECT count(*) INTO c FROM fresh; UPDATE totals SET n = n + c; RETURN NULL; END $$")
    run("CREATE TRIGGER ko_rows AFTER INSERT ON ko REFERENCING NEW TABLE AS fresh FOR EACH STATEMENT "
        "EXECUTE FUNCTION add_rows()")
    run("INSERT INTO ko VALUES (10, 1), (11, 1), (12, 1)")
    run("INSERT INTO ko VALUES (13, 1)")
    run("SELECT n FROM totals", [(4,)])
    # A BEFORE trigger changes data, as PostgreSQL's may: each row's comes first,
    # the statement trigger after reads them all.
    run("CREATE FUNCTION writes() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO totals VALUES (1); "
        "RETURN NEW; END $$")
    run("CREATE TRIGGER ko_writes BEFORE INSERT ON ko FOR EACH ROW EXECUTE FUNCTION writes()")
    run("INSERT INTO ko VALUES (20, 1), (21, 1)")
    run("SELECT n FROM totals ORDER BY n", [(3,), (3,), (6,)])
    run("DROP TRIGGER ko_writes")
    run("DELETE FROM totals WHERE n = 3")
    run("UPDATE totals SET n = 4")
    # pg_trigger_depth(): 0 outside, the bodies running inside; WHEN reads the caller's.
    run("CREATE TABLE chain (id INTEGER PRIMARY KEY, depth INTEGER)")
    run("CREATE FUNCTION next_link() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "INSERT INTO chain VALUES (NEW.id + 1, pg_trigger_depth()); RETURN NULL; END $$")
    run("CREATE TRIGGER chain_next AFTER INSERT ON chain FOR EACH ROW WHEN (pg_trigger_depth() < 2) "
        "EXECUTE FUNCTION next_link()")
    run("INSERT INTO chain VALUES (1, pg_trigger_depth())")
    run("SELECT * FROM chain ORDER BY id", [(1, 0), (2, 1), (3, 2)])
    run("SELECT pg_trigger_depth()", [(0,)])
    # Handlers inside, RAISE out of it; FOR ROW and EXECUTE PROCEDURE.
    run("CREATE TABLE chk (id INTEGER PRIMARY KEY, depth INTEGER)")
    run("CREATE FUNCTION checked() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "IF NEW.depth > 10 THEN RAISE EXCEPTION 'too deep: %', NEW.depth USING ERRCODE = '22023'; END IF; "
        "BEGIN NEW.depth := 100 / NEW.depth; EXCEPTION WHEN division_by_zero THEN NEW.depth := -1; END; "
        "RETURN NEW; END $$")
    run("CREATE TRIGGER chk_t BEFORE INSERT ON chk FOR ROW EXECUTE PROCEDURE checked()")
    run("INSERT INTO chk VALUES (1, 0), (2, 4)")
    run("SELECT * FROM chk ORDER BY id", [(1, -1), (2, 25)])
    fails("INSERT INTO chk VALUES (3, 11)", "22023", "too deep: 11")
    run("SELECT count(*) FROM chk", [(2,)])
    # Generated columns follow NEW; INSTEAD OF a view's INSERT; WHEN.
    run("CREATE TABLE gen (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER GENERATED ALWAYS AS (a * 10) STORED)")
    run("CREATE FUNCTION twice() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.a := NEW.a * 2; RETURN NEW; "
        "END $$")
    run("CREATE TRIGGER gen_t BEFORE INSERT OR UPDATE ON gen FOR EACH ROW EXECUTE FUNCTION twice()")
    run("INSERT INTO gen (id, a) VALUES (1, 1)")
    run("UPDATE gen SET a = 3")
    run("SELECT a, b FROM gen", [(6, 60)])
    run("CREATE VIEW chk_view AS SELECT id, depth FROM chk")
    run("CREATE FUNCTION via_view() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "INSERT INTO chk VALUES (NEW.id, NEW.depth + 1); RETURN NEW; END $$")
    run("CREATE TRIGGER chk_view_t INSTEAD OF INSERT ON chk_view FOR EACH ROW EXECUTE FUNCTION via_view()")
    run("INSERT INTO chk_view VALUES (9, 1)")
    run("SELECT depth FROM chk WHERE id = 9", [(50,)])
    run("CREATE TABLE seen (id INTEGER, change TEXT)")
    run("CREATE FUNCTION note_change() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "INSERT INTO seen VALUES (NEW.id, OLD.depth || '->' || NEW.depth); RETURN NULL; END $$")
    run("CREATE TRIGGER chk_seen AFTER UPDATE ON chk FOR EACH ROW WHEN (OLD.depth IS DISTINCT FROM NEW.depth) "
        "EXECUTE FUNCTION note_change()")
    run("UPDATE chk SET depth = depth WHERE id = 1")
    run("UPDATE chk SET depth = 7 WHERE id = 2")
    run("SELECT * FROM seen", [(2, "25->7")])
    # Schemas: TG_TABLE_SCHEMA; a replaced function serves the next statement.
    run("CREATE SCHEMA trg")
    run("CREATE TABLE trg.items (id INTEGER PRIMARY KEY, s TEXT)")
    run("CREATE FUNCTION trg.whereami() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "NEW.s := TG_TABLE_SCHEMA || '.' || TG_RELNAME; RETURN NEW; END $$")
    run("CREATE TRIGGER items_t BEFORE INSERT ON trg.items FOR EACH ROW EXECUTE FUNCTION trg.whereami()")
    run("INSERT INTO trg.items VALUES (1, NULL)")
    run("CREATE OR REPLACE FUNCTION trg.whereami() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "NEW.s := 'replaced'; RETURN NEW; END $$")
    run("INSERT INTO trg.items VALUES (2, NULL)")
    run("SELECT s FROM trg.items ORDER BY id", [("trg.items",), ("replaced",)])
    # What is refused.
    fails("CREATE TRIGGER nofn BEFORE INSERT ON ko FOR EACH ROW EXECUTE FUNCTION no_such_fn()", "42883")
    run("CREATE FUNCTION plain() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$")
    fails("CREATE TRIGGER notrg BEFORE INSERT ON ko FOR EACH ROW EXECUTE FUNCTION plain()", "42P17")
    run("CREATE FUNCTION nofield() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.nope := 1; RETURN NEW; END $$")
    fails("CREATE TRIGGER nf BEFORE INSERT ON ko FOR EACH ROW EXECUTE FUNCTION nofield()", "42703", 'no field "nope"')
    fails("CREATE FUNCTION argtrg(a int) RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$", "42P13")
    fails("CREATE FUNCTION sqltrg() RETURNS trigger LANGUAGE sql AS $$ SELECT 1 $$", "42P13")
    fails("CREATE FUNCTION badret() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$", "0A000")
    fails("CREATE FUNCTION badsyn() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF NEW.a THEN END $$", "42601")
    run("SELECT p.proname, p.prorettype, l.lanname, pg_get_function_result(p.oid) FROM pg_proc p "
        "JOIN pg_language l ON l.oid = p.prolang WHERE p.proname = 'stamp'", [("stamp", 2279, "plpgsql", "trigger")])


def records(run, fails):
    """A record takes the row of any query: SELECT ... INTO of a join, of
    some columns, of aggregates, FETCH, EXECUTE and RETURNING ... INTO; its
    fields named as the query names its columns. The expected values are
    PostgreSQL 17's."""
    run("CREATE TABLE rc_cust (id int PRIMARY KEY, name text)")
    run("CREATE TABLE rc_ord (id int PRIMARY KEY, cust_id int, total numeric(10,2))")
    run("CREATE TABLE rc_log (id int, what text)")
    run("INSERT INTO rc_cust VALUES (1, 'ann'), (2, 'bob')")
    run("INSERT INTO rc_ord VALUES (10, 1, 12.50), (11, 2, 7.25), (12, 1, 3.00)")
    run("CREATE FUNCTION rc_join(p int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT o.id, o.total, c.name INTO r FROM rc_ord o JOIN rc_cust c ON c.id = o.cust_id WHERE o.id = p; "
        "IF NOT FOUND THEN RETURN 'none'; END IF; RETURN r.name || ':' || r.total || ':' || r.id; END $$")
    run("SELECT rc_join(10), rc_join(11), rc_join(99)", [("ann:12.50:10", "bob:7.25:11", "none")])
    run("CREATE FUNCTION rc_sums(p int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT count(*) AS n, sum(total) AS s INTO r FROM rc_ord WHERE cust_id = p; RETURN r.n || '/' || r.s; "
        "END $$")
    run("SELECT rc_sums(1), rc_sums(3)", [("2/15.50", None)])
    run("CREATE FUNCTION rc_strict(p int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT id, name INTO STRICT r FROM rc_cust WHERE id = p; RETURN r.name; END $$")
    run("SELECT rc_strict(2)", [("bob",)])
    fails("SELECT rc_strict(5)", "P0002", "query returned no rows")
    run("CREATE FUNCTION rc_count() RETURNS int LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT count(*) INTO r FROM rc_ord; RETURN r.count; END $$")
    run("SELECT rc_count()", [(3,)])
    run("CREATE FUNCTION rc_fetch() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; c CURSOR FOR "
        "SELECT o.id, c.name FROM rc_ord o JOIN rc_cust c ON c.id = o.cust_id ORDER BY o.id; t text := ''; BEGIN "
        "OPEN c; LOOP FETCH c INTO r; EXIT WHEN NOT FOUND; t := t || r.id || r.name || ','; END LOOP; CLOSE c; "
        "RETURN t; END $$")
    run("SELECT rc_fetch()", [("10ann,11bob,12ann,",)])
    run("CREATE FUNCTION rc_dyn(tbl text) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "EXECUTE format('SELECT id, name FROM %I ORDER BY id DESC LIMIT 1', tbl) INTO r; RETURN r.id || r.name; "
        "END $$")
    run("SELECT rc_dyn('rc_cust')", [("2bob",)])
    # A record no statement read yet takes a row of other columns.
    run("CREATE FUNCTION rc_two() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "EXECUTE 'SELECT 1 AS a' INTO r; EXECUTE 'SELECT ''x'' AS b' INTO r; RETURN r.b; END $$")
    run("SELECT rc_two()", [("x",)])
    run("CREATE FUNCTION rc_ret() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "INSERT INTO rc_cust VALUES (3, 'cy') RETURNING id, upper(name) AS u INTO r; RETURN r.u || r.id; END $$")
    run("SELECT rc_ret()", [("CY3",)])
    # Its fields in statements, a loop's rows, NULLs for no row, a trigger's.
    run("CREATE FUNCTION rc_use() RETURNS int LANGUAGE plpgsql AS $$ DECLARE r record; n int; BEGIN "
        "SELECT id, name INTO r FROM rc_cust WHERE id = 1; SELECT count(*) INTO n FROM rc_ord WHERE cust_id = r.id; "
        "INSERT INTO rc_log VALUES (r.id, r.name); UPDATE rc_log SET what = upper(r.name) WHERE id = r.id; "
        "RETURN n; END $$")
    run("SELECT rc_use()", [(2,)])
    run("SELECT * FROM rc_log", [(1, "ANN")])
    run("CREATE FUNCTION rc_loop() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; t text := ''; BEGIN "
        "FOR i IN 10..12 LOOP SELECT o.id, c.name, o.total INTO r FROM rc_ord o JOIN rc_cust c ON c.id = o.cust_id "
        "WHERE o.id = i; t := t || r.name || r.total || ';'; END LOOP; RETURN t; END $$")
    run("SELECT rc_loop()", [("ann12.50;bob7.25;ann3.00;",)])
    run("CREATE FUNCTION rc_none() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT id, name INTO r FROM rc_cust WHERE id = 99; RETURN coalesce(r.name, 'null'); END $$")
    run("SELECT rc_none()", [("null",)])
    run("CREATE FUNCTION rc_later() RETURNS int LANGUAGE plpgsql AS $$ DECLARE r record; i int := 0; BEGIN "
        "LOOP i := i + 1; IF i > 1 THEN RETURN r.v; END IF; SELECT 41 + i AS v INTO r; END LOOP; END $$")
    run("SELECT rc_later()", [(42,)])
    run("CREATE FUNCTION rc_inner() RETURNS text LANGUAGE plpgsql AS $$ DECLARE t text := ''; BEGIN "
        "DECLARE r record; BEGIN SELECT name INTO r FROM rc_cust WHERE id = 1; t := r.name; END; RETURN t; END $$")
    run("SELECT rc_inner()", [("ann",)])
    run("CREATE FUNCTION rc_trig() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT count(*) AS n INTO r FROM rc_ord WHERE cust_id = NEW.id; "
        "INSERT INTO rc_log VALUES (NEW.id, 'orders ' || r.n); RETURN NEW; END $$")
    run("CREATE TRIGGER rc_tg AFTER INSERT ON rc_cust FOR EACH ROW EXECUTE FUNCTION rc_trig()")
    run("INSERT INTO rc_cust VALUES (4, 'dee')")
    run("SELECT * FROM rc_log ORDER BY id", [(1, "ANN"), (4, "orders 0")])
    # RETURN casts its value to the function's type; a function per row.
    run("CREATE FUNCTION rc_cast() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT o.id, c.id INTO r FROM rc_ord o JOIN rc_cust c ON c.id = o.cust_id WHERE o.id = 11; "
        "RETURN r.id; END $$")
    run("SELECT id, rc_cast() FROM rc_cust ORDER BY id", [(1, "11"), (2, "11"), (3, "11"), (4, "11")])
    run("CREATE FUNCTION rc_num(p int) RETURNS numeric LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT o.total * 2 AS dbl, o.cust_id INTO r FROM rc_ord o WHERE o.id = p; RETURN r.dbl; END $$")
    run("SELECT rc_num(10)", [(decimal.Decimal("25.00"),)])
    run("CREATE FUNCTION rc_next() RETURNS SETOF rc_cust LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT id, name INTO r FROM rc_cust WHERE id = 1; RETURN NEXT r; END $$")
    run("SELECT * FROM rc_next()", [(1, "ann")])
    # As PostgreSQL has them: what is not assigned or not a field, a record
    # in a list of targets. A field the record has not is refused as the
    # function is made (PostgreSQL's, as it runs).
    run("CREATE FUNCTION rc_unset() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN RETURN r.x; END $$")
    fails("SELECT rc_unset()", "55000", 'record "r" is not assigned yet')
    fails("CREATE FUNCTION rc_nofield() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
          "SELECT 1 AS a INTO r; RETURN r.b; END $$", "42703", 'record "r" has no field "b"')
    fails("CREATE FUNCTION rc_list() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; x int; BEGIN "
          "SELECT id, name INTO r, x FROM rc_cust LIMIT 1; RETURN 'x'; END $$", "42601",
          "record variable cannot be part of multiple-item INTO list")


def assignments(run, fails):
    """PL/pgSQL's assignment: a value of another type converts to the
    variable's (an integer into a text variable, '8' into an integer
    one); SELECT ... INTO fills the targets in order, a target past the
    columns NULL and a column past the targets unused; a variable of a
    composite type takes a row field by field the same way, from :=, a
    default or SELECT INTO; a record variable alone is the row it took.
    The expected values are PostgreSQL 17's."""
    run("CREATE FUNCTION as_text() RETURNS text LANGUAGE plpgsql AS $$ DECLARE t text; n integer; d date; "
        "BEGIN t := 5; SELECT '7' INTO n; d := '2024-02-29'; RETURN t || '/' || (n + 1) || '/' || (d + 1); END $$")
    run("SELECT as_text()", [("5/8/2024-03-01",)])
    run("CREATE FUNCTION as_pad() RETURNS text LANGUAGE plpgsql AS $$ DECLARE a integer; b integer; c text; "
        "BEGIN SELECT 1 INTO a, b; SELECT 2, 'x', 'unused' INTO b, c; "
        "RETURN a || ',' || coalesce(b::text, 'null') || ',' || c; END $$")
    run("SELECT as_pad()", [("1,2,x",)])
    run("CREATE FUNCTION as_found() RETURNS text LANGUAGE plpgsql AS $$ DECLARE a integer; b text; "
        "BEGIN SELECT 4 INTO STRICT a, b; IF FOUND THEN RETURN a || coalesce(b, '-'); END IF; RETURN 'no'; END $$")
    run("SELECT as_found()", [("4-",)])
    run("CREATE FUNCTION as_bad() RETURNS integer LANGUAGE plpgsql AS $$ DECLARE n integer; "
        "BEGIN n := 'x'; RETURN n; END $$")
    fails("SELECT as_bad()", "22018")
    run("CREATE TYPE as_pair AS (a integer, b text)")
    run("CREATE TYPE as_tpair AS (a text, b text)")
    run("CREATE TABLE as_t (id integer PRIMARY KEY, p as_pair)")
    run("INSERT INTO as_t VALUES (1, ROW(1, 'x'))")
    run("CREATE FUNCTION as_row() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r as_pair := ROW(3, 'd'); "
        "s as_pair; u as_tpair; BEGIN s := ROW(1, 'x', 3); u := ROW(5, 6); "
        "RETURN r::text || s::text || u::text; END $$")
    run("SELECT as_row()", [("(3,d)(1,x)(5,6)",)])
    run("CREATE FUNCTION as_short() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r as_pair; "
        "BEGIN r := ROW(1); RETURN r::text; END $$")
    run("SELECT as_short()", [("(1,)",)])
    run("CREATE FUNCTION as_once() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r as_pair; n integer := 0; "
        "BEGIN r := ROW(n + 1, 'q'); r := ROW(r.a + 10, r.b || r.a); RETURN r::text; END $$")
    run("SELECT as_once()", [("(11,q1)",)])
    run("CREATE FUNCTION as_into() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r as_pair; u as_tpair; "
        "BEGIN SELECT 8 INTO r; SELECT p INTO u FROM as_t WHERE id = 1; RETURN r::text || u::text; END $$")
    run("SELECT as_into()", [('(8,)("(1,x)",)',)])
    run("CREATE FUNCTION as_whole() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; "
        "BEGIN SELECT id, p INTO r FROM as_t WHERE id = 1; RETURN r::text; END $$")
    run("SELECT as_whole()", [('(1,"(1,x)")',)])
    run("CREATE FUNCTION as_wrong() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r as_pair; "
        "BEGIN SELECT p INTO r FROM as_t WHERE id = 1; RETURN r::text; END $$")
    fails("SELECT as_wrong()", "22018")


def stored(dsadb, path, holder, run):
    """A trigger function kept with the database, and as its dump makes it."""
    holder[0] = dsadb.connect(live=path)
    run("CREATE TABLE t (id INTEGER PRIMARY KEY, s TEXT)")
    run("CREATE FUNCTION mark() RETURNS trigger LANGUAGE plpgsql AS $$ /* a * comment */ BEGIN "
        "NEW.s := NEW.s || '*' || E'\\\\'; RETURN NEW; END $$")
    run("CREATE TRIGGER t_mark BEFORE INSERT ON t FOR EACH ROW EXECUTE FUNCTION mark()")
    run("INSERT INTO t VALUES (1, 'a')")
    holder[0].close()
    holder[0] = dsadb.connect(live=path)
    run("INSERT INTO t VALUES (2, 'b')")
    run("SELECT s FROM t ORDER BY id", [("a*\\",), ("b*\\",)])
    holder[0].close()


def main():
    spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    db = dsadb.connect()
    holder = [db]

    def run(sql, want=None, params=None):
        db = holder[0]
        got = db.execute(sql) if params is None else db.execute(sql, params)
        if want is not None:
            check(got == want, (sql, got, want))
        else:
            CHECKS[0] += 1

    def fails(sql, sqlstate, text=None):
        db = holder[0]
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
    # Parameters' defaults, named or not, and named arguments.
    run("CREATE FUNCTION scaled(a int, b int DEFAULT 10, c int = 1) RETURNS int AS $$ BEGIN RETURN a * b + c; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT scaled(2), scaled(2, 3), scaled(2, c => 5), scaled(c := 0, a := 1)", [(21, 7, 25, 10)])
    run("CREATE FUNCTION unnamed(int, int DEFAULT 4) RETURNS int AS $$ BEGIN RETURN $1 - $2; END $$ "
        "LANGUAGE plpgsql")
    run("SELECT unnamed(10), unnamed(10, 1)", [(6, 9)])
    run("CREATE TABLE marks (who text, n int)")
    run("CREATE PROCEDURE mark(who text, n int DEFAULT 1) LANGUAGE plpgsql AS $$ BEGIN "
        "INSERT INTO marks VALUES (who, n); END $$")
    run("DO $$ BEGIN CALL mark('a'); CALL mark(n => 2, who => 'b'); PERFORM scaled(b => 0, a => 1); END $$")
    run("SELECT who, n FROM marks ORDER BY who", [("a", 1), ("b", 2)])
    fails("CREATE FUNCTION nodef(a int DEFAULT 1, b int) RETURNS int AS $$ BEGIN RETURN a; END $$ LANGUAGE plpgsql",
          "42P13")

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
    # RETURNING ... INTO: the row a change returns, NULLs for none, one at most.
    run("CREATE TABLE ids (id INTEGER GENERATED ALWAYS AS IDENTITY PRIMARY KEY, v INTEGER, s TEXT)")
    run("CREATE PROCEDURE add_id(a int, INOUT new_id int) LANGUAGE plpgsql AS $$ BEGIN "
        "INSERT INTO ids (v, s) VALUES (a, 's' || a) RETURNING id INTO new_id; "
        "IF NOT FOUND THEN RAISE EXCEPTION 'none'; END IF; END $$")
    run("CALL add_id(5, NULL)", [(1,)])
    run("CALL add_id(6, NULL)", [(2,)])
    run("DO $$ DECLARE n int; w text; BEGIN UPDATE ids SET v = v * 10 WHERE id = 1 RETURNING v, s INTO n, w; "
        "INSERT INTO ids (v, s) VALUES (n, w || '!'); END $$")
    run("DO $$ DECLARE n int; BEGIN DELETE FROM ids WHERE id = 99 RETURNING id INTO n; "
        "IF n IS NULL AND NOT FOUND THEN INSERT INTO ids (v, s) VALUES (0, 'none'); END IF; END $$")
    run("SELECT * FROM ids ORDER BY id", [(1, 50, "s5"), (2, 6, "s6"), (3, 50, "s5!"), (4, 0, "none")])
    fails("DO $$ DECLARE n int; BEGIN DELETE FROM ids WHERE id = 99 RETURNING id INTO STRICT n; END $$", "P0002")
    fails("DO $$ DECLARE n int; BEGIN UPDATE ids SET v = v + 1 RETURNING id INTO n; END $$", "P0003")
    run("SELECT sum(v) FROM ids", [(106,)])
    # A function may change data, as PostgreSQL's VOLATILE function does.
    run("CREATE TABLE grabbed (id serial PRIMARY KEY, v int)")
    run("CREATE FUNCTION grab() RETURNS int AS $$ DECLARE n int; BEGIN INSERT INTO grabbed (v) VALUES (1) "
        "RETURNING id INTO n; RETURN n; END $$ LANGUAGE plpgsql")
    run("SELECT grab()", [(1,)])
    run("SELECT grab()", [(2,)])
    # EXECUTE ... INTO [STRICT] ... USING: $1, $2 are USING's values.
    run("CREATE FUNCTION count_of(tab text) RETURNS bigint LANGUAGE plpgsql AS $$ DECLARE n bigint; BEGIN "
        "EXECUTE 'SELECT count(*) FROM ' || quote_ident(tab) INTO n; RETURN n; END $$")
    run("SELECT count_of('ids')", [(4,)])
    run("CREATE FUNCTION pick(lo int, hi int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE a int; b text; BEGIN "
        "EXECUTE 'SELECT v, s FROM ids WHERE id BETWEEN $1 AND $2 OR id = $1 ORDER BY id DESC' INTO a, b "
        "USING lo, hi; RETURN a || b; END $$")
    run("SELECT pick(1, 2), pick(8, 9)", [("6s6", None)])
    run("CREATE FUNCTION exactly(k int) RETURNS int LANGUAGE plpgsql AS $$ DECLARE r int; BEGIN "
        "EXECUTE 'SELECT v FROM ids WHERE id >= $1' INTO STRICT r USING k; RETURN r; END $$")
    run("SELECT exactly(4)", [(0,)])
    fails("SELECT exactly(1)", "P0003")
    fails("SELECT exactly(9)", "P0002")
    run("DO $$ DECLARE n int; BEGIN EXECUTE 'UPDATE ids SET v = v + $1 WHERE id = $2' USING 1, 4; "
        "EXECUTE 'INSERT INTO ids (v, s) VALUES ($1, $2) RETURNING id' INTO n USING 7, 'dyn'; "
        "EXECUTE format('UPDATE ids SET s = s || %L WHERE id = $1', '+') USING n; "
        "EXECUTE 'SELECT * FROM ids WHERE id > $1' USING 100; IF FOUND THEN RAISE EXCEPTION 'found?'; END IF; "
        "END $$")
    run("SELECT id, v, s FROM ids WHERE id >= 4 ORDER BY id", [(4, 1, "none"), (5, 7, "dyn+")])
    fails("DO $$ DECLARE n int; BEGIN EXECUTE 'DELETE FROM ids WHERE id = 99' INTO n; END $$", "42601")
    fails("DO $$ BEGIN EXECUTE 'SELECT $2' USING 1; END $$", "42P02")
    # %ROWTYPE and %TYPE: a table's row and a column's type; records filled from one table.
    run("CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT, salary DECIMAL(10,2))")
    run("INSERT INTO emp VALUES (1, 'ann', 100), (2, 'bob', 200)")
    run("CREATE FUNCTION raise_of(k int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE e emp%ROWTYPE; "
        "s emp.salary%TYPE := 0; BEGIN SELECT * INTO e FROM emp WHERE id = k; IF NOT FOUND THEN RETURN 'none'; "
        "END IF; s := e.salary * 1.1; RETURN e.name || ':' || s; END $$")
    run("SELECT raise_of(1), raise_of(3)", [("ann:110.00", "none")])
    run("CREATE FUNCTION rec(k int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "SELECT * INTO r FROM emp WHERE id = k; RETURN r.name || '/' || r.id; END $$")
    run("SELECT rec(2)", [("bob/2",)])
    run("CREATE PROCEDURE copy_emp(k int, INOUT new_id int) LANGUAGE plpgsql AS $$ DECLARE r emp%ROWTYPE; BEGIN "
        "SELECT * INTO STRICT r FROM emp WHERE id = k; r.id := r.id + 100; r.name := upper(r.name); "
        "INSERT INTO emp VALUES (r.*); new_id := r.id; END $$")
    run("CALL copy_emp(1, NULL)", [(101,)])
    run("SELECT * FROM emp WHERE id = 101", [(101, "ANN", decimal.Decimal("100.00"))])
    run("CREATE FUNCTION names() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r emp%ROWTYPE; acc text := ''; BEGIN "
        "FOR r IN SELECT * FROM emp ORDER BY id LOOP acc := acc || r.name || ','; END LOOP; RETURN acc; END $$")
    run("SELECT names()", [("ann,bob,ANN,",)])
    run("DO $$ DECLARE r record; BEGIN INSERT INTO emp VALUES (50, 'zed', 5) RETURNING * INTO r; "
        "IF r.name <> 'zed' THEN RAISE EXCEPTION 'bad %', r.name; END IF; "
        "UPDATE emp SET salary = salary + 1 WHERE id = 50 RETURNING * INTO r; "
        "IF r.salary <> 6 THEN RAISE EXCEPTION 'bad salary'; END IF; END $$")
    run("CREATE FUNCTION by_dyn(k int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r emp%ROWTYPE; BEGIN "
        "EXECUTE 'SELECT * FROM emp WHERE id = $1' INTO r USING k; RETURN r.name; END $$")
    run("SELECT by_dyn(2), by_dyn(9)", [("bob", None)])
    run("CREATE SCHEMA hr")
    run("CREATE TABLE hr.staff (id INTEGER PRIMARY KEY, nick VARCHAR(10))")
    run("INSERT INTO hr.staff VALUES (7, 'x')")
    run("CREATE FUNCTION nick(k int) RETURNS text LANGUAGE plpgsql AS $$ DECLARE n hr.staff.nick%TYPE; "
        "r hr.staff%ROWTYPE; BEGIN SELECT * INTO r FROM hr.staff WHERE id = k; n := r.nick || '!'; RETURN n; END $$")
    run("SELECT nick(7)", [("x!",)])
    run("CREATE FUNCTION too_long() RETURNS text LANGUAGE plpgsql AS $$ DECLARE n hr.staff.nick%TYPE; BEGIN "
        "n := repeat('y', 20); RETURN n; END $$")
    fails("SELECT too_long()", "22001")
    fails("CREATE FUNCTION nofield() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r emp%ROWTYPE; BEGIN "
          "RETURN r.nope; END $$", "42703", 'no field "nope"')
    fails("CREATE FUNCTION nocol() RETURNS text LANGUAGE plpgsql AS $$ DECLARE v emp.nope%TYPE; BEGIN "
          "RETURN v; END $$", "42703")
    # PL/pgSQL's EXECUTE drops a query's rows; SQL/PSM's dynamic statement is none.
    run("DO $$ BEGIN EXECUTE 'SELECT 1'; IF NOT FOUND THEN RAISE EXCEPTION 'no row?'; END IF; END $$")
    fails("BEGIN NOT ATOMIC EXECUTE IMMEDIATE 'SELECT 1'; END", "42601")
    # pg_proc names the language.
    run("CREATE FUNCTION plain_sql() RETURNS int LANGUAGE sql RETURN 1")
    run("SELECT p.proname, l.lanname FROM pg_proc p JOIN pg_language l ON l.oid = p.prolang "
        "WHERE p.proname IN ('count_of', 'plain_sql') ORDER BY 1", [("count_of", "plpgsql"), ("plain_sql", "sql")])

    # Set-returning functions: RETURNS TABLE and SETOF, RETURN NEXT, RETURN
    # QUERY [EXECUTE], read in FROM or, of one column, in a select list.
    run("CREATE TABLE staff (id int PRIMARY KEY, name text, dept int, salary int)")
    run("INSERT INTO staff VALUES (1, 'ann', 10, 100), (2, 'bob', 10, 200), (3, 'cy', 20, 300)")
    run("CREATE FUNCTION by_dept(d int) RETURNS TABLE (id int, name text) LANGUAGE plpgsql AS $$ BEGIN "
        "RETURN QUERY SELECT e.id, e.name FROM staff e WHERE e.dept = d ORDER BY e.id; END $$")
    run("SELECT * FROM by_dept(10)", [(1, "ann"), (2, "bob")])
    run("SELECT b.name FROM by_dept(20) AS b", [("cy",)])
    run("SELECT x.k, x.who FROM by_dept(10) AS x (k, who) WHERE x.k > 1", [(2, "bob")])
    run("CREATE FUNCTION even_ones(n int) RETURNS SETOF int LANGUAGE plpgsql AS $$ BEGIN FOR i IN 1..n LOOP "
        "IF i % 2 = 0 THEN RETURN NEXT i; END IF; END LOOP; RETURN; END $$")
    run("SELECT * FROM even_ones(7)", [(2,), (4,), (6,)])
    run("SELECT even_ones FROM even_ones(4)", [(2,), (4,)])
    run("SELECT even_ones(5)", [(2,), (4,)])
    run("SELECT x, even_ones(x) AS e FROM (VALUES (2), (4)) AS t (x) ORDER BY 1, 2", [(2, 2), (4, 2), (4, 4)])
    run("SELECT d.dept, e.even_ones FROM (SELECT DISTINCT dept FROM staff) AS d, LATERAL even_ones(d.dept / 5) AS e "
        "ORDER BY 1, 2", [(10, 2), (20, 2), (20, 4)])
    run("CREATE FUNCTION rich(m int) RETURNS SETOF staff LANGUAGE plpgsql AS $$ DECLARE r staff%ROWTYPE; BEGIN "
        "FOR r IN SELECT * FROM staff WHERE salary >= m ORDER BY id LOOP RETURN NEXT r; END LOOP; END $$")
    run("SELECT id, name FROM rich(200)", [(2, "bob"), (3, "cy")])
    run("CREATE FUNCTION rich2(m int) RETURNS SETOF staff LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN "
        "FOR r IN SELECT * FROM staff WHERE salary < m ORDER BY id LOOP RETURN NEXT r; END LOOP; END $$")
    run("SELECT id FROM rich2(200)", [(1,)])
    run("CREATE FUNCTION pair_rows(n int) RETURNS TABLE (a int, b text) LANGUAGE plpgsql AS $$ BEGIN "
        "FOR i IN 1..n LOOP a := i; b := 'x' || i; RETURN NEXT; END LOOP; END $$")
    run("SELECT * FROM pair_rows(3)", [(1, "x1"), (2, "x2"), (3, "x3")])
    run("CREATE FUNCTION named_or_none(d int) RETURNS TABLE (n text) LANGUAGE plpgsql AS $$ BEGIN "
        "RETURN QUERY SELECT name FROM staff WHERE dept = d ORDER BY name; IF NOT FOUND THEN RETURN NEXT 'none'; "
        "END IF; END $$")
    run("SELECT * FROM named_or_none(10)", [("ann",), ("bob",)])
    run("SELECT * FROM named_or_none(99)", [("none",)])
    run("CREATE FUNCTION dyn(col text, m int) RETURNS TABLE (id int, v text) LANGUAGE plpgsql AS $$ BEGIN "
        "RETURN QUERY EXECUTE format('SELECT id, %I FROM staff WHERE salary >= $1 ORDER BY id', col) USING m; END $$")
    run("SELECT * FROM dyn('name', 200)", [(2, "bob"), (3, "cy")])
    run("CREATE FUNCTION squares(n int) RETURNS SETOF int AS $$ SELECT x * x FROM generate_series(1, n) AS g (x) $$ "
        "LANGUAGE sql")
    run("SELECT squares(3)", [(1,), (4,), (9,)])
    fails("SELECT pair_rows(2)", "42804", "several columns")
    fails("CREATE FUNCTION notset() RETURNS SETOF int LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$", "42804",
          "RETURN NEXT or RETURN QUERY")
    fails("CREATE FUNCTION notset() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN QUERY SELECT 1; END $$",
          "42804", "non-SETOF")
    run("CREATE FUNCTION wide() RETURNS TABLE (a int) LANGUAGE plpgsql AS $$ BEGIN RETURN QUERY EXECUTE "
        "'SELECT 1, 2'; END $$")
    fails("SELECT * FROM wide()", "42601", "one column per column")

    # What is refused, and syntax errors.
    fails("DO $$ BEGIN SELECT 1; END $$", "42601", "no destination")
    fails("DO $$ DECLARE r nosuch%ROWTYPE; BEGIN NULL; END $$", "42P01", "%ROWTYPE")
    fails("DO $$ DECLARE r record; BEGIN SELECT 1 AS a INTO r; r.a := 2; END $$", "0A000", "field of a record")
    fails("DO $$ BEGIN RETURN NEXT 1; END $$", "42804", "RETURN NEXT")
    fails("DO $$ BEGIN x := ; END $$", "42601", "syntax error")
    fails("DO $$ BEGIN IF true THEN NULL; END $$", "42601", "end of input")
    fails("DO $$ BEGIN EXIT; END $$", "42601", "outside a loop")
    fails("DO $$ BEGIN RAISE no_such_condition; END $$", "42704")
    fails("DO LANGUAGE plperl $$ 1 $$", "0A000")
    db.close()
    holder[0] = dsadb.connect()
    triggers(run, fails)
    holder[0].close()
    holder[0] = dsadb.connect()
    changing_functions(run, fails)
    merge_variables(run, fails)
    holder[0].close()
    holder[0] = dsadb.connect()
    records(run, fails)
    holder[0].close()
    holder[0] = dsadb.connect()
    assignments(run, fails)
    holder[0].close()
    work = tempfile.mkdtemp(prefix="dsadb-plpgsql-")
    try:
        stored(dsadb, os.path.join(work, "db"), holder, run)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("plpgsql: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
