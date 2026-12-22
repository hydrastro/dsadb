"""Report DSADB's SQL declarations and exercise representative regression gates."""
import argparse
import glob
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile

from feature_probes import CASES


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
SETUP = [
    "CREATE TABLE t (k INTEGER PRIMARY KEY, a INTEGER, s VARCHAR(10))",
    "INSERT INTO t VALUES (1, NULL, 'x'), (2, 5, 'y'), (3, 5, 'z')",
    "CREATE FUNCTION f41(x INTEGER) RETURNS INTEGER RETURN x",
]
VIEWS = {
    "sql_features": ("feature_id", "feature_name", "sub_feature_id", "sub_feature_name",
                     "is_supported", "is_verified_by", "comments"),
    "sql_parts": ("feature_id", "feature_name", "is_supported", "is_verified_by", "comments"),
    "sql_implementation_info": ("implementation_info_id", "implementation_info_name",
                                "integer_value", "character_value", "comments"),
    "sql_sizing": ("sizing_id", "sizing_name", "supported_value", "comments"),
}


def read_views(db):
    result = {}
    for view, columns in sorted(VIEWS.items()):
        rows = db.execute("SELECT " + ", ".join(columns) + " FROM information_schema." + view +
                          " ORDER BY " + (", ".join((columns[0], columns[2])) if view == "sql_features"
                                         else columns[0]))
        result[view] = [dict(zip(columns, row)) for row in rows]
    return result


def same(got, expected):
    if got != expected:
        raise AssertionError(f"expected {expected!r}, got {got!r}")


def declared_features(rows):
    parents, subs = {}, {}
    for row in rows:
        fid, sid = row["feature_id"], row["sub_feature_id"]
        key = (fid, sid)
        if row["is_supported"] not in ("YES", "NO") or not row["feature_name"]:
            raise AssertionError(f"bad feature declaration: {row!r}")
        if sid:
            if key in subs or not row["sub_feature_name"]:
                raise AssertionError(f"invalid or duplicate subfeature: {key!r}")
            subs[key] = row
        else:
            if fid in parents or row["sub_feature_name"]:
                raise AssertionError(f"invalid or duplicate feature: {fid}")
            parents[fid] = row
    if not parents:
        raise AssertionError("no feature declarations")
    for (fid, sid), row in subs.items():
        parent = parents.get(fid)
        if not parent or row["feature_name"] != parent["feature_name"]:
            raise AssertionError(f"missing or incorrect parent for {fid}-{sid}")
        if parent["is_supported"] == "YES":
            same(row["is_supported"], "YES")
    return parents


def checked_sample(dsadb, steps):
    checks = 0
    with dsadb.connect() as db:
        for sql in SETUP:
            db.execute(sql)
        for step in steps:
            if isinstance(step, str):
                db.execute(step)
                continue
            sql, want = step
            if isinstance(want, str):
                try:
                    db.execute(sql)
                except dsadb.Error as error:
                    same(error.sqlstate, want)
                else:
                    raise AssertionError(f"expected SQLSTATE {want} for {sql}")
            else:
                same(db.execute(sql), want)
            checks += 1
    if not checks:
        raise AssertionError("no checked result")
    return checks


