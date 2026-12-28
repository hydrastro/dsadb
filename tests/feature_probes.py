"""Behavior samples for top-level YES entries in information_schema.sql_features.

Each case starts with a fresh connection, the three-row t fixture and f41.
Setup steps are SQL strings. A checked step pairs SQL with exact rows, or
with a SQLSTATE for an expected error. These are regression examples.
"""

CASES = {}


def sample(fid, *steps):
    if fid in CASES or not steps or not isinstance(steps[-1], tuple):
        raise ValueError(f"duplicate or unchecked sample {fid}")
    CASES[fid] = steps


def one(sql, *row):
    return sql, [row]


def keys(sql, *values):
    return sql, [(x,) for x in values]


USER = "CREATE USER ann"
AS_USER = "SET SESSION AUTHORIZATION 'ann'"
COUNT = "SELECT COUNT(*) FROM t"
ADD = "INSERT INTO t VALUES (4,8,'w')"
VIEW = "CREATE VIEW v AS SELECT k FROM t"
CUR = "CURSOR FOR SELECT k FROM t ORDER BY k"
PK = "CREATE TABLE u(x INT PRIMARY KEY)"
MERGE = "MERGE INTO t USING (VALUES (3,1),(4,2)) AS v(k,a) ON t.k=v.k "
PROC = "CREATE PROCEDURE p(IN x INT, OUT y INT) BEGIN SET y=x+1; END"
TRIGGER = "CREATE TRIGGER tr AFTER INSERT ON t FOR EACH ROW INSERT INTO u VALUES (new.k)"
REC = "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM r WHERE n<3) SELECT n FROM r"
SEQ = "CREATE SEQUENCE seq START WITH 8"
IDENT = "CREATE TABLE u (x INT GENERATED ALWAYS AS IDENTITY, y INT)"
IROW = "INSERT INTO u(y) VALUES (9)"

sample("B021", one("SELECT 17", 17))
sample("E011", one("SELECT CAST(7 AS SMALLINT) * 2, CAST(4.5 AS DECIMAL(5,1)) + 1", 14, 5.5))
sample("E021", one("SELECT SUBSTRING('abcd' FROM 2 FOR 2) || '!', CHAR_LENGTH('xy')", "bc!", 2))
sample("E031", one('SELECT "Q"."x y" FROM (SELECT 2 AS "x y") AS "Q"', 2))
sample("E051", keys("SELECT DISTINCT a FROM t WHERE k>1", 5))
sample("E061", keys("SELECT k FROM t WHERE a BETWEEN 1 AND 9 AND s LIKE 'y%' AND k IN (2,3) AND a IS NOT NULL", 2))
sample("E071", keys("SELECT k FROM t UNION SELECT 2 ORDER BY 1", 1, 2, 3))
sample("E081", USER, "GRANT SELECT ON t TO ann", AS_USER, one(COUNT, 3), ("DELETE FROM t", "42501"))
sample("E091", one("SELECT COUNT(a), SUM(a), MIN(k), MAX(k) FROM t", 2, 10, 1, 3))
sample("E101", ADD, "UPDATE t SET a=7 WHERE k=4", "DELETE FROM t WHERE k<4", one("TABLE t", 4, 7, "w"))
sample("E111", one("SELECT s FROM t WHERE k=2", "y"))
sample("E121", "DECLARE c "+CUR, "OPEN c", one("FETCH NEXT FROM c", 1), one("FETCH NEXT FROM c", 2))
sample("E131", one("SELECT a,COALESCE(a,7) FROM t WHERE k=1", None, 7))
sample("E141", ("INSERT INTO t VALUES (1,1,'x')", "23505"))
sample("E151", "BEGIN", ADD, one(COUNT, 4), "ROLLBACK", one(COUNT, 3))
sample("E152", "BEGIN", "SET TRANSACTION READ ONLY", (ADD, "25006"))
sample("E153", "UPDATE t SET a=(SELECT MAX(k) FROM t) WHERE k=1", one("SELECT a FROM t WHERE k=1", 3),
       "CREATE VIEW w AS SELECT k, a FROM t WHERE k < (SELECT MAX(k) FROM t) WITH CHECK OPTION",
       "UPDATE w SET a = 7", keys("SELECT a FROM t ORDER BY k", 7, 7, 5), ("UPDATE w SET k = 9", "44000"))
