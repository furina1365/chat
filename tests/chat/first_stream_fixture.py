"""Serve the deterministic first-output model for native HTTP tests."""

import argparse
from collections import Counter
from contextlib import ExitStack, contextmanager
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import threading

from tests.support import gtest
from tests.support.databases import HOST, start_databases
from tests.support.first_output import Model
from tests.support.http import chat_server


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as server:
        server.stopping = threading.Event()
        server.calls = Counter()
        server.calls_lock = threading.Lock()
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.stopping.set()
            server.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a test executable is required")

    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(model_server())
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases))
        env = {**os.environ, "CHAT_TEST_PORT": str(chat.port), "CHAT_TEST_SESSION_COOKIE": chat.cookie}
        return gtest.run(args.command, env=env, timeout=100).returncode


if __name__ == "__main__":
    raise SystemExit(main())
