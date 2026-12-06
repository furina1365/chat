#!/usr/bin/env python3
"""Verify inline topbar conversation rename UI and persistence against backend API."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import subprocess
import threading

HERE = Path(__file__).resolve().parent
SUITE = runpy.run_path(str(HERE / "test-sse-idle-timeout.py"))
HOST = SUITE["HOST"]


class SimpleModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        _ = self.rfile.read(int(self.headers["Content-Length"]))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(
            b'data: {"choices":[{"delta":{"content":"answer"}}]}\n\n'
            b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
            b'data: [DONE]\n\n'
        )
        self.wfile.flush()


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), SimpleModel) as server:
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def run_backend(name, binary, model, databases, chromium):
    try:
        with SUITE["chat_server"](binary, model, databases, serve_frontend=True) as chat:
            env = {
                **os.environ,
                "CHAT_TEST_SESSION_COOKIE": chat.cookie,
            }
            subprocess.run(
                ["node", HERE / "conversation-rename-browser.cjs", f"http://{HOST}:{chat.port}/", chromium],
                env=env, check=True, timeout=60,
            )
        print(f"PASS {name}/conversation-rename", flush=True)
        return 0
    except Exception as error:
        print(f"FAIL {name}/conversation-rename: {error}", flush=True)
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path, required=True)
    parser.add_argument("--proactor", type=Path, required=True)
    parser.add_argument("--chromium", required=True, help="path to Chromium executable")
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ("reactor", "proactor")}
    for name, binary in backends.items():
        try:
            result = subprocess.run([binary, "--network-backend"], capture_output=True, text=True, check=True, timeout=5)
        except (OSError, subprocess.SubprocessError):
            parser.error(f"cannot query the network backend of {binary}")
        if result.stdout.strip() != name:
            parser.error(f"--{name} expects a {name} binary, got {result.stdout.strip()!r}")

    with ExitStack() as stack, model_server() as model:
        databases = SUITE["start_databases"](stack)
        failures = 0
        for name, binary in backends.items():
            failures += run_backend(name, binary, model, databases, args.chromium)
    print(f"{2 - failures} passed, {failures} failed")
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
