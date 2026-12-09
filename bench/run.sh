set -euo pipefail
umask 077
root=${DSADB_BENCH_RESULTS:-"$PWD/bench/results"}
mkdir -p "$root"
results=$(mktemp -d "$root/$(date -u +%Y%m%dT%H%M%SZ)-$BENCH_MODE-XXXXXXXX")
results=$(cd "$results" && pwd)
export results
run_dir=$results
trap 'rc=$?; if (( rc != 0 )); then printf "exit %d\n" "$rc" > "$run_dir/FAILED"; fi' EXIT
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
failed=0
if [[ $BENCH_MODE != native ]]; then
    mkdir "$results/adapters"
    results="$results/adapters"
    engines=(dsadb sqlite postgres mariadb)
    if [[ $BENCH_MODE == embedded ]]; then engines=(dsadb sqlite); fi
    if [[ $BENCH_MODE == postgres || $BENCH_MODE == mariadb ]]; then engines=("$BENCH_MODE"); fi
    if [[ $BENCH_MODE == quick ]]; then
        set -- --rows 1000 --queries 30 --warmup 10 --repeat 1 "$@"
    fi
    for engine in "${engines[@]}"; do
        echo "Running $engine"
        if bash "$BENCH_SRC/servers.sh" "$engine" "$@" > "$results/$engine-driver.log" 2>&1; then
            printf '%s\tok\n' "$engine" >> "$results/status.tsv"
        else
            rc=$?
            failed=1
            printf '%s\texit %d\n' "$engine" "$rc" >> "$results/status.tsv"
            cat "$results/$engine-driver.log" >&2
        fi
    done
    shopt -s nullglob
    samples=("$results"/*.jsonl)
    if (( ${#samples[@]} )); then
        if [[ $BENCH_MODE == durable ]]; then
            python "$BENCH_SRC/summary.py" "$results" --durable
            python "$BENCH_SRC/plot.py" "$results/rows-per-second.svg" "${samples[@]}" --durable-rate
            python "$BENCH_SRC/plot.py" "$results/commit-p95.svg" "${samples[@]}" --commit-p95
        else
            python "$BENCH_SRC/summary.py" "$results"
            python "$BENCH_SRC/plot.py" "$results/comparison.svg" "${samples[@]}"
            python "$BENCH_SRC/plot.py" "$results/p95.svg" "${samples[@]}" --p95
        fi
    fi
fi
python "$BENCH_SRC/report.py" "$run_dir"
echo "Report: $run_dir/index.html"
if (( failed )); then exit 1; fi
touch "$run_dir/COMPLETE"