sample("E161", one("SELECT 2 -- ignored\n +3", 5))
sample("E171", ("SELECT 1/0", "22012"), ("SELECT 2147483647+1", "22003"))
sample("F031", VIEW, one("SELECT SUM(k) FROM v", 6), "DROP VIEW v", ("TABLE v", "42P01"))
sample("F032", VIEW, ("DROP TABLE t RESTRICT", "2BP01"), "DROP TABLE t CASCADE", ("TABLE v", "42P01"))
sample("F033", "ALTER TABLE t DROP COLUMN s", one("SELECT * FROM t WHERE k=1", 1, None))
sample("F034", USER, "GRANT SELECT ON t TO ann WITH GRANT OPTION", "REVOKE SELECT ON t FROM ann CASCADE",
       AS_USER, (COUNT, "42501"))
sample("F041", ("SELECT x.k,y.k FROM t x LEFT JOIN t y ON x.a=y.k ORDER BY x.k", [(1,None),(2,None),(3,None)]))
sample("F051", one("SELECT DATE '2024-02-29', TIME '01:02:03'", "2024-02-29", "01:02:03"))
sample("F052", one("SELECT CAST(DATE '2024-02-28' + INTERVAL '1' DAY AS DATE)", "2024-02-29"))
sample("F053", one("SELECT (DATE '2024-01-01',DATE '2024-01-04') OVERLAPS "
                  "(DATE '2024-01-03',DATE '2024-01-05')", True))
sample("F081", "CREATE VIEW v AS SELECT k FROM t EXCEPT SELECT 2", keys("TABLE v ORDER BY k", 1, 3))
sample("F131", one("SELECT a,COUNT(*) FROM t GROUP BY a HAVING COUNT(*)>1", 5, 2))
sample("F171", "CREATE SCHEMA x", "CREATE SCHEMA y", "CREATE TABLE x.u(a INT)", "CREATE TABLE y.u(a INT)",
       "INSERT INTO x.u VALUES(2)", one("SELECT (SELECT COUNT(*) FROM x.u),(SELECT COUNT(*) FROM y.u)", 1, 0))
sample("F191", "CREATE TABLE u(x INT REFERENCES t(k) ON DELETE CASCADE)", "INSERT INTO u VALUES (1)",
       "DELETE FROM t WHERE k=1", one("SELECT COUNT(*) FROM u", 0))
sample("F200", "TRUNCATE TABLE t", one(COUNT, 0))
sample("F201", one("SELECT CAST('42' AS INTEGER)+1", 43))
sample("F202", IDENT, IROW, "TRUNCATE TABLE u RESTART IDENTITY", IROW, one("SELECT x FROM u", 1))
sample("F221", "CREATE TABLE u(x INT DEFAULT 9)", "INSERT INTO u VALUES(DEFAULT)", one("TABLE u", 9))
sample("F222", "CREATE TABLE u(x INT DEFAULT 7)", "INSERT INTO u DEFAULT VALUES", one("TABLE u", 7))
sample("F251", "CREATE DOMAIN pos AS INT CHECK (VALUE>0)", "CREATE TABLE u(x pos)",
       ("INSERT INTO u VALUES(-1)", "23514"))
