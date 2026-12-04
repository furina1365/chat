"""Provide an isolated chat server and recording model endpoint for GoogleTest."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import tempfile
import threading

from tests.support import gtest
from tests.support.http import HOST, chat_server, model_config
from tests.support.databases import start_databases


ERRORS = {
    "openai-code": (400, {"error": {
        "message": "This model's maximum context length is 128000 tokens.", "type": "invalid_request_error",
        "param": "messages", "code": "context_length_exceeded"}}),
    "deepseek-message": (400, {"error": {
        "message": "This model's maximum context length is 131072 tokens. However, you requested 140000 tokens "
                   "(132000 in the messages, 8000 in the completion). Please reduce the length of the messages "
                   "or completion.", "type": "invalid_request_error", "param": None,
        "code": "invalid_request_error"}}),
    "responses-window": (400, {"error": {
        "message": "Your input exceeds the context window of this model. Please adjust your input and try again.",
        "type": "invalid_request_error", "param": "input", "code": "context_length_exceeded"}}),
    "anthropic-prompt": (400, {"type": "error", "error": {
        "type": "invalid_request_error", "message": "prompt is too long: 210000 tokens > 200000 maximum"}}),
    "payload-too-large": (413, {"error": {"message": "Request Entity Too Large"}}),
    "other-bad-request": (400, {"error": {"message": "Invalid value for temperature.",
                                         "type": "invalid_request_error"}}),
    "server-error": (500, {"error": {"message": "context length bookkeeping failed"}}),
}


class Upstream(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        with self.server.capture_lock, self.server.calls.open("a", encoding="utf-8") as output:
            print(json.dumps(payload), file=output)

        prompt = payload["messages"][-1]["content"]
        reply = "short reply" if prompt.startswith("short follow-up") else "mock reply"
        content_type = "application/json"
        if prompt in ERRORS:
            status, error = ERRORS[prompt]
            body = json.dumps(error).encode()
        elif payload["stream"]:
            status = 200
            content_type = "text/event-stream"
            delta = {"choices": [{"delta": {"content": reply}, "finish_reason": "stop"}]}
            body = f"data: {json.dumps(delta)}\n\ndata: [DONE]\n\n".encode()
        else:
            status = 200
            body = json.dumps({"choices": [{"message": {"content": reply}, "finish_reason": "stop"}]}).encode()

        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def models(port):
    return [
        {**model_config(name, port, 5), "provider": provider, "api": api}
        for provider, name, api in (
            ("local-test", "long-timeout", "openai-completions"),
            ("deepseek", "deepseek-flash", "openai-completions"),
            ("deepseek", "deepseek-v4-pro", "openai-completions"),
            ("deepseek", "deepseek-v4-flash", "openai-completions"),
            ("deepseek", "deepseek-reasoner", "openai-completions"),
            ("deepseek", "deepseek-v4-flash-vision-exp", "openai-responses"),
            ("local", "deepseek-flash", "openai-completions"),
        )
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a test executable is required")

    with ExitStack() as stack:
        databases = start_databases(stack)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-model-api-")))
        upstream = stack.enter_context(ThreadingHTTPServer((HOST, 0), Upstream))
        upstream.calls = root / "calls.jsonl"
        upstream.calls.touch()
        upstream.capture_lock = threading.Lock()
        thread = threading.Thread(target=upstream.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        stack.callback(thread.join)
        stack.callback(upstream.shutdown)
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases,
                                               models=models(upstream.server_port)))
        env = {**os.environ, "CHAT_TEST_PORT": str(chat.port), "CHAT_TEST_MODEL_CALLS": str(upstream.calls)}
        return gtest.run(args.command, env=env, timeout=110).returncode


if __name__ == "__main__":
    raise SystemExit(main())
