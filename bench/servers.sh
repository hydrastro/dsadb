# Run one adapter in isolation. The parent records its exit status and log.
set -euo pipefail
umask 077
engine=$1
shift
work=$(mktemp -d /tmp/dsadb-bench.XXXXXXXX)
storage=$work
maria_pid=
cleanup() {
    if [[ -n $maria_pid ]]; then
        kill "$maria_pid" 2>/dev/null || true
        wait "$maria_pid" || true
    fi
    if [[ -f $storage/pg/postmaster.pid ]]; then
        pg_ctl -D "$storage/pg" -m fast -w stop >/dev/null || true
    fi
    if [[ $storage != "$work" ]]; then rm -rf "$storage"; fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [[ $BENCH_MODE == durable || $BENCH_MODE == scaling || $BENCH_MODE == complete ]]; then
    root=${DSADB_BENCH_DATA:-"$results"}
    mkdir -p "$root"
    storage=$(mktemp -d "$root/dbms-data.XXXXXXXX")
    storage=$(cd "$storage" && pwd)
    df -PT "$storage" > "$results/storage.txt"
fi
startup=${DSADB_BENCH_STARTUP_SECONDS:-90}
if ! [[ $startup =~ ^[1-9][0-9]{0,3}$ ]]; then
    echo "DSADB_BENCH_STARTUP_SECONDS must be an integer from 1 to 9999" >&2
    exit 2
fi
if [[ $engine == postgres || $engine == both ]]; then
    initdb -D "$storage/pg" --no-locale --encoding=UTF8 -A trust > "$results/postgres-init.log"
    pg_ctl -D "$storage/pg" -l "$results/postgres.log" -o "-k $work -c listen_addresses=''" -w -t "$startup" start
    export PG_DSN="host=$work dbname=postgres"
fi
if [[ $engine == mariadb || $engine == both ]]; then
    # The installation prefix: from the environment (the flake sets it), or
    # the directory above the one holding mariadbd.
    if [[ -z ${MARIADB_BASE:-} ]]; then
        MARIADB_BASE=$(dirname "$(dirname "$(command -v mariadbd)")")
    fi
    maria_options=()
    if [[ $BENCH_MODE == durable || $BENCH_MODE == scaling || $BENCH_MODE == complete ]]; then maria_options+=(--innodb-flush-log-at-trx-commit=1 --sync-binlog=1); fi
    mariadb-install-db --no-defaults --basedir="$MARIADB_BASE" --datadir="$storage/maria" --auth-root-authentication-method=normal > "$results/maria-init.log"
    mariadbd --no-defaults "${maria_options[@]}" --basedir="$MARIADB_BASE" --datadir="$storage/maria" --socket="$work/mysql.sock" --pid-file="$work/mysql.pid" --skip-networking > "$results/maria.log" 2>&1 &
    maria_pid=$!
    ready=0
    for ((i=0;i<startup*10;i++)); do
        if mariadb-admin --no-defaults --socket="$work/mysql.sock" -u root ping >/dev/null 2>&1; then ready=1; break; fi
        if ! kill -0 "$maria_pid" 2>/dev/null; then break; fi
        sleep 0.1
    done
    if (( !ready )); then
        echo "MariaDB failed readiness check; see $results/maria.log" >&2
        tail -n 25 "$results/maria.log" >&2
        exit 1
    fi
    mariadb --no-defaults --socket="$work/mysql.sock" -u root -e 'CREATE DATABASE bench'
    export MARIADB_DEFAULTS="$work/client.cnf"
    printf '[client]\nuser=root\nsocket=%s/mysql.sock\ndatabase=bench\n' "$work" > "$MARIADB_DEFAULTS"
fi
if [[ $BENCH_MODE == scaling || $BENCH_MODE == complete ]]; then
    "$@"
    exit 0
fi
if [[ $BENCH_MODE == durable ]]; then
    python "$BENCH_SRC/durable.py" "$engine" --library "$DSADB_LIB" --data-dir "$storage" "$@" > "$results/$engine.jsonl.partial"
else
    python "$BENCH_SRC/compare.py" "$engine" --library "$DSADB_LIB" "$@" > "$results/$engine.jsonl.partial"
fi
mv "$results/$engine.jsonl.partial" "$results/$engine.jsonl"
