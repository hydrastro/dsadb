#!/bin/sh
# Both the engine and DSA must be instrumented. Uses separate output trees.
set -eu
project=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$project"
dsa_source=${DSA_DIR:-deps/dsa}
dsa_source=$(CDPATH= cd -- "$dsa_source" && pwd)
sanitizer_flags='-O1 -g -fPIC -fsanitize=address,undefined -fno-omit-frame-pointer'
make -C "$dsa_source" -j"${JOBS:-2}" BUILD_DIR=build/asan \
    CFLAGS="-std=c89 -pedantic-errors -Wall -Wextra -Werror $sanitizer_flags" \
    build/asan/libdsa.a
make -j"${JOBS:-2}" BUILD_DIR=build/asan DSA_DIR="$dsa_source" \
    DSA_LIBS="$dsa_source/build/asan/libdsa.a -lm" \
    CFLAGS="$sanitizer_flags" LDFLAGS='-fsanitize=address,undefined' \
    all check-headers build/asan/test-window-hybrid build/asan/test-hybrid-intersections build/asan/test-postings build/asan/test-compress build/asan/test-sort-io build/asan/test-db build/asan/test-kv build/asan/test-graph-partition build/asan/test-graph-routes build/asan/test-snapshot-io build/asan/test-live-io build/asan/test-paged-undo-io build/asan/test-wal-crash build/asan/embedded build/asan/test-sqlcli
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:halt_on_error=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
./build/asan/test-db
./build/asan/test-kv
./build/asan/test-graph-partition
./build/asan/test-graph-routes
./build/asan/test-window-hybrid
DSADB_EVICT_TORTURE=1 ./build/asan/test-window-hybrid
./build/asan/test-hybrid-intersections
DSADB_EVICT_TORTURE=1 ./build/asan/test-hybrid-intersections
./build/asan/test-postings
./build/asan/test-compress
./build/asan/test-sort-io
./build/asan/test-snapshot-io
./build/asan/test-live-io
(
    undo_dir=$(mktemp -d)
    trap 'rm -rf "$undo_dir"' EXIT
    ./build/asan/test-paged-undo-io "$undo_dir/db"
)
./build/asan/test-wal-crash
./build/asan/test-sqlcli
./build/asan/dsadb < examples/demo.sql
./build/asan/embedded
"${PYTHON:-python3}" tests/cli.py "$project/build/asan/dsadb"
"${PYTHON:-python3}" tests/live_cli.py "$project/build/asan/dsadb"
"${PYTHON:-python3}" tests/shell.py "$project/build/asan/dsadb"

"${PYTHON:-python3}" tests/numerics.py "$project/build/asan/dsadb"

"${PYTHON:-python3}" tests/identity.py "$project/build/asan/dsadb"

"${PYTHON:-python3}" tests/catalog.py "$project/build/asan/dsadb"

"${PYTHON:-python3}" tests/paged.py "$project/build/asan/dsadb"

# The Python module, linked with the instrumented library.
make -j"${JOBS:-2}" BUILD_DIR=build/asan DSA_DIR="$dsa_source" \
    DSA_LIBS="$dsa_source/build/asan/libdsa.a -lm" \
    CFLAGS="$sanitizer_flags" LDFLAGS='-fsanitize=address,undefined' python
