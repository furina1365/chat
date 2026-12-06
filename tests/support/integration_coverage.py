"""Associate lines and compiler branches missed by unit tests with CTest integration runs."""

import argparse
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
import csv
import json
import os
from pathlib import Path
import re
import subprocess
from urllib.parse import quote

from tests.support.coverage import project_files


ROOT = Path(__file__).resolve().parents[2]


def integration_tests(build, match):
    command = ["ctest", "--test-dir", build, "-L", "^integration$", "--show-only=json-v1"]
    if match:
        command.extend(("-R", match))
    result = subprocess.run(command, cwd=ROOT, check=True, capture_output=True, text=True)
    return [test["name"] for test in json.loads(result.stdout)["tests"]]


def run_case(build, directory, name):
    profiles = directory / "profiles"
    env = {**os.environ, "GCOV_PREFIX": str(profiles), "GCOV_PREFIX_STRIP": "0"}
    command = ["ctest", "--test-dir", build, "-R", f"^{re.escape(name)}$",
               "--no-tests=error", "--output-on-failure"]
    with (directory / "ctest.log").open("w", encoding="utf-8") as log:
        return subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT).returncode


def read_case_files(build, directory):
    profiles = directory / "profiles" / build.relative_to(build.anchor)
    found = False
    for profile in profiles.rglob("*.gcda"):
        graph = (build / profile.relative_to(profiles)).with_suffix(".gcno")
        if not graph.is_file():
            raise FileNotFoundError(f"Missing compiler notes for {profile}: {graph}")
        profile.with_suffix(".gcno").symlink_to(graph)
        found = True
    if not found:
        return []
    report = directory / "coverage.json"
    command = ["gcovr", "--root", ROOT, "--filter", "backend/",
               "--exclude", "backend/(llhttp|nlohmann)/.*", "--exclude-throw-branches",
               "--exclude-unreachable-branches", "--gcov-ignore-parse-errors",
               "negative_hits.warn_once_per_file", "--gcov-object-directory", directory,
               "--json", report, profiles]
    with (directory / "gcovr.log").open("w", encoding="utf-8") as log:
        subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    return json.loads(report.read_text(encoding="utf-8"))["files"]


def write_evidence(destination, unit_files, evidence):
    mapped = uncovered = 0
    with destination.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
        writer.writerow(("file", "line", "integration_cases"))
        for path, lines in sorted(project_files(unit_files)):
            for line in sorted(lines, key=lambda row: row["line_number"]):
                if line["count"] > 0:
                    continue
                number = line["line_number"]
                cases = sorted(evidence.get((path, number), ()))
                writer.writerow((path, number, ",".join(cases)))
                mapped += bool(cases)
                uncovered += not cases
    return mapped, uncovered


def branch_layout(line):
    return tuple((branch.get("blockno"), branch["fallthrough"], branch["throw"])
                 for branch in line["branches"])


def write_branch_evidence(destination, unit_branches, branch_cases, matched_lines):
    with destination.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
        writer.writerow(("file", "line", "branch_index", "block", "fallthrough", "status", "candidate_integration_cases"))
        for location, line in sorted(unit_branches.items()):
            layout = branch_layout(line)
            ambiguous = any(block is None for block, _, _ in layout) or len(set(layout)) != len(layout)
            for index, branch in enumerate(line["branches"]):
                if branch["count"] > 0:
                    continue
                cases = sorted(branch_cases.get((location, index), ()))
                if ambiguous:
                    status = "ambiguous_layout"
                    cases = []
                elif location not in matched_lines:
                    status = "unmatched_layout"
                else:
                    status = "candidate_hit" if cases else "unobserved"
                writer.writerow((*location, index, branch.get("blockno"), branch["fallthrough"], status, ",".join(cases)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="coverage build with the integration binaries already built")
    parser.add_argument("unit_report", type=Path, help="gcovr JSON from the same build after running only unit tests")
    parser.add_argument("output", type=Path, help="new directory for the per-case profiles, logs and report")
    parser.add_argument("-j", "--jobs", type=int, default=1, help="maximum concurrent CTest cases")
    parser.add_argument("--match", help="optional CTest regex to select a subset of integration cases")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    build = args.build.resolve()
    if not any(build.rglob("*.gcno")):
        parser.error("build contains no GCC coverage notes")
    names = integration_tests(build, args.match)
    if not names:
        parser.error("no integration cases selected")
    unit_files = json.loads(args.unit_report.read_text(encoding="utf-8"))["files"]
    if not list(project_files(unit_files)):
        parser.error("unit report contains no project sources")
    output = args.output.resolve()
    try:
        output.mkdir(parents=True)
    except FileExistsError:
        parser.error("choose a new output directory to keep the profiles separate")
    directories = {name: output / f"{index:03d}-{quote(name, safe='')}" for index, name in enumerate(names, 1)}
    for directory in directories.values():
        directory.mkdir()

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        runs = {pool.submit(run_case, build, directory, name): name for name, directory in directories.items()}
        failures = [name for run, name in runs.items() if run.result() != 0]
    if failures:
        print("Failed integration cases:", ", ".join(failures))
        print("Logs:", output)
        return 1
    print(f"Passed integration cases: {len(names)}", flush=True)

    evidence = defaultdict(set)
    unit_branches = {(path, line["line_number"]): line
                     for path, lines in project_files(unit_files) for line in lines
                     if any(branch["count"] == 0 for branch in line["branches"])}
    branch_cases = defaultdict(set)
    matched_lines = set()
    # Convert one case at a time and give gcov its own directory for intermediate files.
    for name, directory in directories.items():
        for path, lines in project_files(read_case_files(build, directory)):
            for line in lines:
                location = (path, line["line_number"])
                if line["count"] > 0:
                    evidence[location].add(name)
                unit_line = unit_branches.get(location)
                if unit_line is None or line.get("gcovr/md5") != unit_line.get("gcovr/md5"):
                    continue
                if branch_layout(line) != branch_layout(unit_line):
                    continue
                matched_lines.add(location)
                for index, branch in enumerate(line["branches"]):
                    if branch["count"] > 0:
                        branch_cases[location, index].add(name)

    destination = output / "uncovered-with-integration-evidence.tsv"
    mapped, uncovered = write_evidence(destination, unit_files, evidence)
    print(f"Unit-missed lines observed in integration: {mapped}; unobserved by both: {uncovered}")
    print(destination)
    branch_destination = output / "branch-integration-candidates.tsv"
    write_branch_evidence(branch_destination, unit_branches, branch_cases, matched_lines)
    print(branch_destination)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