sample("F261", one("SELECT CASE WHEN a IS NULL THEN s ELSE 'f' END FROM t WHERE k=1", "x"))
sample("F262", one("SELECT CASE 3 WHEN 1,2,3 THEN 7 ELSE 0 END", 7))
sample("F271", one("SELECT 'ab'\n'cd'", "abcd"))
sample("F281", one("SELECT 'a_b' LIKE 'a!_b' ESCAPE '!'", True))
sample("F291", one("SELECT UNIQUE (SELECT a FROM t), UNIQUE (SELECT k FROM t)", False, True))
sample("F292", "CREATE TABLE u(x INT UNIQUE NULLS NOT DISTINCT)", "INSERT INTO u VALUES(NULL)",
       ("INSERT INTO u VALUES(NULL)", "23505"))
sample("F301", keys("SELECT 1 AS x,2 AS y UNION CORRESPONDING SELECT 3 AS x ORDER BY 1", 1, 3))
sample("F302", keys("SELECT k FROM t INTERSECT SELECT 2", 2))
sample("F304", keys("SELECT a FROM t WHERE a IS NOT NULL EXCEPT ALL SELECT 5", 5))
sample("F311", "CREATE SCHEMA shop", "CREATE TABLE shop.u(x INT)", "INSERT INTO shop.u VALUES(9)",
       one("TABLE shop.u", 9))
sample("F312", MERGE+"WHEN NOT MATCHED THEN INSERT VALUES(v.k,v.a,'w')", one("SELECT a FROM t WHERE k=4", 2))
sample("F313", MERGE+"WHEN MATCHED AND v.a=1 THEN UPDATE SET a=9 WHEN NOT MATCHED THEN INSERT VALUES(v.k,2,'w')",
       keys("SELECT a FROM t WHERE k>=3 ORDER BY k", 9, 2))
sample("F314", MERGE+"WHEN MATCHED THEN DELETE", keys("SELECT k FROM t ORDER BY k", 1, 2))
sample("F321", USER, AS_USER, one("SELECT CURRENT_USER", "ann"))
sample("F381", "ALTER TABLE t ADD COLUMN extra INT DEFAULT 8", one("SELECT SUM(extra) FROM t", 24))
sample("F382", "ALTER TABLE t ALTER COLUMN a SET DATA TYPE BIGINT", "UPDATE t SET a=2147483648 WHERE k=2",
       one("SELECT a FROM t WHERE k=2", 2147483648))
sample("F383", "ALTER TABLE t ALTER COLUMN s SET NOT NULL", ("UPDATE t SET s=NULL WHERE k=2","23502"))
sample("F391", one('SELECT "'+'x'*63+'" FROM (SELECT 7 AS "'+'x'*63+'") AS u', 7),
       ('SELECT 1 AS "'+'x'*64+'"', "54000"))
sample("F392", one(r'''SELECT U&"n\0061me" FROM (SELECT 7 AS name) AS u''', 7))
sample("F393", one(r"SELECT U&'caf\00E9'", "café"))
sample("F401", one("SELECT COUNT(*) FROM t NATURAL JOIN t AS u CROSS JOIN (VALUES(1),(2)) AS z(x)", 4))
sample("F411", one("SELECT EXTRACT(TIMEZONE_HOUR FROM TIME '01:00:00+02:00')", 2))
sample("F421", one("SELECT N'café'", "café"))
sample("F431", "DECLARE c SCROLL "+CUR, "OPEN c", one("FETCH LAST FROM c", 3), one("FETCH PRIOR FROM c", 2))
sample("F441", one("SELECT SUM(k) FILTER (WHERE a=5) FROM t", 5))
sample("F442", one("SELECT SUM(k+a) FROM t", 15))
sample("F471", one("SELECT 1+(SELECT MAX(k) FROM t)", 4))
sample("F481", one("SELECT (1+NULL) IS NULL", True))
sample("F491", "ALTER TABLE t ADD CONSTRAINT positive CHECK (k>0)", "ALTER TABLE t DROP CONSTRAINT positive",
       "INSERT INTO t VALUES(-1,0,'a')", one("SELECT MIN(k) FROM t", -1))
