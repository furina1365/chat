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


def project_files(files):
    for file in files:
        path = Path(file["file"])
        if len(path.parts) > 1 and path.parts[0] == "backend" and path.parts[1] not in {"llhttp", "nlohmann"}:
            yield path, file["lines"]


def summarize(files):
    modules = defaultdict(Counter)
    for path, lines in project_files(files):
        module = path.parts[1] if len(path.parts) > 2 else path.stem
        line_covered, line_total = coverage(lines)
        branches = [branch for line in lines for branch in line.get("branches", [])]
        branch_covered, branch_total = coverage(branches)
        modules[module].update(covered=line_covered, lines=line_total,
                               branches_covered=branch_covered, branches=branch_total)
    return modules


def print_uncovered(files):
    print("file\tline\tline_hit\tbranches_uncovered\tbranches_total")
    for path, lines in sorted(project_files(files), key=lambda item: item[0]):
        for line in sorted(lines, key=lambda row: row["line_number"]):
            line_hit = line["count"] > 0
            covered, total = coverage(line.get("branches", []))
            if not line_hit or covered != total:
                print(f"{path}\t{line['line_number']}\t{int(line_hit)}\t{total - covered}\t{total}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--uncovered", action="store_true",
                        help="print source lines with missed execution or missed branches as TSV")
    args = parser.parse_args()
    files = json.loads(args.report.read_text(encoding="utf-8"))["files"]
    modules = summarize(files)
    if not modules:
        parser.error("report contains no project-owned backend sources")
    if args.uncovered:
        print_uncovered(files)
        return
    print("| 模块 | 行 | 分支 |\n| --- | ---: | ---: |")
    for module, counts in sorted(modules.items()):
        print(f"| {module} | {cell(counts['covered'], counts['lines'])} | "
              f"{cell(counts['branches_covered'], counts['branches'])} |")


if __name__ == "__main__":
    main()
