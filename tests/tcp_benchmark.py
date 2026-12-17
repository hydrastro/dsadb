#!/usr/bin/env python3
"""Exercise the process-scaling benchmark against a disposable DSADB server."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from tcp_replication_smoke import serve


def exercise_load_failure(peer, repo):
    """Inject a real duplicate inside setup and require rollback-before-DROP."""
    import psycopg

    sys.path.insert(0, str(repo / "bench"))
    from parallel import benchmark_table

    name = "parallel_failed_setup"
    with psycopg.connect(peer.conninfo + " dbname=db sslmode=disable", autocommit=True) as db:
        with db.cursor() as cursor:
            def admin(sql):
                if sql.startswith(f"INSERT INTO {name} VALUES (501,"):
                    sql = f"INSERT INTO {name} VALUES (1,0,0)"
                return cursor.execute(sql)

            schema = f"CREATE TABLE {name}(id INTEGER PRIMARY KEY, v INTEGER, ticks INTEGER)"
            try:
                with benchmark_table(admin, name, schema, 501):
                    raise AssertionError("failed setup must not enter benchmark")
            except psycopg.errors.UniqueViolation:
                assert peer.query("SELECT COUNT(*) FROM information_schema.tables "
                                  f"WHERE table_name = '{name}'") == "0"
            else:
                raise AssertionError("expected setup duplicate-key error")


def main(binary):
    repo = Path(__file__).resolve().parents[1]
    command = [sys.executable, "-B", str(repo / "bench" / "parallel.py"),
               "--engines", "sqlite", "dsadb-tcp",
               "--workloads", "point", "range", "hot_update", "rollback", "mixed",
               "--workers", "1", "2", "4", "--rows", "100", "--operations", "24",
               "--repeat", "1"]
    env = dict(os.environ)
    env.pop("DSADB_SCALING_RUN", None)
    env.pop("DSADB_TCP_DSN", None)

    with tempfile.TemporaryDirectory(prefix="dsadb-tcp-bench-") as home:
        root = Path(home)
        results = root / "results"
        command += ["--results", str(results)]
        missing = subprocess.run(command, env=env, capture_output=True, text=True, timeout=10)
        assert missing.returncode == 2 and "DSADB_TCP_DSN" in missing.stderr, missing.stderr
        assert not results.exists()

        with serve(str(Path(binary).resolve()), root / "server") as peer:
            env["DSADB_TCP_DSN"] = peer.conninfo + " dbname=db sslmode=disable"
            trial = subprocess.run(command, env=env, capture_output=True, text=True, timeout=75)
            assert trial.returncode == 0, trial.stdout + trial.stderr
            exercise_load_failure(peer, repo)
            assert peer.query("SELECT COUNT(*) FROM information_schema.tables "
                              "WHERE table_name LIKE 'parallel_%'") == "0"

        (report,) = list(results.iterdir())
        assert (report / "COMPLETE").exists() and not (report / "FAILED").exists()
        config = (report / "run.json").read_text()
        assert "DSADB_TCP_DSN" not in config and env["DSADB_TCP_DSN"] not in config
        assert "node" not in json.loads(config)["host"]
        records = [json.loads(line) for line in (report / "runs.jsonl").read_text().splitlines()]
        expected = {(engine, workload, workers) for engine in ("sqlite", "dsadb-tcp")
                    for workload in ("point", "range", "hot_update", "rollback", "mixed")
                    for workers in (1, 2, 4)}
        assert len(records) == len(expected)
        assert {(r["engine"], r["workload"], r["workers"]) for r in records} == expected
        assert all(r["operations"] == 24 and r["p95_us"] > 0 for r in records)
        assert all(r["mode"] == "TCP client/server" and r["adapter"] == "psycopg"
                   and r["statement_mode"] == "unnamed parameterized"
                   for r in records if r["engine"] == "dsadb-tcp")
        with (report / "summary.csv").open(newline="") as stream:
            assert len(list(csv.DictReader(stream))) == len(expected)
        assert "dsadb-tcp" in (report / "index.html").read_text()
    print("TCP benchmark smoke passed: 30 process/workload cases, exact reads, "
          "committed counters, report parity and generated-table cleanup after success or load failure")


if __name__ == "__main__":
    main(sys.argv[1])
