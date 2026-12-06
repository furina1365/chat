"""Provide an isolated model and backend for response size tests."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading

from tests.support import gtest
from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server, require


MIB = 1024 * 1024
DONE = b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n'
REASONING_PART = "思" * 21845 + "."  # Exactly 64 KiB of UTF-8.
CONTENT_PART = "a" * 65536
REFUSAL = b'data: {"choices":[{"delta":{},"finish_reason":"content_filter"}]}\n\ndata: [DONE]\n\n'


def delta(**text):
    return event({"choices": [{"delta": text}]})


def event(data):
    return b"data: " + json.dumps(data, ensure_ascii=False).encode() + b"\n\n"


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        case = request["messages"][-1]["content"]
        require(self.path == "/v1/chat/completions", "unexpected model endpoint")
        if not request["stream"]:
            require(case in {"json-limit", "json-within-limit"}, "unexpected JSON model request")
            self.json_reply(1024 if case == "json-limit" else 0)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            if case == "many-small-events":
                payload = event({"choices": [{"delta": {"content": "a"}}], "metadata": "." * 4096})
                for _ in range(1024):
                    self.wfile.write(payload)
                self.wfile.write(DONE)
            elif case == "raw-limit":
                # One upstream write crosses the cap after a complete delta.
                self.wfile.write(delta(content="accepted") + (b":" + b"." * 98 + b"\n") * 8
                                 + delta(content="outside budget") + DONE)
            elif case == "event-limit":
                self.wfile.write(delta(content="accepted") + delta(reasoning_content="also accepted"))
                # The accumulated event exceeds the cap, though each line fits.
                self.wfile.write(b'event: message\ndata: {"metadata": ["' + b"a" * 130 + b'",\n'
                                 b'data: "' + b"b" * 130 + b'"],\n'
                                 b'data: "choices":[{"delta":{"content":"outside budget"}}]}\n\n' + DONE)
            elif case == "text-limit":
                for key, text in (("reasoning_content", REASONING_PART), ("content", CONTENT_PART)):
                    payload = delta(**{key: text})
                    for _ in range(32):
                        self.wfile.write(payload)
                self.wfile.write(delta(content="界") + DONE)
            elif case == "refusal-at-text-limit":
                payload = delta(reasoning_content=REASONING_PART)
                for _ in range(64):
                    self.wfile.write(payload)
                self.wfile.write(REFUSAL)
            elif case == "refusal-with-body":
                self.wfile.write(delta(content="模型提供的拒答说明。") + REFUSAL)
            else:
                raise ValueError(f"unknown test case: {case}")
        except (BrokenPipeError, ConnectionResetError):
            pass

    def json_reply(self, padding):
        body = json.dumps({"choices": [{"message": {"content": "reply"}, "finish_reason": "stop"}],
                           "metadata": "." * padding}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as server:
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


CASES = {
    "many-small-events": ({"max_response_bytes": 4 * MIB}, "ManySmallEvents"),
    "raw-limit": ({"max_stream_bytes": 512}, "RawByteLimit"),
    "event-limit": ({"max_sse_event_bytes": 256}, "EventByteLimit"),
    "text-limit": ({}, "CombinedTextLimit"),
    "refusal-at-text-limit": ({}, "RefusalAtTextLimit"),
    "json-limit": ({"max_response_bytes": 1024, "max_stream_bytes": 64, "max_sse_event_bytes": 64}, "JsonByteLimit"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--case", action="append", choices=CASES)
    parser.add_argument("--chromium", type=Path, help="run Playwright against the refusal fixture")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if bool(args.command) == bool(args.chromium):
        parser.error("provide either a test executable or --chromium")
    if args.chromium and args.case:
        parser.error("--case selects native tests only")
    cases = ("refusal-at-text-limit",) if args.chromium else args.case or CASES

    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(model_server())
        failures = 0
        for case in cases:
            config, test = CASES[case]
            with chat_server(args.server.resolve(), upstream, databases, model_options=config,
                             serve_frontend=bool(args.chromium)) as chat:
                env = {**os.environ, "CHAT_TEST_PORT": str(chat.port), "CHAT_TEST_SESSION_COOKIE": chat.cookie}
                if args.chromium:
                    command = ["node", Path(__file__).with_name("stream-size-limits-browser.cjs"),
                               f"http://{HOST}:{chat.port}/", args.chromium]
                else:
                    command = [*args.command, f"--gtest_filter=StreamSizeLimits.{test}"]
                run = subprocess.run if args.chromium else gtest.run
                failures += run(command, env=env, timeout=60).returncode != 0
        return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
