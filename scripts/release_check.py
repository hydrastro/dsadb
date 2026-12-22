#!/usr/bin/env python3
"""Run the release checks independently. Record skipped and missing coverage."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import sqlite3
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
MAKE = ["make", "--no-print-directory", "-s", "PYTHON=" + sys.executable]


def recipes():
    """Let Make expand the actual Python recipes. Refuse unfamiliar lines
    instead of silently omitting coverage when the Makefile changes."""
    source = (ROOT / "Makefile").read_text().splitlines()
    lines, targets = [], set()
    for name in ("test-differential", "test-python"):
        (start,) = [i for i, line in enumerate(source) if line.startswith(name + ":")]
        for token in source[start].split()[1:]:
            if token not in ("all", "$(PYTHON_MODULE)"):
                targets.add(token)
        for line in source[start+1:]:
            if not line.startswith("\t"):
                break
            if line.startswith(("\t$(PYTHON) ", "\tcd tests && $(PYTHON) ")):
                lines.append(line)
            elif line.startswith("\t$(MAKE) "):
                targets.update(line.split()[1:])
            else:
                raise ValueError(f"unrecognized {name} recipe {line!r}")
    targets.remove("test-python")
    if not lines or any(not re.fullmatch(r"test-[a-z0-9-]+", t) for t in targets):
        raise ValueError("review the test prerequisites in Makefile")
    rules = ".PHONY: release-list\nrelease-list:\n" + "\n".join(lines) + "\n"
    commands = subprocess.check_output(MAKE + ["-n", "-f", "Makefile", "-f", "-", "release-list"],
                                       cwd=ROOT, input=rules, text=True).splitlines()
    if len(commands) != len(lines):
        raise ValueError("Make expanded a different number of recipes")
    jobs = []
    for i, cmd in enumerate(commands, 1):
        args = shlex.split(cmd)
        cwd = ROOT
        if args[:3] == ["cd", "tests", "&&"]:
            cwd, args = ROOT / "tests", args[3:]
        if not args or args[0] != sys.executable or any(a in ("|", ";", "&&", "||", ">") for a in args):
            raise ValueError(f"review command {cmd!r}")
        script = next(Path(a).stem for a in args if a.endswith(".py"))
        jobs.append((f"{i:03d}-{script}", args, cwd))
    return sorted(targets), jobs


def digest(path):
    if not path.is_file():
        return None
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for part in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(part)
    return h.hexdigest()


def run(output, name, args, cwd=ROOT):
    start = time.monotonic()
    log = output / (name + ".log")
    with log.open("wb") as stream:
        try:
            code = subprocess.run(args, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT).returncode
        except OSError as exc:
            stream.write((str(exc) + "\n").encode())
            code = 127
    skipped = [s.strip() for s in log.read_text(errors="replace").splitlines()
               if re.search(r"\b(?:skipped|skipping|not_run)\b", s, re.I)]
    state = "failed" if code else "incomplete" if skipped else "passed"
    if state != "passed" or not name[0].isdigit():
        print(f"{name} {state} (exit {code}, {len(skipped)} skip messages)", flush=True)
    return dict(name=name, state=state, exit=code, seconds=round(time.monotonic() - start, 2),
                skipped=skipped, log=log.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jdbc", action="append", type=Path, default=[], help="pgJDBC jar, repeatable")
    parser.add_argument("--jobs", type=int, default=2, help="parallel builds and independent Python tests")
    parser.add_argument("--output", type=Path, required=True, help="new directory for the report and logs")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not args.jdbc and os.environ.get("JDBC_JAR"):
        args.jdbc.append(Path(os.environ["JDBC_JAR"]))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    if os.environ.get("PYTHONOPTIMIZE") or not __debug__:
        parser.error("test assertions require an unoptimized Python interpreter")
    targets, jobs = recipes()
    results = []
    parallel = MAKE + ["-k", "-j" + str(args.jobs)]
    build = run(output, "build", parallel + ["all", "python", "embedded"])
    results.append(build)
    if not build["exit"]:
        # Every recipe has a separate result, even if an earlier one failed.
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results.extend(pool.map(lambda job: run(output, *job), jobs))
        targets += ["test", "test-profile", "test-hybrid", "check-headers", "test-fork-guard"]
        results.append(run(output, "suites", parallel + targets))
        results.append(run(output, "switch", parallel + ["CFLAGS=-O0", "test-profile-switch"]))
        results.append(run(output, "debezium-resume", MAKE + ["test-debezium-resume"]))
        for i, path in enumerate(args.jdbc, 1):
            results.append(run(output, "jdbc-" + str(i), MAKE + ["test-jdbc", "JDBC_JAR=" + str(path.resolve())]))
        if not args.jdbc:
            results.append(dict(name="jdbc", state="missing", reason="supply --jdbc or JDBC_JAR"))
    else:
        results.append(dict(name="dependent-tests", state="missing", reason="build failed"))
    if shutil.which("nix"):
        results.append(run(output, "nix", ["nix", "flake", "check"]))
    else:
        results.append(dict(name="nix", state="missing", reason="nix absent from PATH"))
    directory = ROOT / os.environ.get("BUILD_DIR", "build")
    binaries = [directory / "dsadb", directory / "libdsadb.so"] + list((directory / "python").glob("dsadb*.so"))
    failed = [r["name"] for r in results if r["state"] != "passed"]
    report = dict(complete=not failed, incomplete_checks=failed, python_recipes=len(jobs),
                  platform=platform.platform(), python=sys.version, sqlite=sqlite3.sqlite_version,
                  binary_sha256={f.name: digest(f) for f in binaries},
                  jdbc_sha256=[digest(f) for f in args.jdbc],
                  flags={f.name: f.read_text().strip() for f in directory.glob("*.flags")},
                  checks=results)
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{len(results)} checks, {len(failed)} failed, missing or incomplete. See {output / 'report.json'}")
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
