"""Summarize the gcovr JSON from a unit-only run by backend module."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path


def coverage(rows):
    total = len(rows)
    covered = sum(row["count"] > 0 for row in rows)
    return covered, total


def cell(covered, total):
    if total == 0:
        return "—"
    return f"{covered}/{total} ({covered / total:.1%})"


def summarize(files):
    modules = defaultdict(Counter)
    for file in files:
        path = Path(file["file"])
        if path.parts[0] != "backend" or path.parts[1] in {"llhttp", "nlohmann"}:
            continue
        module = path.parts[1] if len(path.parts) > 2 else path.stem
        lines = file["lines"]
        line_covered, line_total = coverage(lines)
        branches = [branch for line in lines for branch in line.get("branches", [])]
        branch_covered, branch_total = coverage(branches)
        modules[module].update(covered=line_covered, lines=line_total,
                               branches_covered=branch_covered, branches=branch_total)
    return modules


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    modules = summarize(json.loads(args.report.read_text(encoding="utf-8"))["files"])
    if not modules:
        parser.error("report contains no project-owned backend sources")
    print("| 模块 | 行 | 分支 |\n| --- | ---: | ---: |")
    for module, counts in sorted(modules.items()):
        print(f"| {module} | {cell(counts['covered'], counts['lines'])} | "
              f"{cell(counts['branches_covered'], counts['branches'])} |")


if __name__ == "__main__":
    main()
