"""Run native tests and fail if their fixture selects no GoogleTest cases."""

import os
import subprocess
import sys


def run(command, *, env, timeout, check=False, capture_output=False, text=False):
    selected = subprocess.run([*command, "--gtest_list_tests"], env=env, timeout=10,
                              check=True, text=True, stdout=subprocess.PIPE)
    if not any(line.startswith("  ") and line.strip() for line in selected.stdout.splitlines()):
        raise RuntimeError(f"GoogleTest selected no cases for {command[0]!s}: {command[1:]!r}")
    return subprocess.run(command, env=env, timeout=timeout, check=check,
                          capture_output=capture_output, text=text)


if __name__ == "__main__":
    raise SystemExit(run(sys.argv[1:], env=os.environ, timeout=30).returncode)
