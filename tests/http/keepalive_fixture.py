"""Run the HTTP keep-alive tests with isolated storage and a loopback model."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path

from tests.support import gtest, http, quota
from tests.support.databases import start_databases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("test", type=Path)
    parser.add_argument("filter")
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(quota.model_server())
        chat = stack.enter_context(http.chat_server(
            args.server.resolve(), model, databases, server_options={"enable_test_routes": True},
            models=[http.model_config("fixture", model.server_port, 10)], serve_frontend=True))
        env = {**os.environ, "CHAT_TEST_PORT": str(chat.port), "CHAT_TEST_COOKIE": chat.cookie}
        return gtest.run([args.test.resolve(), f"--gtest_filter={args.filter}"], env=env, timeout=100).returncode


if __name__ == "__main__":
    raise SystemExit(main())