def run_audit(dsadb, report):
    gates = report["gates"]
    with dsadb.connect() as db:
        views = read_views(db)
        report["metadata"] = views
        features = declared_features(views["sql_features"])
        report["features"] = {"declared": len(features),
                              "declared_supported": sum(r["is_supported"] == "YES" for r in features.values()),
                              "subfeature_rows": len(views["sql_features"]) - len(features),
                              "supported_probe_ids": sorted(CASES),
                              "supported_without_sample_probe": sorted(fid for fid, row in features.items()
                                                                       if row["is_supported"] == "YES"
                                                                       and fid not in CASES)}
        add(gates, "feature_metadata", "information_schema", "passed")
        info = {r["implementation_info_name"]: r for r in views["sql_implementation_info"]}
        limits = {r["sizing_name"]: r["supported_value"] for r in views["sql_sizing"]}
        parts = [int(p["feature_id"]) for p in views["sql_parts"]]
        for view, key in (("sql_parts", "feature_id"), ("sql_implementation_info", "implementation_info_id"),
                          ("sql_sizing", "sizing_id")):
            ids = [row[key] for row in views[view]]
            same(len(set(ids)), len(ids))
        same(sorted(parts), [1, 2, 3, 4, 9, 10, 11, 13, 14, 15, 16])
        same(all(row["is_supported"] in ("YES", "NO") for row in views["sql_parts"]), True)
        same(all(limits[key] > 0 for key in ("MAXIMUM STATEMENT OCTETS", "MAXIMUM COLUMNS IN TABLE")), True)
        # ODBC's form, then the commit the module was built from.
        same(info["DBMS VERSION"]["character_value"], "00.00.0000 " + dsadb.version)
        [(isolation,)] = db.execute("SHOW default_transaction_isolation")
        default = info["DEFAULT TRANSACTION ISOLATION"]
        names = ("read uncommitted", "read committed", "repeatable read", "serializable")
        same(default["integer_value"], 1 << names.index(isolation))
        same(default["comments"].lower(), isolation)
        other = "read committed" if isolation == "serializable" else "serializable"
        db.execute(f"SET default_transaction_isolation TO '{other}'")
        same(db.execute("SHOW default_transaction_isolation"), [(other,)])
        same(db.execute("SELECT integer_value FROM information_schema.sql_implementation_info "
                        "WHERE implementation_info_name = 'DEFAULT TRANSACTION ISOLATION'"),
             [(default["integer_value"],)])
        add(gates, "implementation_info", "information_schema", "passed")
    # Make newly declared support visible until there is an example,
    # and keep stale samples from silently claiming unsupported features.
    for fid in report["features"]["supported_without_sample_probe"]:
        add(gates, fid, "sql_sample", "not_run", "missing sample")
    total = 0
    for fid, steps in sorted(CASES.items()):
        try:
            same(features[fid]["is_supported"], "YES")
            checks = checked_sample(dsadb, steps)
        except (AssertionError, KeyError, dsadb.Error) as error:
            add(gates, fid, "sql_sample", "failed", str(error))
        else:
            total += checks
            add(gates, fid, "sql_sample", "passed")
            gates[-1]["assertions"] = checks
    report["features"]["passed_assertions"] = total


def add(gates, name, surface, status, detail=None):
    row = {"id": name, "surface": surface, "status": status}
    if detail is not None:
        row["detail"] = detail
    gates.append(row)


def command(path, work, *args):
    return subprocess.run([path, *args], cwd=work, capture_output=True, text=True, timeout=60)


def checked(path, work, *args):
    run = command(path, work, *args)
    if run.returncode:
        raise AssertionError(f"exit {run.returncode}: {(run.stderr or run.stdout).strip()}")
    return run.stdout.strip()


def check_cli(path, work, version):
    same(checked(path, work, "--version").split()[1], version)
    same(checked(path, work, "-e", "SELECT 12 + 30 AS answer"), "answer\n42")
    run = command(path, work, "-e", "SELECT 1/0")
    same(run.returncode, 1)
    same(run.stderr.split()[:2], ["RANGE", "22012"])


def check_sqlcli(path, work):
    output = checked(path, work)
    if not re.fullmatch(r"SQL/CLI checks passed: [1-9][0-9]*", output):
        raise AssertionError(f"unrecognized SQL/CLI test result: {output!r}")


def check_storage(path, work):
    live = os.path.join(work, "live")
    snap = os.path.join(work, "copy.snap")
    checked(path, work, "--database", live, "-e",
            "CREATE TABLE accounts(k INTEGER PRIMARY KEY, balance INTEGER); "
            "INSERT INTO accounts VALUES (1, 140); "
            "START TRANSACTION; UPDATE accounts SET balance = 90; ROLLBACK")
    queries = "SELECT balance FROM accounts WHERE k = 1"
    same(checked(path, work, "--database", live, "--save", snap, "-e", queries), "balance\n140")
    same(checked(path, work, "--load", snap, "--paged", "-e", queries), "balance\n140")
    run = command(path, work, "--load", snap, "--paged", "-e", "DELETE FROM accounts")
    same(run.returncode, 1)
    same(run.stderr.split()[0], "STATE")