module=$(ls "$project"/build/asan/python/dsadb*.so)
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/python_module.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/paged_secondary.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/graph_reference.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/graph_traversal.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" -B tests/graph_components.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" -B tests/graph_dependencies.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" -B tests/graph_weighted.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" -B tests/graph_resilience.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 PYTHONPATH="$(dirname "$module"):$project" "${PYTHON:-python3}" -B tests/graph_risk.py
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 PYTHONPATH="$(dirname "$module"):$project" "${PYTHON:-python3}" -B tests/graph_api.py
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 PYTHONPATH="$(dirname "$module"):$project" "${PYTHON:-python3}" -B tests/graph_nearest.py
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 PYTHONPATH="$(dirname "$module"):$project" "${PYTHON:-python3}" -B tests/graph_failover.py
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 PYTHONPATH="$(dirname "$module"):$project" "${PYTHON:-python3}" -B tests/graph_closures.py
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" fast_paths.py "$project/build/asan/libdsadb.so" "$module" "$project/build/asan/dsadb")
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/syntax_extras.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/sqlstate.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/grouping_budget.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/key_order.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/evaluation.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/paged_probes.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/paged_undo.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/vector_index.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/temporary.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/ddl_extras.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/binary.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/dynamic.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/time_zones.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/monitoring.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/parallel.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 BUFFER_ROUNDS=200 "${PYTHON:-python3}" tests/buffer.py "$module" "$project/build/asan/dsadb"
# The differential suite again with every row evicted at every safe point.
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 DSADB_EVICT_TORTURE=1 "${PYTHON:-python3}" tests/differential.py "$project/build/asan/libdsadb.so"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/cursors.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/schemas.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/collection_types.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/privileges.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/routines.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/conformance.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/subquery_checks.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/pivot.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/compat.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/collations.py "$module" 15
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hierarchical.py "$module" 60
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/enums.py "$module" 40
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/scans.py "$module" 60
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/distinct_on.py "$module" 40
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/joined_writes.py "$module" 40
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/dialects.py "$module" 80
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/vectors.py "$module" 20
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hybrid.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hybrid/windows.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hybrid/ranking.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hybrid/nearby.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/hybrid/analytics.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/candidates.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/pushdown.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/period_index.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/gql.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/storage_policy.py "$module" "$project/build/asan/dsadb" 3
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/columnar_types.py "$module" 4
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/json_edit.py "$module" 500
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/document.py "$module" 2
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/cross_model.py "$module" 1
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/history_index.py "$module" 1
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/explain_costs.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/unique_join.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/key_layout.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/cql.py "$module" 11 150
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/blocks.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/cqlwire.py "$project/build/asan/dsadb" "$module" 2 120
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/mdx.py "$module" "$project/build/asan/dsadb" 3 200
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/mixed_keys.py "$module" 2 60
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/temporal_fk.py "$module" 2 150
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/time_series.py "$module" 3 120
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/bm25.py "$module" 2 25
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/two_hop_random.py "$module" 8
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/index_advice.py "$module" 2 200
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/ledger.py "$module" "$project/build/asan/dsadb" "$project/build/asan/libdsadb.so" 6
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/arrow.py "$module" 3
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/gql_changes.py "$module" 4
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/incremental.py "$module" "$project/build/asan/dsadb" 4
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/graph_quantified.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/indexed_snapshot.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/live_index.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/paged_writer.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/paged_spill.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/live_views.py "$project/build/asan/dsadb" "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/kv.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/copy_files.py "$module" 40
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/mysql_compat.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/fts.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/show_create.py "$module" 40
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/row_security.py "$module" 15
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/partitions.py "$module" 10
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/foreign_tables.py "$module" 10
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/dump.py "$module" "$project/build/asan/dsadb" 8
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/spatial.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/pg_compat.py "$module" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/expression_indexes.py "$module" "$project/build/asan/dsadb" 4
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/ordered_indexes.py "$module" 2
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/structures.py "$module" "$project/build/asan/dsadb" 6
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/optimizer.py "$module" 2
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/bitmaps.py "$module" 2
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/text_indexes.py "$module" 2
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/settings.py "$module" "$project/build/asan/libdsadb.so" "$project/build/asan/dsadb"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/columnar.py "$module" 3
# The server under the sanitizers: its own leaks fail it at exit.
"${PYTHON:-python3}" tests/server.py "$project/build/asan/dsadb"
"${PYTHON:-python3}" tests/shapes.py "$project/build/asan/dsadb" 1500
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/matviews.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/keymap.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/formats.py "$module"
LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/expressions.py "$module" 1000

LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" tests/windows.py "$project/build/asan/libdsadb.so"
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" recursive.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" doubles.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" returning.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" correlated.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" grouping_sets.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" unique.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" merge.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" binary_set.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" ordered.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" lateral.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" sequence_crash.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" similar.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" foreign_keys.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" constraint_log.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" indexes.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" row_membership.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" regex.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" concurrency.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" schedulers.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" snapshots.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" snapshot_fk.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" snapshot_search.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" snapshot_pushdown.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" serializable.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" row_locks.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" advisory_locks.py "$project/build/asan/libdsadb.so" 6)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" replication.py "$project/build/asan/libdsadb.so" 2)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" named_zones.py "$project/build/asan/libdsadb.so" 10)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" logins.py "$project/build/asan/libdsadb.so" "$project/build/asan/dsadb" 2)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" search_cycle.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" query_extras.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" unicode_text.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" intervals.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" functions.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" triggers.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" predicates.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" views.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" instead.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" match.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" domains.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" match_predicate.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" assertions.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" normalize.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" table_like.py "$project/build/asan/libdsadb.so")
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" delta_tables.py "$project/build/asan/libdsadb.so" 600)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" primary_keys.py "$project/build/asan/libdsadb.so" 1000)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" periods.py "$project/build/asan/libdsadb.so" 800)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" portions.py "$project/build/asan/libdsadb.so" 1500)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" versioning.py "$project/build/asan/libdsadb.so" 450)
(cd tests && LD_PRELOAD="$(${CC:-cc} -print-file-name=libasan.so) $(${CC:-cc} -print-file-name=libubsan.so)" ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "${PYTHON:-python3}" drop_behavior.py "$project/build/asan/libdsadb.so")
