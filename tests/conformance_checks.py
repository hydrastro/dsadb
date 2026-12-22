"""Negative controls for the report. No changes to the real catalog."""
import argparse
import contextlib
import io
import sys
from unittest.mock import patch

import conformance as audit


def main():
    args = argparse.Namespace(module=sys.argv[1], cli=None, embedded=None, sqlcli=None)
    report = audit.report_for(args)
    audit.same(report["status"], "incomplete")
    audit.same(report["summary"]["not_run"], 4)
    audit.same(report["features"]["supported_without_sample_probe"], [])
    with patch.object(sys, "argv", [__file__, args.module, "--require-complete"]):
        with contextlib.redirect_stdout(io.StringIO()):
            audit.same(audit.main(), 1)
    with patch.dict(audit.CASES):
        del audit.CASES["E011"]
        result = audit.report_for(args)
        audit.same(result["features"]["supported_without_sample_probe"], ["E011"])
        audit.same(result["summary"]["not_run"], 5)
    for probe in (("VALUES (1)", [(2,)]), ("SELECT 1/0", "99999"), ("VALUES (1)", "22012")):
        with patch.dict(audit.CASES, {"E011": (probe,)}):
            result = audit.report_for(args)
            audit.same(result["status"], "failed")
            audit.same([g["id"] for g in result["gates"] if g["status"] == "failed"], ["E011"])
    print("Conformance negative controls passed")


if __name__ == "__main__":
    main()
