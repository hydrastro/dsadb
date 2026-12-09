set -eu
umask 077
root=${DSADB_BENCH_RESULTS:-"$PWD/bench/results"}
mkdir -p "$root"
results=$(mktemp -d "$root/$(date -u +%Y%m%dT%H%M%SZ)-$BENCH_MODE-XXXXXXXX")
results=$(cd "$results" && pwd)
export results
run_dir=$results
echo "Results: $results"
printf '%s\n' "$BENCH_MODE" > "$results/mode.txt"
printf '%s\n' "$@" > "$results/arguments.txt"
uname -a > "$results/host.txt"
printf '%s\n' "$DSADB_LIB" > "$results/engine-store-path.txt"
if [[ $BENCH_MODE == native || $BENCH_MODE == all ]]; then
    mkdir "$results/native"
    dsadb-bench > "$results/native/dsadb.jsonl"
    sqlite-bench > "$results/native/sqlite.jsonl"
    mkdir "$results/native/blocks"
    rows=${DSADB_POINT_ROWS:-10000}
    dsadb-bench --point-blocks "$rows" > "$results/native/blocks/dsadb.jsonl"
    sqlite-bench --point-blocks "$rows" > "$results/native/blocks/sqlite.jsonl"
    python "$BENCH_SRC/plot.py" "$results/native/blocks/throughput.svg" "$results/native/blocks/"*.jsonl --throughput
    python "$BENCH_SRC/summary.py" "$results/native"
    for metric in p50 p95; do
        flags=()
        if [[ $metric == p95 ]]; then flags+=(--p95); fi
        python "$BENCH_SRC/plot.py" "$results/native/$metric.svg" "$results/native/"*.jsonl "${flags[@]}"
    done
fi
if [[ $BENCH_MODE != native ]]; then
    mkdir "$results/adapters"
    results="$results/adapters"
    bash "$BENCH_SRC/servers.sh" "$@"
fi
touch "$run_dir/COMPLETE"
