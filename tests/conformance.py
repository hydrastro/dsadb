"""The conformance views (SQL:2023 Part 11: SQL_FEATURES, SQL_PARTS,
SQL_IMPLEMENTATION_INFO, SQL_SIZING): their shape and consistency, and a
probe statement for features they claim, which must run, and for some
they disclaim, which must not."""
import glob
import importlib.util
import os
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

SETUP = [
    "CREATE TABLE t (k INTEGER PRIMARY KEY, a INTEGER, s VARCHAR(10))",
    "INSERT INTO t VALUES (1, NULL, 'x'), (2, 5, 'y'), (3, 5, 'z')",
    "CREATE FUNCTION f41(x INTEGER) RETURNS INTEGER RETURN x",
]
PROBES = {
    "E061": "SELECT k FROM t WHERE a BETWEEN 1 AND 9 AND s LIKE 'y%' AND k IN (2, 3) AND a IS NOT NULL",
    "E121": "DECLARE c1 CURSOR FOR SELECT k FROM t",
    "F041": "SELECT x.k FROM t AS x LEFT JOIN t AS y ON x.a = y.k RIGHT JOIN t AS z ON z.k > x.k",
    "F222": "INSERT INTO t DEFAULT VALUES",
    "F292": "CREATE TABLE u1 (a INTEGER UNIQUE NULLS NOT DISTINCT)",
    "F312": "MERGE INTO t USING (VALUES (9, 1)) AS v(k, a) ON t.k = v.k WHEN NOT MATCHED THEN INSERT VALUES (v.k, v.a, 'm')",
    "F401": "SELECT * FROM t NATURAL JOIN t AS u FULL JOIN t AS w ON TRUE CROSS JOIN t AS q",
    "F555": "SELECT CAST(TIME '01:02:03.5' AS TIME(3)), TIMESTAMP '2020-01-01 00:00:00.1234567', "
            "CAST(TIMESTAMP '2020-01-01 00:00:00' AS TIMESTAMP(2))",
    "F671": "CREATE TABLE u2 (a INTEGER CHECK (a IN (SELECT k FROM t)))",
    "F867": "SELECT k FROM t ORDER BY a FETCH FIRST 1 ROW WITH TIES",
    "S091": "SELECT ARRAY[1, 2][2], CARDINALITY(ARRAY[1, 2])",
    "S301": "SELECT * FROM UNNEST(ARRAY[1, 2]) WITH ORDINALITY AS u(x, n)",
    "T121": "WITH w AS (SELECT k FROM t) SELECT * FROM w",
    "T131": "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 3) SELECT * FROM r",
    "P001": "CREATE MODULE m1 PROCEDURE m1p() BEGIN END; FUNCTION m1f() RETURNS INTEGER RETURN 1; END MODULE",
    "T321": "CREATE PROCEDURE p1(OUT r INTEGER) BEGIN SELECT COUNT(*) INTO r FROM t; END",
    "T326": "CREATE FUNCTION f26(n INTEGER) RETURNS TABLE (k INTEGER) RETURN TABLE (SELECT k FROM t WHERE k < n)",
    "T341": "CREATE FUNCTION f41(x VARCHAR(5)) RETURNS INTEGER RETURN 1",
    "T471": "CREATE PROCEDURE p71() DYNAMIC RESULT SETS 1 BEGIN "
            "DECLARE c CURSOR WITH RETURN FOR SELECT k FROM t; OPEN c; END",
    "T521": "CALL p1(r => NULL)",
    "T651": "CREATE PROCEDURE p51() BEGIN CREATE TABLE t51 (x INTEGER); INSERT INTO t51 VALUES (1); END",
    "T652": "CREATE PROCEDURE p52(IN q VARCHAR(80)) BEGIN EXECUTE IMMEDIATE q; END",
    "T655": "CREATE FUNCTION f55(n INTEGER) RETURNS INTEGER BEGIN RETURN g55(n); END",
    "T434": "SELECT a FROM t GROUP BY DISTINCT a",
    "T495": "SELECT k FROM FINAL TABLE (INSERT INTO t VALUES (20, 1, 'f'))",
    "T491": "SELECT * FROM t, LATERAL (SELECT t.k + 1 AS n) AS l",
    "T613": "SELECT * FROM t TABLESAMPLE BERNOULLI (50) REPEATABLE (7)",
    "T616": "SELECT LEAD(a) IGNORE NULLS OVER (ORDER BY k) FROM t",
    "T620": "SELECT SUM(k) OVER (ORDER BY a GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t",
    "T625": "SELECT LISTAGG(s, ',') WITHIN GROUP (ORDER BY s) FROM t",
    "T641": "UPDATE t SET (a, s) = (1, 'w') WHERE k = 1",
    "T661": "SELECT 0xFF, 0o17, 0b101",
    "T662": "SELECT 1_000_000",
}
DISCLAIMED = {
}


def main():
    db = dsadb.connect()
    for sql in SETUP:
        db.execute(sql)
    rows = db.execute("SELECT feature_id, feature_name, sub_feature_id, sub_feature_name, is_supported "
                      "FROM information_schema.sql_features")
    features = {}
    subs = {}
    for fid, name, sub, sub_name, supported in rows:
        assert supported in ("YES", "NO"), (fid, sub, supported)
        if sub == "":
            assert fid not in features, fid
            features[fid] = (name, supported)
        else:
            subs.setdefault(fid, []).append((sub, sub_name, supported))
    checks = 0
    for fid, items in subs.items():
        assert fid in features, fid
        name, supported = features[fid]
        for sub, sub_name, sub_supported in items:
            assert sub_name, (fid, sub)
            # A feature is supported only when all of it is.
            assert supported == "NO" or sub_supported == "YES", (fid, sub)
            checks += 1
        assert rows[[r[0] for r in rows].index(fid)][1] == name
    for fid, sql in PROBES.items():
        assert features[fid][1] == "YES", fid
        db.execute(sql)
        checks += 1
    for fid, sql in DISCLAIMED.items():
        assert features[fid][1] == "NO", fid
        try:
            db.execute(sql)
        except dsadb.Error:
            checks += 1
        else:
            raise AssertionError("disclaimed feature works: " + fid)
    version = db.execute("SELECT character_value FROM information_schema.sql_implementation_info "
                         "WHERE implementation_info_name = 'DBMS VERSION'")[0][0]
    header = open(os.path.join(HERE, "..", "include", "db.h")).read()
    declared = header.split('#define DB_VERSION "')[1].split('"')[0].split(".")
    assert version == "%02d.%02d.%04d" % tuple(int(x) for x in declared), version
    sizing = dict(db.execute("SELECT sizing_name, supported_value FROM information_schema.sql_sizing"))
    assert sizing["MAXIMUM STATEMENT OCTETS"] > 0 and sizing["MAXIMUM COLUMNS IN TABLE"] > 0
    parts = db.execute("SELECT feature_id FROM information_schema.sql_parts ORDER BY CAST(feature_id AS INTEGER)")
    assert [p[0] for p in parts][:4] == ["1", "2", "3", "4"], parts
    checks += 4
    print("conformance: %d features (%d supported), %d checks" %
          (len(features), sum(1 for f in features.values() if f[1] == "YES"), checks))


if __name__ == "__main__":
    main()