sample("F531", "CREATE TEMPORARY TABLE u(x INT)", "INSERT INTO u VALUES(7)", one("TABLE u", 7))
sample("F555", one("SELECT CAST(TIME '01:02:03.5' AS TIME(3)), TIMESTAMP '2020-01-01 00:00:00.123456'",
                   "01:02:03.5", "2020-01-01 00:00:00.123456"))
sample("F561", one("SELECT CASE WHEN 1<2 THEN 3 ELSE 0 END + 4", 7))
sample("F571", one("SELECT (1=NULL) IS UNKNOWN, (2=1) IS FALSE", True, True))
sample("F591", one("SELECT MAX(u.n) FROM (SELECT k+1 AS n FROM t) AS u", 4))
sample("F641", ("VALUES (1,2),(3,4)", [(1,2),(3,4)]))
sample("F651", one("SELECT COUNT(*) FROM dsadb.public.t", 3))
sample("F661", one("TABLE t ORDER BY k FETCH FIRST ROW ONLY", 1, None, "x"))
sample("F671", "CREATE TABLE u(x INT CHECK(x IN (SELECT k FROM t)))", ("INSERT INTO u VALUES(5)","23514"))
sample("F690", one("SELECT 'ABC' COLLATE NOCASE = 'abc'", True))
sample("F701", "CREATE TABLE u(x INT REFERENCES t(k) ON UPDATE CASCADE)", "INSERT INTO u VALUES(1)",
       "UPDATE t SET k=9 WHERE k=1", one("TABLE u", 9))
sample("F711", "CREATE DOMAIN pos AS INT", "ALTER DOMAIN pos ADD CONSTRAINT p CHECK (VALUE>0)",
       "CREATE TABLE u(x pos)", ("INSERT INTO u VALUES(-1)", "23514"))
sample("F721", "CREATE TABLE u(x INT REFERENCES t(k) DEFERRABLE INITIALLY DEFERRED)", "BEGIN",
       "INSERT INTO u VALUES(4)", ADD, "COMMIT", one("TABLE u", 4))
sample("F741", "CREATE TABLE p(x INT,y INT, PRIMARY KEY(x,y))",
       "CREATE TABLE u(x INT,y INT, FOREIGN KEY(x,y) REFERENCES p(x,y) MATCH FULL)",
       ("INSERT INTO u VALUES(1,NULL)", "23503"))
sample("F751", "CREATE VIEW v AS SELECT * FROM t WHERE k>0 WITH CHECK OPTION",
       ("INSERT INTO v VALUES(-1,0,'x')","44000"))
sample("F761", "SET SCHEMA 'public'", one("SELECT CURRENT_SCHEMA", "public"))
sample("F791", "DECLARE c INSENSITIVE "+CUR, "OPEN c", "DELETE FROM t WHERE k=1", one("FETCH NEXT FROM c", 1))
sample("F850", keys("SELECT k FROM t ORDER BY k DESC", 3, 2, 1))
sample("F851", one("SELECT (SELECT k FROM t ORDER BY k DESC FETCH FIRST ROW ONLY)", 3))
sample("F855", keys("(SELECT k FROM t ORDER BY k DESC) FETCH FIRST 2 ROWS ONLY", 3, 2))
sample("F856", keys("(SELECT k FROM t ORDER BY k FETCH FIRST 2 ROWS ONLY) ORDER BY k DESC", 2, 1))
sample("F857", keys("SELECT k FROM t ORDER BY k FETCH FIRST 2 ROWS ONLY", 1, 2))
sample("F858", one("SELECT COUNT(*) FROM (SELECT k FROM t FETCH FIRST 2 ROWS ONLY) AS u", 2))
sample("F861", keys("SELECT k FROM t ORDER BY k OFFSET 2 ROWS", 3))
sample("F862", one("SELECT MAX(k) FROM (SELECT k FROM t ORDER BY k DESC OFFSET 1 ROW) AS u", 2))
sample("F863", keys("(SELECT k FROM t ORDER BY k OFFSET 1 ROW) ORDER BY k DESC", 3, 2))
sample("F866", keys("SELECT k FROM t ORDER BY k FETCH FIRST 50 PERCENT ROWS ONLY", 1, 2))
sample("F867", keys("SELECT a FROM t WHERE a=5 ORDER BY a FETCH FIRST 1 ROW WITH TIES", 5, 5))
sample("P001", "CREATE MODULE m FUNCTION f() RETURNS INTEGER RETURN 9; END MODULE", one("SELECT f()", 9))
sample("P002", "CREATE FUNCTION f(x INT) RETURNS INT BEGIN DECLARE n INT DEFAULT 0; "
       "WHILE n<x DO SET n=n+1; END WHILE; RETURN n; END", one("SELECT f(5)", 5))
