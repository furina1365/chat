#!/usr/bin/env python3
"""Verify the unauthenticated public landing page and interactive demo in Chromium."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import runpy
import subprocess
import threading
import uuid

HERE = Path(__file__).resolve().parent
SUITE = runpy.run_path(str(HERE / "test-sse-idle-timeout.py"))
HOST = SUITE["HOST"]


class DummyModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        self.send_error(404)


def run_backend(name, binary, model, databases, chromium):
    try:
        with SUITE["chat_server"](binary, model, databases, serve_frontend=True) as chat:
            username = f"landing_{uuid.uuid4().hex[:12]}"
            password = "landing-page-regression-pw"
            chat.api("/api/auth/register", 201, {"username": username, "password": password})
            env = {
                **os.environ,
                "CHAT_LANDING_USER": username,
                "CHAT_LANDING_PASSWORD": password,
            }
            subprocess.run(
                ["node", HERE / "landing-page-browser.cjs", f"http://{HOST}:{chat.port}/", chromium],
                env=env, check=True, timeout=60,
            )
        print(f"PASS {name}/landing-page", flush=True)
        return 0
    except Exception as error:
        print(f"FAIL {name}/landing-page: {error}", flush=True)
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path, required=True)
    parser.add_argument("--proactor", type=Path, required=True)
    parser.add_argument("--chromium", required=True, help="path to Chromium executable")
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ("reactor", "proactor")}
    for name, binary in backends.items():
        result = subprocess.run([binary, "--network-backend"], capture_output=True, text=True, check=True, timeout=5)
        if result.stdout.strip() != name:
            parser.error(f"--{name} expects a {name} binary, got {result.stdout.strip()!r}")

    with ExitStack() as stack, ThreadingHTTPServer((HOST, 0), DummyModel) as model:
        thread = threading.Thread(target=model.serve_forever, daemon=True)
        thread.start()
        stack.callback(thread.join)
        stack.callback(model.shutdown)
        databases = SUITE["start_databases"](stack)
        failures = 0
        for name, binary in backends.items():
            failures += run_backend(name, binary, model, databases, args.chromium)
    print(f"{2 - failures} passed, {failures} failed")
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
