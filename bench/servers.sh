set -eu
umask 077
work=$(mktemp -d /tmp/dsadb-bench.XXXXXXXX)
storage=$work
if [[ $BENCH_MODE == durable ]]; then
    root=${DSADB_BENCH_DATA:-"$results"}
    mkdir -p "$root"
    storage=$(mktemp -d "$root/dbms-data.XXXXXXXX")
    storage=$(cd "$storage" && pwd)
    df -PT "$storage" > "$results/storage.txt"
fi
engines=(dsadb sqlite postgres mariadb)
if [[ $BENCH_MODE == postgres || $BENCH_MODE == mariadb ]]; then engines=("$BENCH_MODE"); fi
maria_pid=
cleanup() {
    if [ -n "$maria_pid" ]; then kill "$maria_pid" 2>/dev/null || true; wait "$maria_pid" || true; fi
    if [ -f "$storage/pg/postmaster.pid" ]; then pg_ctl -D "$storage/pg" -m fast -w stop >/dev/null || true; fi
    if [[ $storage != "$work" ]]; then rm -rf "$storage"; fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
if [[ $BENCH_MODE != mariadb ]]; then
initdb -D "$storage/pg" --no-locale --encoding=UTF8 -A trust > "$results/postgres-init.log"
pg_ctl -D "$storage/pg" -l "$results/postgres.log" -o "-k $work -c listen_addresses=''" -w start
export PG_DSN="host=$work dbname=postgres"
fi
if [[ $BENCH_MODE != postgres ]]; then
maria_options=()
if [[ $BENCH_MODE == durable ]]; then maria_options+=(--innodb-flush-log-at-trx-commit=1 --sync-binlog=1); fi
mariadb-install-db --no-defaults --basedir="$MARIADB_BASE" --datadir="$storage/maria" --auth-root-authentication-method=normal > "$results/maria-init.log"
mariadbd --no-defaults "${maria_options[@]}" --basedir="$MARIADB_BASE" --datadir="$storage/maria" --socket="$work/mysql.sock" --pid-file="$work/mysql.pid" --skip-networking > "$results/maria.log" 2>&1 &
maria_pid=$!
for ((i=0;i<200;i++)); do
    if mariadb-admin --no-defaults --socket="$work/mysql.sock" -u root ping >/dev/null 2>&1; then break; fi
    kill -0 "$maria_pid"
    sleep 0.1
done
mariadb --no-defaults --socket="$work/mysql.sock" -u root -e 'CREATE DATABASE bench'
export MARIADB_DEFAULTS="$work/client.cnf"
printf '[client]\nuser=root\nsocket=%s/mysql.sock\ndatabase=bench\n' "$work" > "$MARIADB_DEFAULTS"
fi
if [[ $BENCH_MODE == durable ]]; then
    for engine in "${engines[@]}"; do
        python "$BENCH_SRC/durable.py" "$engine" --library "$DSADB_LIB" --data-dir "$storage" "$@" > "$results/$engine.jsonl"
    done
    python "$BENCH_SRC/summary.py" "$results" --durable
    exit 0
fi
for engine in "${engines[@]}"; do
    python "$BENCH_SRC/compare.py" "$engine" --library "$DSADB_LIB" "$@" > "$results/$engine.jsonl"
done
python "$BENCH_SRC/plot.py" "$results/comparison.svg" "$results"/*.jsonl
python "$BENCH_SRC/plot.py" "$results/p95.svg" "$results"/*.jsonl --p95
python "$BENCH_SRC/summary.py" "$results"
echo "$results/comparison.svg"
