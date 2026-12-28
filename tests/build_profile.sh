#!/bin/sh
# Smoke test for a build profile (make test-profile): the core engine works,
# and every left-out subsystem fails with SQLSTATE 0A000.
shell=$1
fail=0
expect() {
    out=$(printf '%s\n' "$2" | "$shell" 2>&1)
    case $out in
    *"$1"*) ;;
    *) echo "FAIL: $2"; echo "  wanted: $1"; echo "  got: $out"; fail=1 ;;
    esac
}
if [ "$2" = full ]; then
    expect 'TRUE' "SELECT in_build FROM dsadb_engines WHERE engine = 'exact vector scan';"
    expect 'TRUE' "SELECT in_build FROM dsadb_engines WHERE engine = 'graph csr';"
    expect '5' "SELECT '[0,0]'::vector <-> '[3,4]'::vector;"
    [ $fail = 0 ] && echo "full build profile: ok"
    exit $fail
fi
expect '3' 'CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
INSERT INTO t VALUES (1, '\''a'\''), (2, '\''b'\''), (3, '\''c'\'');
SELECT max(id) AS m FROM t;'
expect '0A000' 'SELECT ST_Point(0, 0);'
expect '0A000' "SELECT to_tsvector('english', 'a b');"
expect '0A000' "SELECT '[1,2]'::vector <-> '[1,3]'::vector;"
expect '0A000' 'MATCH (a) RETURN a;'
expect '2' 'CREATE TABLE p(id INTEGER PRIMARY KEY, s INTEGER, e INTEGER);
CREATE INDEX p_valid ON p (s, e);
INSERT INTO p VALUES (1, 1, 5), (2, 3, 9), (3, 10, 12);
SELECT count(*) FROM p WHERE s < 6 AND e > 4;'
expect 'FALSE' "SELECT in_build FROM dsadb_engines WHERE engine = 'graph csr';"
expect 'FALSE' "SELECT in_build FROM dsadb_engines WHERE engine = 'r-tree';"
# An engine reported in the build answers its query; one left out refuses it.
expect 'FALSE' "SELECT in_build FROM dsadb_engines WHERE engine = 'exact vector scan';"
expect 'FALSE' "SELECT in_build FROM dsadb_engines WHERE engine = 'hnsw graph';"
expect 'FALSE' "SELECT in_build FROM dsadb_engines WHERE engine = 'vector signatures';"
expect '0A000' "CREATE TABLE e(id INTEGER PRIMARY KEY, v VECTOR(2));
SELECT id FROM e ORDER BY v <-> '[1,1]'::vector LIMIT 1;"
expect 'TRUE' "SELECT in_build FROM dsadb_engines WHERE engine = 'column copy';"
[ $fail = 0 ] && echo "build profile: ok"
exit $fail