def executable_gate(report, path, gate, function):
    if path is None:
        add(report["gates"], gate, "deployment", "not_run", "artifact not supplied")
        return
    try:
        # Even the native SQL/CLI tests have live fixtures. Never run them in the checkout.
        with tempfile.TemporaryDirectory(prefix="dsadb-conformance-") as work:
            function(os.path.abspath(path), work)
    except (AssertionError, OSError, IndexError, subprocess.SubprocessError) as error:
        add(report["gates"], gate, "deployment", "failed", str(error))
    else:
        add(report["gates"], gate, "deployment", "passed")


def identity(path):
    digest = hashlib.sha256()
    with open(path, "rb") as artifact:
        for chunk in iter(lambda: artifact.read(1024 * 1024), b""):
            digest.update(chunk)
    return {"name": os.path.basename(path), "sha256": digest.hexdigest()}


def load_default():
    pattern = os.path.join(HERE, "..", "build", "python", "dsadb*.so")
    files = sorted(glob.glob(pattern))
    if len(files) != 1:
        raise ValueError(f"{pattern}: need exactly one module, or an explicit module path")
    return files[0]


def report_for(args):
    report = {"schema_version": 2, "sql_reference": "ISO/IEC 9075:2023",
              "scope": "Engine declarations and selected regression samples; not ISO certification",
              "gates": [], "artifacts": {}, "features": {}, "metadata": {}}
    paths = {key: getattr(args, key) for key in ("module", "cli", "embedded", "sqlcli")}
    for key, path in paths.items():
        if path is not None:
            try:
                report["artifacts"][key] = identity(path)
            except OSError as error:
                add(report["gates"], key + "_artifact", "deployment", "failed", str(error))
    error_type = ImportError
    try:
        dsadb = load_module(os.path.abspath(paths["module"]))
        error_type = dsadb.Error
        report["version"] = dsadb.version
        run_audit(dsadb, report)
    except (AssertionError, ImportError, OSError, ValueError, KeyError, AttributeError, error_type) as error:
        add(report["gates"], "audit", "information_schema", "failed", str(error))
    executable_gate(report, args.cli, "cli", lambda path, work: check_cli(path, work, report.get("version")))
    executable_gate(report, args.cli, "storage", check_storage)
    executable_gate(report, args.embedded, "embedded", lambda path, work:
                    same(checked(path, work), "balance: 120"))
    executable_gate(report, args.sqlcli, "sqlcli", check_sqlcli)
    report["summary"] = {status: sum(g["status"] == status for g in report["gates"])
                         for status in ("passed", "failed", "not_run")}
    report["status"] = ("failed" if report["summary"]["failed"] else
                        "incomplete" if report["summary"]["not_run"] else "passed")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", nargs="?", help="built dsadb Python extension")
    parser.add_argument("--json", action="store_true", help="emit a versioned JSON report to stdout")
    parser.add_argument("--cli", help="dsadb binary for shell, live reopen and paged snapshot checks")
    parser.add_argument("--embedded", help="compiled native embedded example")
    parser.add_argument("--sqlcli", help="compiled test-sqlcli binary (ISO Part 3 interface)")
    parser.add_argument("--require-complete", action="store_true", help="also fail on any unrun gate")
    args = parser.parse_args()
    if args.module is None:
        try:
            args.module = load_default()
        except ValueError as error:
            parser.error(str(error))
    report = report_for(args)
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        f = report["features"]
        print("conformance: %d features (%d declared supported); %d passed, %d failed, %d not run" %
              (f.get("declared", 0), f.get("declared_supported", 0), report["summary"]["passed"],
               report["summary"]["failed"], report["summary"]["not_run"]))
        for gate in report["gates"]:
            if gate["status"] == "failed":
                print(f"{gate['id']}: {gate['detail']}", file=sys.stderr)
    return int(report["status"] == "failed" or (args.require_complete and report["status"] != "passed"))


if __name__ == "__main__":
    sys.exit(main())
