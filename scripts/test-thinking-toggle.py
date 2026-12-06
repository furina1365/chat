#!/usr/bin/env python3
"""Verify thinking block expand/collapse during live streaming and polling in Chromium."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import subprocess
import threading
import time

HERE = Path(__file__).resolve().parent
SUITE = runpy.run_path(str(HERE / "test-sse-idle-timeout.py"))
HOST = SUITE["HOST"]


def sse_delta(**fields):
    return b"data: " + json.dumps({"choices": [{"delta": fields}]}, ensure_ascii=False).encode() + b"\n\n"


DONE_EVENTS = b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n'


class ThinkingModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path.startswith("/control/"):
            gate_name = self.path.removeprefix("/control/")
            gate = self.server.gates.get(gate_name)
            if gate is None:
                self.send_error(404)
                return
            gate.set()
            body = b'{"ok":true}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return

        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        case = request["messages"][-1]["content"]
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def write(payload):
            self.wfile.write(payload)
            self.wfile.flush()

        try:
            if case == "stream-thinking-click":
                gate = self.server.gates["release-body"]
                for i in range(400):
                    write(sse_delta(reasoning_content=f"Reasoning step {i}: verifying stream stability.\n\n"))
                    if gate.wait(0.016):
                        break
                for i in range(8):
                    write(sse_delta(content=f"Answer chunk {i}. "))
                    time.sleep(0.016)
                write(DONE_EVENTS)
            elif case == "stream-body-click":
                gate = self.server.gates["release-done"]
                for i in range(10):
                    write(sse_delta(reasoning_content=f"Pre-answer reasoning {i}.\n"))
                for i in range(400):
                    write(sse_delta(content=f"Body chunk {i}. "))
                    if gate.wait(0.016):
                        break
                write(DONE_EVENTS)
            elif case == "mid-think-open-overflow":
                gate = self.server.gates["release-mid-open"]
                for i in range(40):
                    write(sse_delta(reasoning_content=f"Pre-open reasoning paragraph {i}: overflowing collapsed box.\n\n"))
                for i in range(400):
                    write(sse_delta(reasoning_content=f"Continued reasoning {i}.\n\n"))
                    if gate.wait(0.02):
                        break
                write(sse_delta(content="Final answer after overflow."))
                write(DONE_EVENTS)
            elif case == "poll-thinking-keep-open":
                gate = self.server.gates["release-poll"]
                for i in range(25):
                    write(sse_delta(reasoning_content=f"Polled initial reasoning {i}.\n\n"))
                for i in range(120):
                    write(sse_delta(reasoning_content=f"Polled reasoning step {i}.\n\n"))
                    if gate.wait(0.15):
                        break
                write(sse_delta(content="Polled final answer."))
                write(DONE_EVENTS)
            else:
                raise ValueError(f"unknown thinking test case: {case}")
        except (BrokenPipeError, ConnectionResetError):
            pass


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), ThinkingModel) as server:
        server.gates = {
            "release-body": threading.Event(),
            "release-done": threading.Event(),
            "release-mid-open": threading.Event(),
            "release-poll": threading.Event(),
        }
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            for gate in server.gates.values():
                gate.set()
            server.shutdown()
            thread.join()


def run_backend(name, binary, model, databases, chromium):
    for gate in model.gates.values():
        gate.clear()
    try:
        model_opts = {"timeout_ms": 30000, "stream_idle_timeout_ms": 15000}
        with SUITE["chat_server"](binary, model, databases, model_options=model_opts, serve_frontend=True) as chat:
            env = {
                **os.environ,
                "CHAT_TEST_SESSION_COOKIE": chat.cookie,
                "CHAT_UPSTREAM_CONTROL_URL": f"http://{HOST}:{model.server_port}",
            }
            subprocess.run(
                ["node", HERE / "thinking-toggle-browser.cjs", f"http://{HOST}:{chat.port}/", chromium],
                env=env, check=True, timeout=60,
            )
        print(f"PASS {name}/thinking-toggle", flush=True)
        return 0
    except Exception as error:
        print(f"FAIL {name}/thinking-toggle: {error}", flush=True)
        return 1
    finally:
        for gate in model.gates.values():
            gate.set()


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