sample("P003", one("SELECT COUNT(*) FROM information_schema.columns WHERE table_name='t'", 3))
sample("P005", "CREATE PROCEDURE p(OUT r INT) BEGIN b: BEGIN DECLARE x INT DEFAULT 4; "
       "SET r=b.x; END b; END", one("CALL p(NULL)", 4))
sample("R010", one("SELECT n FROM t MATCH_RECOGNIZE (ORDER BY k MEASURES COUNT(*) AS n "
                  "PATTERN (x+) DEFINE x AS TRUE) AS mr", 3))
sample("S091", one("SELECT ARRAY[1,2][2], CARDINALITY(ARRAY[1,2])", 2, 2))
sample("S095", one("SELECT ARRAY(SELECT k FROM t ORDER BY k DESC)", [3,2,1]))
sample("S096", "CREATE TABLE u(x INT ARRAY[2])", "INSERT INTO u VALUES(ARRAY[1,2])", one("TABLE u", [1,2]),
       ("INSERT INTO u VALUES(ARRAY[1,2,3])", "2202F"))
sample("S097", "CREATE TABLE u(x INT ARRAY)", "INSERT INTO u VALUES(ARRAY[1,2])",
       "UPDATE u SET x[2]=9", one("TABLE u", [1,9]))
sample("S098", one("SELECT ARRAY_AGG(k ORDER BY k DESC) FROM t", [3,2,1]))
sample("S271", one("SELECT CARDINALITY(MULTISET[1,1,2])", 3))
sample("S275", one("SELECT CARDINALITY(MULTISET[1,1,2] MULTISET EXCEPT ALL MULTISET[1])", 2))
sample("S301", ("SELECT * FROM UNNEST(ARRAY[7,9]) WITH ORDINALITY AS u(x,n) ORDER BY n", [(7,1),(9,2)]))
sample("S403", "CREATE TABLE u(x INT ARRAY[4])", "INSERT INTO u VALUES(ARRAY[1])",
       one("SELECT ARRAY_MAX_CARDINALITY(x) FROM u", 4),
       one("SELECT ARRAY_MAX_CARDINALITY(CAST(ARRAY[1] AS INT ARRAY[3]))", 3))
sample("S404", one("SELECT TRIM_ARRAY(ARRAY[3,4,5],1)", [3,4]))
sample("T031", one("SELECT TRUE AND FALSE, NOT FALSE", False, True))
sample("T071", one("SELECT CAST(2147483647 AS BIGINT)+1", 2147483648))
sample("T121", keys("WITH q AS (SELECT k FROM t) SELECT k FROM q ORDER BY k", 1, 2, 3))
sample("T122", one("SELECT (WITH q AS (SELECT k FROM t) SELECT MAX(k) FROM q)", 3))
sample("T131", keys(REC+" ORDER BY n", 1, 2, 3))
sample("T132", one("SELECT SUM(n) FROM ("+REC+") q", 6))
sample("T141", one("SELECT 'abc' SIMILAR TO 'a(b|c)c'", True))
sample("T151", one("SELECT 1 IS DISTINCT FROM NULL", True))
sample("T152", one("SELECT NULL IS NOT DISTINCT FROM NULL", True))
sample("T171", "CREATE TABLE u(LIKE t)", "INSERT INTO u SELECT * FROM t", one("SELECT SUM(k) FROM u", 6))
sample("T172", "CREATE TABLE u AS SELECT k FROM t WITH DATA", one("SELECT SUM(k) FROM u", 6))
sample("T174", IDENT, IROW, IROW, keys("SELECT x FROM u ORDER BY x", 1, 2), ("INSERT INTO u VALUES (5, 1)", "428C9"))
sample("T175", "CREATE TABLE u(x INT, y INT GENERATED ALWAYS AS (x+2))", "INSERT INTO u(x) VALUES(3)",
       one("TABLE u", 3, 5))
