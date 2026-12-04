"""Start a real server, mock model and Feishu receiver for summary GoogleTests."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path

from tests.support.databases import start_databases
from tests.support import gtest
from tests.notify.webhook_fixture import NativeFixture, WebhookControl
from tests.support import http
from tests.support.notify import mock_feishu
from tests.support.registration import fixture


REPLY_CANARY = "SUMMARY_REPLY_DO_NOT_LEAK_4c7b"
API_KEY_CANARY = "sk-summary-secret-key-do-not-leak"


class MockModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b""
        payload = json.loads(raw.decode("utf-8"))
        model = payload.get("model", "")
        stream = bool(payload.get("stream", False))
        messages = payload.get("messages", [])
        prompt = messages[-1].get("content", "") if messages else ""

        if "fail-502" in prompt:
            body = json.dumps({"error": {"message": f"upstream error for {model}"}}).encode("utf-8")
            self.send_response(502)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if stream:
            chunk = json.dumps({
                "id": "chatcmpl-summary",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {"content": REPLY_CANARY}, "finish_reason": None}],
            })
            done_chunk = json.dumps({
                "id": "chatcmpl-summary",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
            })
            wire = f"data: {chunk}\n\ndata: {done_chunk}\n\ndata: [DONE]\n\n".encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(wire)))
            self.end_headers()
            self.wfile.write(wire)
            return

        body = json.dumps({
            "id": "chatcmpl-summary",
            "object": "chat.completion",
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": REPLY_CANARY},
                "finish_reason": "stop",
            }],
            "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
        }).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class SummaryFixture(NativeFixture):
    def __init__(self, server, databases, feishu, model_port):
        super().__init__(server, databases, feishu)
        self.model_port = model_port

    def configuration(self, command):
        settings = {
            "worker_threads": 2,
            "business_threads": 4,
            "business_queue_size": 64,
            "model_queue_size": 16,
            "enable_test_routes": True,
            **command.get("server", {}),
        }
        config = super().configuration({**command, "server": settings})
        config["mysql"]["pool_size"] = 4
        config["redis"]["pool_size"] = 4
        config["models"] = [
            {
                "provider": "mock",
                "api": "openai-completions",
                "base_url": f"http://{http.HOST}:{self.model_port}/v1",
                "model": name,
                "api_key": API_KEY_CANARY,
                "timeout_ms": 5000,
                "connect_timeout_ms": 2000,
            }
            for name in command.get("models") or ["m01"]
        ]
        return config

    def execute(self, command):
        if command["action"] == "stop":
            child = self.child
            result = super().execute(command)
            result["exit_code"] = child.returncode if child is not None else None
            return result
        return super().execute(command)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--backend", choices=("reactor", "proactor"), required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(fixture(ThreadingHTTPServer((http.HOST, 0), MockModelHandler)))
        feishu = stack.enter_context(mock_feishu())
        control = stack.enter_context(fixture(ThreadingHTTPServer((http.HOST, 0), WebhookControl)))
        control.control = SummaryFixture(args.server.resolve(), databases, feishu, model.server_port)
        stack.callback(control.control.close)
        env = {
            **os.environ,
            "CHAT_TEST_NOTIFY_CONTROL_PORT": str(control.server_port),
            "CHAT_TEST_NOTIFY_FEISHU_PORT": str(feishu.port),
            "CHAT_TEST_NOTIFY_BACKEND": args.backend,
        }
        return gtest.run([args.tests.resolve()], env=env, timeout=120).returncode


if __name__ == "__main__":
    raise SystemExit(main())
