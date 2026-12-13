"""Run the production Qt window against an isolated Chat server and a local model."""

from contextlib import ExitStack
import argparse
import os
from pathlib import Path
import secrets
import subprocess
import tempfile

from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server
from tests.support.quota import model_server


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("--test", required=True, type=Path)
    args = parser.parse_args()

    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(model_server())
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases, serve_frontend=True))
        password = secrets.token_hex(16)
        chat.cookie = ""
        chat.api("/api/auth/register", 201, {"username": "qt_desktop", "password": password})

        home = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-qt-live-")))
        env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / "config"),
                   XDG_CACHE_HOME=str(home / "cache"), XDG_DATA_HOME=str(home / "data"),
                   CHAT_QT_TEST_ORIGIN=f"http://{HOST}:{chat.port}", CHAT_QT_TEST_PASSWORD=password)
        subprocess.run([args.test.resolve()], env=env, cwd=home, timeout=90, check=True)
        assert upstream.calls == {"Qt live question": 1}, "the client must send the question exactly once"


if __name__ == "__main__":
    main()