sample("T176", SEQ, one("VALUES (NEXT VALUE FOR seq)", 8), one("VALUES (NEXT VALUE FOR seq)", 9))
sample("T177", SEQ, one("VALUES (NEXT VALUE FOR seq)", 8), "ALTER SEQUENCE seq RESTART",
       one("VALUES (NEXT VALUE FOR seq)", 8))
sample("T178", IDENT, IROW, "DELETE FROM u", "ALTER TABLE u ALTER COLUMN x RESTART", IROW,
       one("SELECT x FROM u", 1))
sample("T180", "CREATE TABLE v(id INT PRIMARY KEY, a INT, s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, "
       "e TIMESTAMP(6) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME(s,e)) WITH SYSTEM VERSIONING",
       "INSERT INTO v(id,a) VALUES(1,2)", "UPDATE v SET a=3",
       keys("SELECT a FROM v FOR SYSTEM_TIME ALL ORDER BY a", 2, 3))
sample("T181", "CREATE TABLE u(x INT,d DATE,e DATE, PERIOD FOR p(d,e))",
       "INSERT INTO u VALUES(1,DATE '2024-01-01',DATE '2024-02-01')",
       "DELETE FROM u FOR PORTION OF p FROM DATE '2024-01-05' TO DATE '2024-01-09'",
       keys("SELECT d FROM u ORDER BY d", "2024-01-01", "2024-01-09"))
sample("T200", PK, TRIGGER, "DROP TRIGGER tr", ADD, one("SELECT COUNT(*) FROM u", 0))
sample("T211", PK, TRIGGER, ADD, one("TABLE u", 4))
sample("T212", PK, "CREATE TRIGGER tr AFTER INSERT ON t REFERENCING NEW TABLE AS nt "
       "FOR EACH STATEMENT INSERT INTO u SELECT k FROM nt", "INSERT INTO t VALUES (4,1,'r'),(5,2,'q')",
       keys("SELECT x FROM u ORDER BY x", 4, 5))
sample("T213", PK, VIEW, "CREATE TRIGGER tr INSTEAD OF INSERT ON v FOR EACH ROW INSERT INTO u VALUES(new.k)",
       "INSERT INTO v VALUES(7)", one("TABLE u", 7), one(COUNT, 3))
sample("T217", USER, "GRANT TRIGGER ON t TO ann", AS_USER,
       one("SELECT has_table_privilege('ann','t','TRIGGER')", True))
sample("T218", PK, TRIGGER, "CREATE TRIGGER other AFTER INSERT ON t FOR EACH ROW "
       "INSERT INTO u SELECT MAX(x)+1 FROM u", ADD, keys("SELECT x FROM u ORDER BY x", 4, 5))
sample("T241", "START TRANSACTION", ADD, "COMMIT", one(COUNT, 4))
sample("T261", "BEGIN", ADD, "COMMIT AND CHAIN", "DELETE FROM t", "ROLLBACK", one(COUNT, 4))
sample("T271", "BEGIN", "SAVEPOINT s1", ADD, "ROLLBACK TO s1", one(COUNT, 3))
sample("T272", "BEGIN", "SAVEPOINT s1", ADD, "SAVEPOINT s2", "DELETE FROM t", "RELEASE SAVEPOINT s2",
       "ROLLBACK TO s1", one(COUNT, 3))
