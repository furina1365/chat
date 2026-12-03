#!/usr/bin/env python3
"""Verify that upstream context-window rejections report an over-long conversation."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import runpy
import subprocess
import threading
import uuid


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
HOST = SUITE["HOST"]
require = SUITE["require"]
TOO_LONG = "对话内容超过模型上下文长度，请缩短本次输入，或新建对话继续。"
TOO_LARGE = "模型服务拒绝了过大的请求，请缩短输入后重试。"
GENERIC = "模型服务暂时不可用，请稍后重试。"

# Error bodies as returned by the respective upstreams for an over-long prompt.
REJECTIONS = {
    "openai-code": (400, {"error": {
        "message": "This model's maximum context length is 128000 tokens.", "type": "invalid_request_error",
        "param": "messages", "code": "context_length_exceeded"}}),
    "deepseek-message": (400, {"error": {
        "message": "This model's maximum context length is 131072 tokens. However, you requested 140000 tokens "
                   "(132000 in the messages, 8000 in the completion). Please reduce the length of the messages "
                   "or completion.", "type": "invalid_request_error", "param": None, "code": "invalid_request_error"}}),
    "responses-window": (400, {"error": {
        "message": "Your input exceeds the context window of this model. Please adjust your input and try again.",
        "type": "invalid_request_error", "param": "input", "code": "context_length_exceeded"}}),
    "anthropic-prompt": (400, {"type": "error", "error": {
        "type": "invalid_request_error", "message": "prompt is too long: 210000 tokens > 200000 maximum"}}),
    "payload-too-large": (413, {"error": {"message": "Request Entity Too Large"}}),
    "other-bad-request": (400, {"error": {"message": "Invalid value for temperature.", "type": "invalid_request_error"}}),
    "server-error": (500, {"error": {"message": "context length bookkeeping failed"}}),
}


EXPECTED = {
    "openai-code": ("context_length_exceeded", TOO_LONG),
    "deepseek-message": ("context_length_exceeded", TOO_LONG),
    "responses-window": ("context_length_exceeded", TOO_LONG),
    "anthropic-prompt": ("context_length_exceeded", TOO_LONG),
    # A byte limit on the request body says nothing about the model's context window.
    "payload-too-large": ("generation_failed", TOO_LARGE),
    "other-bad-request": ("generation_failed", GENERIC),
    "server-error": ("generation_failed", GENERIC),
}
SEEN = []


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        question = request["messages"][-1]["content"]
        if question not in REJECTIONS:
            SEEN.append([message["content"] for message in request["messages"]])
            status, payload = 200, {"choices": [{"message": {"content": "short reply"}, "finish_reason": "stop"}]}
        else:
            status, payload = REJECTIONS[question]
        body = json.dumps(payload).encode()
        self.send_response(status)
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


def saved_reply(chat, conversation):
    data, _ = chat.api(f"/api/conversation?id={conversation}", 200)
    require(data["conversation"]["active_message_id"] is None, "generation slot was not released")
    reply = data["messages"][-1]
    require(reply["role"] == "assistant" and reply["state"] == "failed", f"unexpected saved reply {reply}")
    return reply


def check_stream(chat, case, code, message):
    with chat.stream(case) as (conversation, _, wire, started):
        events = [(frame["event"], json.loads(frame["data"]))
                  for _, frame in SUITE["frames"](wire, started) if "event" in frame]
    require([kind for kind, _ in events] == ["meta", "error"], f"{case}: unexpected events {events}")
    require(events[-1][1] == {"code": code, "error": message}, f"{case}: wrong error event {events[-1][1]}")
    reply = saved_reply(chat, conversation)
    require(reply["error"] == message, f"{case}: wrong saved error {reply['error']!r}")


def check_json(chat, case, code, message):
    data, _ = chat.api("/api/conversations", 201, {"title": case})
    conversation = data["conversation"]["id"]
    result, _ = chat.api("/api/chat", 502, {
        "conversation_id": conversation, "request_id": uuid.uuid4().hex,
        "provider": "local-test", "model": "long-timeout", "stream": False, "content": case,
    })
    require(result == {"code": code, "error": message}, f"{case}: wrong JSON error {result}")
    require(saved_reply(chat, conversation)["error"] == message, f"{case}: wrong saved JSON error")


def check_recovery(chat):
    # A shorter follow-up in the same conversation leaves out the rejected question.
    data, _ = chat.api("/api/conversations", 201, {"title": "recovery"})
    conversation = data["conversation"]["id"]
    body = {"conversation_id": conversation, "provider": "local-test", "model": "long-timeout", "stream": False}
    chat.api("/api/chat", 502, {**body, "request_id": uuid.uuid4().hex, "content": "openai-code"})
    follow_up = f"short follow-up {uuid.uuid4().hex}"
    result, _ = chat.api("/api/chat", 200, {**body, "request_id": uuid.uuid4().hex, "content": follow_up})
    require(result["reply"] == "short reply", f"follow-up did not complete: {result}")
    contexts = [context for context in SEEN if context[-1] == follow_up]
    require(contexts == [[follow_up]], f"follow-up context still has the rejected turn: {contexts}")


def check_all(chat):
    for case, (code, message) in EXPECTED.items():
        check_stream(chat, case, code, message)
        check_json(chat, case, code, message)
    check_recovery(chat)


def run_backend(name, binary, model, databases):
    try:
        with SUITE["chat_server"](binary, model, databases) as chat:
            check_all(chat)
        print(f"PASS {name}/context-length-exceeded", flush=True)
        return 0
    except Exception as error:
        print(f"FAIL {name}/context-length-exceeded: {error}", flush=True)
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path, required=True)
    parser.add_argument("--proactor", type=Path, required=True)
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ("reactor", "proactor")}
    for name, binary in backends.items():
        try:
            result = subprocess.run([binary, "--network-backend"], capture_output=True, text=True, check=True, timeout=5)
        except (OSError, subprocess.SubprocessError):
            parser.error(f"cannot query the network backend of {binary}")
        if result.stdout.strip() != name:
            parser.error(f"--{name} expects a {name} binary, got {result.stdout.strip()!r}")
    with ExitStack() as stack, model_server() as model, ThreadPoolExecutor(max_workers=2) as pool:
        databases = SUITE["start_databases"](stack)
        futures = [pool.submit(run_backend, name, binary, model, databases) for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f"{2 - failures} passed, {failures} failed")
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
