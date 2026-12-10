#!/usr/bin/env python3
"""The lab nightly's issues (lab-nightly.yml): one per failing scenario, labelled lab-nightly — opened, or updated
with this run; closed when the scenario passes again. Reads the lab's summary.json; needs `gh` and GH_TOKEN."""

import json
import os
import subprocess
import sys

LABEL = "lab-nightly"


def gh(*args, check=True):
    return subprocess.run(["gh", *args], check=check, capture_output=True, text=True).stdout


def main():
    summary_path = sys.argv[1]
    if not os.path.exists(summary_path):
        print("no summary: the lab did not run", file=sys.stderr)
        return 1
    with open(summary_path) as f:
        summary = json.load(f)
    run_url = os.environ.get("RUN_URL", "")
    # A scenario fails when any of its runs did ("A3#3" is A3's third run).
    scenarios = {}
    for run, result in summary.items():
        name = run.split("#")[0]
        scenarios.setdefault(name, []).append((run, result))
    gh("label", "create", LABEL, "--color", "B60205", "--description", "A lab nightly", check=False)
    open_issues = json.loads(
        gh("issue", "list", "--label", LABEL, "--state", "open", "--json", "number,title", "--limit", "100")
    )
    by_title = {issue["title"]: issue["number"] for issue in open_issues}
    for name, runs in sorted(scenarios.items()):
        title = f"lab: {name} fails"
        failed = [(run, result) for run, result in runs if not result["ok"]]
        if failed:
            lines = [f"{len(failed)} of {len(runs)} runs failed ({run_url}):", ""]
            for run, result in failed:
                lines.append(f"- **{run}**: " + "; ".join(result["failures"]))
            body = "\n".join(lines)
            if title in by_title:
                gh("issue", "comment", str(by_title[title]), "--body", body)
            else:
                gh("issue", "create", "--title", title, "--label", LABEL, "--body", body)
        elif title in by_title:
            gh("issue", "comment", str(by_title[title]), "--body", f"Passes again, {len(runs)} of {len(runs)} runs ({run_url}).")
            gh("issue", "close", str(by_title[title]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