sample("T281", USER, "GRANT SELECT(k) ON t TO ann", AS_USER, one("SELECT MAX(k) FROM t", 3),
       ("SELECT a FROM t", "42501"))
sample("T312", one("SELECT OVERLAY('abcdef' PLACING 'X' FROM 2 FOR 3)", "aXef"))
sample("T321", PROC, one("CALL p(3,NULL)", 4))
sample("T325", "CREATE FUNCTION f(x INT) RETURNS INT RETURN f.x+1", one("SELECT f(4)", 5))
sample("T326", "CREATE FUNCTION f(n INT) RETURNS TABLE (k INT) RETURN TABLE(SELECT k FROM t WHERE k<n)",
       keys("SELECT k FROM f(3) ORDER BY k", 1, 2))
sample("T331", USER, "CREATE ROLE rr", "GRANT rr TO ann", AS_USER, "SET ROLE rr", one("SELECT CURRENT_ROLE", "rr"))
sample("T332", USER, "CREATE ROLE rr", "CREATE ROLE ss", "GRANT SELECT ON t TO rr", "GRANT rr TO ss",
       "GRANT ss TO ann", AS_USER, "SET ROLE ss", one(COUNT, 3))
sample("T341", "CREATE FUNCTION f41(x VARCHAR(5)) RETURNS INT RETURN 8",
       one("SELECT f41(4), f41(CAST('a' AS VARCHAR(5)))", 4, 8))
sample("T351", one("SELECT 4 /* + 4 */ + 5", 9))
sample("T431", keys("SELECT COUNT(*) FROM t GROUP BY ROLLUP(a) ORDER BY 1", 1, 2, 3))
sample("T432", keys("SELECT COUNT(*) FROM t GROUP BY GROUPING SETS ((a),()), GROUPING SETS (()) ORDER BY 1",
                    1, 2, 3))
sample("T433", keys("SELECT GROUPING(k,a) FROM t GROUP BY GROUPING SETS ((k,a),()) ORDER BY 1", 0, 0, 0, 3))
sample("T434", keys("SELECT COUNT(*) FROM t GROUP BY DISTINCT GROUPING SETS ((a),(a)) ORDER BY 1", 1, 2))
sample("T441", one("SELECT ABS(-4), MOD(10,4)", 4, 2))
sample("T461", one("SELECT 2 BETWEEN SYMMETRIC 3 AND 1", True))
sample("T471", "CREATE PROCEDURE p() DYNAMIC RESULT SETS 1 BEGIN DECLARE c CURSOR WITH RETURN FOR "
       "SELECT k FROM t ORDER BY k; OPEN c; END", keys("CALL p()", 1, 2, 3))
sample("T491", keys("SELECT n FROM t, LATERAL (SELECT t.k+1 AS n) AS u ORDER BY n", 2, 3, 4))
sample("T495", one("SELECT k FROM FINAL TABLE ("+ADD+")", 4))
sample("T501", one("SELECT EXISTS (VALUES(1)), EXISTS (SELECT k FROM t WHERE k>9)", True, False))
sample("T521", PROC, one("CALL p(y => NULL,x => 4)", 5))
sample("T522", "CREATE PROCEDURE q(OUT y INT, IN x INT, IN d INT DEFAULT 10) BEGIN SET y=x+d; END",
       one("CALL q(NULL, 4)", 14), one("CALL q(NULL, d => 1, x => 2)", 3))
sample("T523", "CREATE PROCEDURE r(INOUT z INT DEFAULT 5) BEGIN SET z=z*2; END", one("CALL r()", 10),
       one("CALL r(1)", 2))
