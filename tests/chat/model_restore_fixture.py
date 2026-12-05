"""Serve Chat with the recording model used by API and browser regressions."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import threading

from tests.support import gtest
from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server


PRIMARY_MODELS = (
    ("alpha", "default-plain", "openai-completions"),
    ("openai", "gpt-alt", "openai-completions"),
    ("deepseek", "deepseek-v4-pro", "openai-completions"),
    ("deepseek", "deepseek-v4-flash", "openai-completions"),
)


class MockUpstream(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path != "/fixture/call-count":
            self.send_error(404)
            return
        with self.server.lock:
            count = len(self.server.calls)
        wire = json.dumps({"count": count}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        if self.path == "/control/release-slow":
            self.server.slow_release.set()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", "11")
            self.end_headers()
            self.wfile.write(b'{"ok":true}')
            return

        if self.path == "/fixture/legacy-reply":
            message_id = json.loads(body).get("message_id")
            if type(message_id) is not int or not 0 < message_id < 2**64:
                self.send_error(400)
                return
            self.server.databases.mysql(
                "UPDATE messages SET model_provider=NULL, model_name=NULL, reasoning_effort=NULL "
                f"WHERE id={message_id};"
            )
            self.send_response(204)
            self.end_headers()
            return

        if self.path not in ("/v1/chat/completions", "/v1/responses"):
            self.send_error(404)
            return

        payload = json.loads(body)
        if self.path == "/v1/chat/completions":
            last_user = next(
                (m["content"] for m in reversed(payload.get("messages", [])) if m.get("role") == "user"),
                "",
            )
        else:
            inputs = payload.get("input", [])
            last_user = ""
            for item in reversed(inputs):
                if isinstance(item, dict) and item.get("role") == "user":
                    content = item.get("content", "")
                    if isinstance(content, str):
                        last_user = content
                        break
                    if isinstance(content, list):
                        last_user = "".join(part.get("text", "") for part in content if isinstance(part, dict))
                        break

        record = {
            "path": self.path,
            "model": payload.get("model"),
            "reasoning_effort": payload.get("reasoning_effort"),
            "last_user": last_user,
        }
        with self.server.lock:
            self.server.calls.append(record)

        if "trigger-fail" in last_user:
            error_body = b'{"error":{"message":"simulated upstream failure"}}'
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(error_body)))
            self.end_headers()
            self.wfile.write(error_body)
            return

        if "fail-once" in last_user and payload.get("model") == "deepseek-v4-pro":
            should_fail = False
            with self.server.lock:
                if last_user not in self.server.failed_once:
                    self.server.failed_once.add(last_user)
                    should_fail = True
            if should_fail:
                error_body = b'{"error":{"message":"simulated transient failure"}}'
                self.send_response(500)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(error_body)))
                self.end_headers()
                self.wfile.write(error_body)
                return

        effort_tag = payload.get("reasoning_effort") or "none"
        if last_user in ("assistant-boundary-a", "assistant-boundary-b"):
            reply_text = last_user[-1] * (2 * 1024 * 1024)
        else:
            reply_text = f"reply[{payload.get('model')}|{effort_tag}]: {last_user}"
        stream = bool(payload.get("stream"))

        if not stream:
            if self.path == "/v1/chat/completions":
                reply = json.dumps({
                    "choices": [{"message": {"content": reply_text}, "finish_reason": "stop"}]
                }).encode()
            else:
                reply = json.dumps({
                    "status": "completed",
                    "output": [{"type": "message", "content": [{"type": "output_text", "text": reply_text}]}],
                }).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(reply)))
            self.end_headers()
            self.wfile.write(reply)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            if self.path == "/v1/chat/completions":
                if "slow-generate" in last_user:
                    self.wfile.write(
                        f'data: {json.dumps({"choices": [{"delta": {"content": "working..."}}]})}\n\n'.encode()
                    )
                    self.wfile.flush()
                    self.server.slow_started.set()
                    self.server.slow_release.wait(timeout=20)
                self.wfile.write(
                    f'data: {json.dumps({"choices": [{"delta": {"content": reply_text}, "finish_reason": "stop"}]})}\n\n'.encode()
                )
                self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()
            else:
                self.wfile.write(
                    f'event: response.output_text.delta\ndata: {json.dumps({"type": "response.output_text.delta", "delta": reply_text})}\n\n'.encode()
                )
                self.wfile.write(
                    f'event: response.completed\ndata: {json.dumps({"type": "response.completed", "response": {"status": "completed"}})}\n\n'.encode()
                )
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass


def make_models(upstream_port, specs):
    return [
        {
            "provider": provider,
            "model": model,
            "api": api,
            "base_url": f"http://{HOST}:{upstream_port}/v1",
            "api_key": "model-restore-regression",
        }
        for provider, model, api in specs
    ]


@contextmanager
def upstream_server(databases):
    with ThreadingHTTPServer((HOST, 0), MockUpstream) as upstream:
        upstream.databases = databases
        upstream.lock = threading.Lock()
        upstream.calls = []
        upstream.failed_once = set()
        upstream.slow_started = threading.Event()
        upstream.slow_release = threading.Event()
        thread = threading.Thread(target=upstream.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield upstream
        finally:
            upstream.slow_release.set()
            upstream.shutdown()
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
        upstream = stack.enter_context(upstream_server(databases))
        models = make_models(upstream.server_port, PRIMARY_MODELS)
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases, models=models))
        env = {
            **os.environ,
            "CHAT_TEST_PORT": str(chat.port),
            "CHAT_TEST_SESSION_COOKIE": chat.cookie,
            "CHAT_TEST_MODEL_PORT": str(upstream.server_port),
        }
        return gtest.run(args.command, env=env, timeout=100).returncode


if __name__ == "__main__":
    raise SystemExit(main())
