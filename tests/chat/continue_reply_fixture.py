"""Run native and browser tests against the continuation model and isolated Chat."""

import argparse
from collections import defaultdict
from contextlib import ExitStack, contextmanager
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading
import time
from urllib.parse import parse_qs, urlsplit

from tests.support import gtest
from tests.support import first_output as FIRST
from tests.support import http as SUITE
from tests.support.databases import HOST, start_databases


TEXT_CAP = 4 * 1024 * 1024
WHITESPACE = " \n\t\u3000"


class Model(FIRST.Model):
    def do_GET(self):
        path = urlsplit(self.path)
        question = parse_qs(path.query).get("question", [""])[0]
        if path.path != "/fixture/calls" or not question:
            self.send_error(404)
            return
        with self.server.calls_lock:
            calls = list(self.server.calls.get(question, []))
        wire = json.dumps(calls).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/fixture/gate":
            question = data.get("question", "")
            phase = data.get("phase", "")
            if not question.startswith("stale:") or phase not in ("release-old", "finish-new"):
                self.send_error(400)
                return
            self.server.gates[question, phase].set()
            self.send_response(204)
            self.end_headers()
            return
        messages = data["messages"]
        continuation = messages[-1].get("prefix", False)
        question = messages[-2 if continuation else -1]["content"]
        case = question.partition(":")[0]
        with self.server.calls_lock:
            self.server.calls[question].append((self.path, data))
            attempt = len(self.server.calls[question])
        try:
            if case == "mounted-prefix" and self.path != (
                    "/deepseek/beta/chat/completions" if continuation else "/deepseek/v1/chat/completions"):
                return self.http_error(404, "The configured DeepSeek proxy mount is required.")
            if continuation:
                rejection = "This model does not support reasoning_content in the assistant prefix."
                if case == "reasoning-rejected":
                    return self.http_error(422, rejection)
                if case == "reasoning-retry" and attempt == 2:
                    return self.http_error(503, rejection)
                if case == "reasoning-retry" and attempt == 3:
                    return self.http_error(400, "reasoning_content must be a string.")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            if case in ("reasoning-only", "reasoning-retry", "reasoning-interrupted") and continuation:
                self.delta({"reasoning_content": " followed by more thought"})
                self.delta({"content": "The answer"})
                self.end_stream("stop")
            elif case == "reasoning-whitespace":
                if continuation:
                    self.delta({"content": " 最终回答 "})
                    self.end_stream("stop")
                else:
                    self.delta({"reasoning_content": "First thought"})
                    self.delta({"content": WHITESPACE})
                    self.end_stream("length")
            elif case.startswith("reasoning-") and attempt == 1:
                self.delta({"reasoning_content": "First thought"})
                if case == "reasoning-interrupted":
                    self.wait_for_disconnect()
                else:
                    self.end_stream("length")
            elif data["model"] == "ordinary-model":
                self.delta({"content": "sibling"})
                self.end_stream("length")
            elif question.startswith("follow-up:"):
                self.delta({"content": "follow-up answer"})
                self.end_stream("stop")
            elif case == "large-history":
                text = ("b" if continuation else "a") * (130 * 1024)
                self.delta({"content": text})
                self.end_stream("stop" if continuation else "length")
            elif case == "accumulated-limit" and not continuation:
                self.delta({"content": "Before"})
                remaining = TEXT_CAP - len("Before") - 10
                while remaining:
                    size = min(remaining, 128 * 1024)
                    self.delta({"reasoning_content": "r" * size})
                    remaining -= size
                self.end_stream("length")
            elif case == "accumulated-limit":
                self.delta({"reasoning_content": "1234"})
                self.delta({"content": "abcdef"})
                self.delta({"content": "over limit"})
            elif continuation:
                if case == "repeat" and attempt == 3:
                    self.send('{"error":{"message":"mock failure"}}')
                elif case == "repeat" and attempt == 2:
                    self.delta({"content": " again"})
                    self.end_stream("length")
                elif case == "disconnect" and attempt == 2:
                    self.delta({"content": " joined"})
                    self.wait_for_disconnect()
                elif case == "stale":
                    self.delta({"content": " fresh"})
                    self.wait_for_release(question, "finish-new")
                    self.end_stream("stop")
                else:
                    self.delta({"content": " after"})
                    self.end_stream("stop")
            else:
                self.delta({"reasoning_content": "thought"})
                if case == "stale":
                    # Let the second fragment pass the normal progress-save cadence.
                    time.sleep(0.3)
                self.delta({"content": "Before"})
                if case in ("disconnect", "browser-disconnect"):
                    self.wait_for_disconnect()
                elif case == "stale":
                    self.wait_for_release(question, "release-old")
                    self.delta({"content": " late"})
                    self.end_stream("stop")
                elif case == "upstream-close":
                    return
                else:
                    self.end_stream("length")
        except (BrokenPipeError, ConnectionResetError):
            pass

    def http_error(self, status, message):
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps({"error": {"message": message}}).encode())

    def wait_for_release(self, question, phase):
        while not self.server.stopping.is_set() and not self.server.gates[question, phase].wait(0.05):
            pass


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as server:
        server.stopping = threading.Event()
        server.calls = defaultdict(list)
        server.gates = defaultdict(threading.Event)
        server.calls_lock = threading.Lock()
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.stopping.set()
            server.shutdown()
            thread.join()


def chat_peer(binary, model, databases, base_path="/v1", *, serve_frontend=False):
    models = [
        {"provider": provider, "model": name, "api": "openai-completions", "api_key": "local-test",
         "base_url": f"http://{HOST}:{model.server_port}{base_path}"}
        for provider, name in (("deepseek", "deepseek-flash"), ("ordinary", "ordinary-model"))
    ]
    return SUITE.chat_server(binary, model, databases, models=models, server_options={"generation_lease_ms": 1200},
                            serve_frontend=serve_frontend)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--chromium", type=Path, help="run the browser continuation scenario")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if bool(args.chromium) == bool(args.command):
        parser.error("provide --chromium or a test executable")

    binary = args.server.resolve()
    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(model_server())
        primary = stack.enter_context(chat_peer(binary, model, databases, serve_frontend=args.chromium is not None))
        if args.chromium:
            browser = Path(__file__).with_name("interrupted-reply-browser.cjs")
            env = {**os.environ, "CHAT_TEST_SESSION_COOKIE": primary.cookie}
            return subprocess.run(["node", browser, f"http://{HOST}:{primary.port}/", args.chromium],
                                  env=env, timeout=45).returncode

        second = stack.enter_context(chat_peer(binary, model, databases))
        mounted = stack.enter_context(chat_peer(binary, model, databases, "/deepseek/v1"))
        env = {
            **os.environ,
            "CHAT_TEST_PORT": str(primary.port),
            "CHAT_TEST_SESSION_COOKIE": primary.cookie,
            "CHAT_TEST_PRIMARY_PID": str(primary.process.pid),
            "CHAT_TEST_SECOND_PORT": str(second.port),
            "CHAT_TEST_MOUNTED_PORT": str(mounted.port),
            "CHAT_TEST_MOUNTED_COOKIE": mounted.cookie,
            "CHAT_TEST_MODEL_PORT": str(model.server_port),
        }
        return gtest.run(args.command, env=env, timeout=150).returncode


if __name__ == "__main__":
    raise SystemExit(main())
