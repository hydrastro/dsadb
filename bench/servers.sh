set -eu
umask 077
work=$(mktemp -d /tmp/dsadb-bench.XXXXXXXX)
results=$(mktemp -d "$PWD/dsadb-results.XXXXXXXX")
maria_pid=
cleanup() {
    if [ -n "$maria_pid" ]; then kill "$maria_pid" 2>/dev/null || true; wait "$maria_pid" || true; fi
    if [ -f "$work/pg/postmaster.pid" ]; then pg_ctl -D "$work/pg" -m fast -w stop >/dev/null || true; fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
initdb -D "$work/pg" --no-locale -A trust > "$results/postgres-init.log"
pg_ctl -D "$work/pg" -l "$results/postgres.log" -o "-k $work -c listen_addresses=''" -w start
export PG_DSN="host=$work dbname=postgres"
mariadb-install-db --no-defaults --basedir="$MARIADB_BASE" --datadir="$work/maria" --auth-root-authentication-method=normal > "$results/maria-init.log"
mariadbd --no-defaults --basedir="$MARIADB_BASE" --datadir="$work/maria" --socket="$work/mysql.sock" --pid-file="$work/mysql.pid" --skip-networking > "$results/maria.log" 2>&1 &
maria_pid=$!
for ((i=0;i<200;i++)); do
    if mariadb-admin --no-defaults --socket="$work/mysql.sock" -u root ping >/dev/null 2>&1; then break; fi
    kill -0 "$maria_pid"
    sleep 0.1
done
mariadb --no-defaults --socket="$work/mysql.sock" -u root -e 'CREATE DATABASE bench'
export MARIADB_DEFAULTS="$work/client.cnf"
printf '[client]\nuser=root\nsocket=%s/mysql.sock\ndatabase=bench\n' "$work" > "$MARIADB_DEFAULTS"
for engine in dsadb sqlite postgres mariadb; do
    python "$BENCH_SRC/compare.py" "$engine" --library "$DSADB_LIB" "$@" > "$results/$engine.jsonl"
done
python "$BENCH_SRC/plot.py" "$results/comparison.svg" "$results"/*.jsonl
echo "$results/comparison.svg"
