# The complete benchmark in one run: private PostgreSQL and MariaDB servers
# when their programs are present, then bench/complete.py against every
# engine. Arguments go to complete.py (see --help); --embedded skips servers.
set -euo pipefail
umask 077
here=${BENCH_SRC:-$(cd "$(dirname "$0")" && pwd)}
root=${DSADB_BENCH_RESULTS:-"$PWD/bench/results"}
mkdir -p "$root"
results=$(mktemp -d "$root/$(date -u +%Y%m%dT%H%M%SZ)-complete-XXXXXXXX")
results=$(cd "$results" && pwd)
export results BENCH_MODE=complete BENCH_SRC=$here
embedded=0
required=0
# A private-server run must never silently pick up an unrelated database.
unset PG_DSN MARIADB_DEFAULTS
for argument in "$@"; do
    if [[ $argument == --require-servers ]]; then required=1; fi
    if [[ $argument == --embedded ]]; then embedded=1; fi
done
arguments=()
for argument in "$@"; do
    if [[ $argument != --embedded ]]; then arguments+=("$argument"); fi
done
echo "Results: $results"
servers=both
if ! command -v initdb >/dev/null || ! command -v pg_ctl >/dev/null; then servers=mariadb; fi
if ! command -v mariadbd >/dev/null || ! command -v mariadb-install-db >/dev/null; then
    if [[ $servers == mariadb ]]; then servers=none; else servers=postgres; fi
fi
if (( required )) && { (( embedded || EUID == 0 )) || [[ $servers != both ]]; }; then
    echo "Required comparison needs both private servers, a non-root user and no --embedded flag" >&2
    exit 2
fi
if (( embedded )) || [[ $servers == none ]] || (( EUID == 0 )); then
    if (( EUID == 0 )) && (( !embedded )) && [[ $servers != none ]]; then
        echo "Servers do not start as root: running the embedded engines only" >&2
    fi
    exec python "$here/complete.py" --output "$results" ${arguments[@]+"${arguments[@]}"}
fi
if bash "$here/servers.sh" "$servers" python "$here/complete.py" --output "$results" \
        ${arguments[@]+"${arguments[@]}"} 2> >(tee "$results/driver.log" >&2); then
    exit 0
fi
if (( required )); then
    echo "Required comparison failed. See $results/driver.log" >&2
    exit 1
fi
if [[ ! -f $results/STARTED ]]; then
    echo "The servers did not start (see $results/*.log): running the embedded engines only" >&2
    exec python "$here/complete.py" --output "$results" ${arguments[@]+"${arguments[@]}"}
fi
exit 1
