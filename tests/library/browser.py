"""Exercise Library in a signed-in desktop and a mobile Chromium context."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import uuid

from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server
from tests.support.quota import model_server


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--chromium", type=Path, required=True)
    args = parser.parse_args()

    password = "library browser regression password"
    first, second = [f"library_{uuid.uuid4().hex[:12]}" for _ in range(2)]
    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(model_server())
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases, serve_frontend=True))
        chat.cookie = ""
        for username in (first, second):
            chat.api("/api/auth/register", 201, {"username": username, "password": password})
        env = dict(os.environ, CHAT_LIBRARY_FIRST_ACCOUNT=first, CHAT_LIBRARY_SECOND_ACCOUNT=second,
                   CHAT_LIBRARY_PASSWORD=password)
        browser = Path(__file__).with_name("library-browser.cjs")
        return subprocess.run(["node", browser, f"http://{HOST}:{chat.port}/", args.chromium],
                              env=env, timeout=90).returncode


if __name__ == "__main__":
    raise SystemExit(main())
