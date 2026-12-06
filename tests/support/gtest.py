"""Run native tests and fail if their fixture selects no GoogleTest cases."""

import os
import subprocess
import sys


def list_tests(command, *, env):
    result = subprocess.run([*command, "--gtest_list_tests"], env=env, timeout=10,
                            check=True, text=True, stdout=subprocess.PIPE)
    tests = set()
    suite = ""
    for line in result.stdout.splitlines():
        name = line.split("#", 1)[0].strip()
        if line.startswith("  ") and suite and name:
            tests.add(suite + name)
        elif name.endswith("."):
            suite = name
    return tests


def run(command, *, env, timeout, check=False, capture_output=False, text=False):
    if not list_tests(command, env=env):
        raise RuntimeError(f"GoogleTest selected no cases for {command[0]!s}: {command[1:]!r}")
    return subprocess.run(command, env=env, timeout=timeout, check=check,
                          capture_output=capture_output, text=text)


if __name__ == "__main__":
    raise SystemExit(run(sys.argv[1:], env=os.environ, timeout=30).returncode)
