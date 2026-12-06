"""Run Library capacity and retention tests with small, isolated limits."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import tempfile

from tests.support import gtest, http
from tests.support.databases import HOST, start_databases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("test", type=Path)
    args = parser.parse_args()

    with ExitStack() as stack:
        databases = start_databases(stack)
        config = http.server_config(databases, pool_size=4)
        config["server"].update(host=HOST, io_threads=2, worker_threads=2, business_threads=4)
        config["auth"]["secure_cookie"] = False
        config["models"] = [http.model_config("fixture", 1, 5)]
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-library-tests-")))
        config_file = root / "config.json"
        storage = str(root / "payloads")
        suites = ((86400, "LibraryLimits"), (0, "LibraryLongRetention"), (2, "LibraryScheduledRetention"))
        for retention, suite in suites:
            config["library"] = {
                "account_quota_mib": 1, "site_quota_mib": 1, "retention_seconds": retention, "share_ttl_seconds": 3,
                "storage_dir": storage,
            }
            config_file.write_text(json.dumps(config), encoding="utf-8")
            with http.server_process(args.server.resolve(), config) as (port, process, _):
                http.wait_for_listener(port, process)
                env = {**os.environ, "CHAT_TEST_PORT": str(port), "CHAT_TEST_CONFIG": str(config_file),
                       "CHAT_TEST_STORAGE_DIR": storage}
                gtest.run([str(args.test.resolve()), f"--gtest_filter={suite}.*"], env=env, timeout=40, check=True)


if __name__ == "__main__":
    main()