sample("T524", "CREATE FUNCTION g(x INT, y INT) RETURNS INT RETURN x-y", one("SELECT g(y => 1, x => 5)", 4))
sample("T525", "CREATE FUNCTION h(x INT, y INT DEFAULT 2) RETURNS INT RETURN x*y", one("SELECT h(4), h(4, 3)", 8, 12))
sample("T551", "CREATE TABLE u(n INT DEFAULT 6)", "INSERT INTO u(n) VALUES(DEFAULT)", one("TABLE u", 6))
sample("T581", one("SELECT SUBSTRING_REGEX('[0-9]+' IN 'ab12c')", "12"))
sample("T591", "CREATE TABLE u(n INT UNIQUE)", "INSERT INTO u VALUES(NULL),(NULL)", one("SELECT COUNT(*) FROM u", 2))
sample("T611", keys("SELECT ROW_NUMBER() OVER(ORDER BY k) FROM t ORDER BY k", 1, 2, 3))
sample("T612", keys("SELECT SUM(k) OVER(ORDER BY k ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t ORDER BY k",
                    1, 3, 5))
sample("T613", keys("SELECT k FROM t TABLESAMPLE BERNOULLI(100) REPEATABLE(7) ORDER BY k", 1, 2, 3),
       keys("SELECT k FROM t TABLESAMPLE BERNOULLI(0) REPEATABLE(7)"))
sample("T614", keys("SELECT NTILE(2) OVER(ORDER BY k) FROM t ORDER BY k", 1, 1, 2))
sample("T615", keys("SELECT LAG(k) OVER(ORDER BY k) FROM t ORDER BY k", None, 1, 2))
sample("T616", keys("SELECT LEAD(a) IGNORE NULLS OVER(ORDER BY k) FROM t ORDER BY k", 5, 5, None))
sample("T617", keys("SELECT FIRST_VALUE(k) OVER(ORDER BY k) FROM t ORDER BY k", 1, 1, 1))
sample("T618", keys("SELECT NTH_VALUE(k,2) OVER(ORDER BY k) FROM t ORDER BY k", None, 2, 2))
sample("T620", keys("SELECT SUM(k) OVER(ORDER BY k GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW) "
                    "FROM t ORDER BY k", 1, 3, 5))
sample("T621", one("SELECT POWER(2,3), SQRT(9)", 8, 3))
sample("T622", one("SELECT SIN(0), COS(0)", 0, 1))
sample("T623", one("SELECT LOG(2,8)", 3), one("SELECT LOG(10,1000)", 3))
sample("T624", one("SELECT LOG10(100)", 2))
sample("T625", one("SELECT LISTAGG(s,',') WITHIN GROUP (ORDER BY k) FROM t", "x,y,z"))
sample("T631", one("SELECT k FROM t WHERE k IN (2)", 2))
sample("T641", "UPDATE t SET (a,s)=(1,'w') WHERE k=1", one("SELECT a,s FROM t WHERE k=1", 1, "w"))
sample("T651", "CREATE PROCEDURE p() BEGIN CREATE TABLE u(n INT); INSERT INTO u VALUES(7); END",
       "CALL p()", one("TABLE u", 7))
sample("T652", "CREATE PROCEDURE p(IN q VARCHAR(80)) BEGIN EXECUTE IMMEDIATE q; END",
       "CALL p('DELETE FROM t WHERE k=1')", one(COUNT, 2))
sample("T655", "CREATE FUNCTION f(n INT) RETURNS INT BEGIN IF n=0 THEN RETURN 1; END IF; RETURN g(n-1); END",
       "CREATE FUNCTION g(n INT) RETURNS INT BEGIN IF n=0 THEN RETURN 2; END IF; RETURN f(n-1); END",
       one("SELECT f(2), g(2)", 1, 2))
sample("T661", one("SELECT 0xFF, 0o17, 0b101", 255, 15, 5))
sample("T662", one("SELECT 1_000_000", 1000000))
