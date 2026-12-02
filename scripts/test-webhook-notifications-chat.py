#!/usr/bin/env python3
"""End-to-end regression tests for chat & model webhook notifications (#82)."""

import argparse
from contextlib import ExitStack, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import select
import socket
import struct
import subprocess
import threading
import time
import uuid


ROOT = Path(__file__).resolve().parents[1]
SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
NOTIF = runpy.run_path(str(Path(__file__).with_name("test-webhook-notifications.py")))

HOST = SUITE["HOST"]
DB_PASSWORD = SUITE["DB_PASSWORD"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]
docker = SUITE["docker"]
docker_output = SUITE["docker_output"]
published_container = SUITE["published_container"]

mock_feishu = NOTIF["mock_feishu"]
verify_feishu_signature = NOTIF["verify_feishu_signature"]
extract_card_markdown = NOTIF["extract_card_markdown"]
assert_relative_code_location = NOTIF["assert_relative_code_location"]
wait_for_server = NOTIF["wait_for_server"]

SECRET_CRIT = "chat-notify-critical-secret-82"
SECRET_WARN = "chat-notify-warning-secret-82"
MODEL_API_KEY = "sk-super-secret-model-api-key-never-leak-82"
PROMPT_CANARY = "CANARY_PRIVATE_USER_PROMPT_82"
REPLY_CANARY = "CANARY_PRIVATE_ASSISTANT_REPLY_82"
REASONING_CANARY = "CANARY_PRIVATE_REASONING_THOUGHT_82"


def server_env():
    env = os.environ.copy()
    excluded = env.get("no_proxy") or env.get("NO_PROXY")
    if excluded != "*":
        excluded = f"{HOST},{excluded}" if excluded else HOST
    env["no_proxy"] = env["NO_PROXY"] = excluded
    return env


def start_databases_with_handles(stack):
    mysql = docker_output(
        "run", "-d", "-p", f"{HOST}::3306",
        "-e", f"MYSQL_ROOT_PASSWORD={DB_PASSWORD}",
        "-e", "MYSQL_DATABASE=sse_test",
        "-e", "MYSQL_USER=sse_test",
        "-e", f"MYSQL_PASSWORD={DB_PASSWORD}",
        "mysql:8.4",
    )
    stack.callback(docker, "rm", "-f", "-v", mysql)
    mysql_port = int(docker_output("port", mysql, "3306/tcp").rsplit(":", 1)[1])
    redis, redis_port = published_container(stack, "redis:8.0-alpine", 6379)
    mysql_client = (
        "exec", "-i", "-e", f"MYSQL_PWD={DB_PASSWORD}", mysql,
        "mysql", "--protocol=tcp", "-h", HOST, "-u", "sse_test", "sse_test",
    )
    wait_for("MySQL", 60, lambda: docker(*mysql_client, "-e", "SELECT 1").returncode == 0)
    docker_output(*mysql_client, input=(ROOT / "backend/db/schema.sql").read_text())
    wait_for("Redis", 10, lambda: docker("exec", redis, "redis-cli", "ping").stdout.strip() == "PONG")
    return mysql, mysql_client, mysql_port, redis_port


class ModelGate:
    def __init__(self, *, partial=None, reply=REPLY_CANARY, reasoning=None):
        self.partial = partial
        self.reply = reply
        self.reasoning = reasoning
        self.started = threading.Event()
        self.release = threading.Event()
        self.released = threading.Event()


class ChatModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def handle(self):
        try:
            peek = self.connection.recv(1, socket.MSG_PEEK)
        except OSError:
            return
        if peek == b"\x16":
            # Stall TLS handshake to deterministically trigger ConnectTimeout.
            self.server.stopping.wait(10)
            return
        super().handle()

    def _send_sse_delta(self, text, reasoning=False):
        field = "reasoning_content" if reasoning else "content"
        payload = json.dumps({"choices": [{"delta": {field: text}}]})
        self.wfile.write(f"data: {payload}\n\n".encode("utf-8"))
        self.wfile.flush()

    def _finish_gate(self, stream, text, reasoning=None):
        if stream:
            if reasoning:
                self._send_sse_delta(reasoning, reasoning=True)
            if text:
                self._send_sse_delta(text, reasoning=False)
            self.wfile.write(
                b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
                b'data: [DONE]\n\n'
            )
            self.wfile.flush()
        else:
            msg = {"content": text}
            if reasoning:
                msg["reasoning_content"] = reasoning
            body = json.dumps({"choices": [{"message": msg, "finish_reason": "stop"}]}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b"{}"
        req = json.loads(raw.decode("utf-8"))
        stream = req.get("stream", False)
        # Pick behavior tag before the first colon if present (using first user message when prefix is appended).
        user_msgs = [m["content"] for m in req.get("messages", []) if m.get("role") == "user"]
        prompt = user_msgs[-1] if user_msgs else req["messages"][-1]["content"]
        tag = prompt.split(":", 1)[0]

        with self.server.lock:
            entry = self.server.gates.get(prompt)
            gate = entry.pop(0) if isinstance(entry, list) and entry else (entry if isinstance(entry, ModelGate) else None)
        if gate is not None:
            try:
                if stream:
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    if gate.partial:
                        self._send_sse_delta(gate.partial)
                gate.started.set()
                while not self.server.stopping.is_set():
                    if gate.release.is_set():
                        self._finish_gate(stream, gate.reply, gate.reasoning)
                        break
                    if select.select([self.connection], [], [], 0.02)[0] and not self.connection.recv(1):
                        break
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            gate.released.set()
            return

        if tag == "upstream-502":
            body = json.dumps({
                "error": {"message": f"upstream exploded for {PROMPT_CANARY}", "type": "server_error"}
            }).encode("utf-8")
            self.send_response(502)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if tag == "transport-drop":
            # Close socket immediately without sending HTTP response.
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            return

        if tag == "stream-idle-timeout":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            delta = json.dumps({"choices": [{"delta": {"content": REPLY_CANARY}}]})
            try:
                self.wfile.write(f"data: {delta}\n\n".encode("utf-8"))
                self.wfile.flush()
                self.server.stopping.wait(5)
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            return

        if tag == "stream-protocol-error":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            try:
                err_evt = json.dumps({"error": {"message": f"mid-stream error {PROMPT_CANARY}"}})
                self.wfile.write(f"data: {err_evt}\n\n".encode("utf-8"))
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            return

        if tag == "context-too-long":
            body = json.dumps({
                "error": {
                    "message": "This model's maximum context length is 128000 tokens.",
                    "type": "invalid_request_error",
                    "code": "context_length_exceeded",
                }
            }).encode("utf-8")
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if tag == "reasoning-prefix-rejected":
            # Continuation request uses /beta/chat/completions with assistant prefix.
            last_msg = req["messages"][-1]
            if last_msg.get("role") == "assistant" and last_msg.get("prefix"):
                body = json.dumps({
                    "error": {
                        "code": "unsupported_reasoning_prefix",
                        "message": "reasoning_content prefix is not supported",
                    }
                }).encode("utf-8")
                self.send_response(400)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            # First call emits reasoning-only with finish_reason="length" so continue_from is offered.
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            try:
                r_delta = json.dumps({"choices": [{"delta": {"reasoning_content": REASONING_CANARY}}]})
                self.wfile.write(
                    f"data: {r_delta}\n\n".encode("utf-8")
                    + b'data: {"choices":[{"delta":{},"finish_reason":"length"}]}\n\n'
                    + b"data: [DONE]\n\n"
                )
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            return

        if tag == "total-timeout":
            self.server.stopping.wait(5)
            return

        body = json.dumps({
            "choices": [{"message": {"content": REPLY_CANARY}, "finish_reason": "stop"}]
        }).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass


@contextmanager
def mock_model_server():
    with ThreadingHTTPServer((HOST, 0), ChatModelHandler) as server:
        server.stopping = threading.Event()
        server.lock = threading.Lock()
        server.gates = {}
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.stopping.set()
            server.shutdown()
            thread.join(timeout=5)


class ChatClient:
    def __init__(self, port):
        self.port = port
        self.cookie = ""

    def api(self, path, expected, body=None, timeout=15):
        headers = {"X-Chat-Request": "1"}
        if self.cookie:
            headers["Cookie"] = self.cookie
        method = "GET" if body is None else "POST"
        payload = None
        if body is not None:
            headers["Content-Type"] = "application/json"
            payload = json.dumps(body).encode("utf-8")
        conn = http.client.HTTPConnection(HOST, self.port, timeout=timeout)
        try:
            conn.request(method, path, payload, headers)
            resp = conn.getresponse()
            raw = resp.read()
            require(resp.status == expected, f"{method} {path}: expected {expected}, got {resp.status}: {raw[:500]!r}")
            return json.loads(raw), resp.getheader("Set-Cookie")
        finally:
            conn.close()

    def login(self):
        username = "notifychat_" + uuid.uuid4().hex[:14]
        password = "NotifyChatPassword82!"
        self.api("/api/auth/register", 201, {"username": username, "password": password})
        _, cookie = self.api("/api/auth/login", 200, {"identifier": username, "password": password})
        require(cookie, "login returned no cookie")
        self.cookie = cookie.split(";", 1)[0]

    def create_conversation(self, title="notify-chat"):
        data, _ = self.api("/api/conversations", 201, {"title": title})
        return data["conversation"]["id"]

    @contextmanager
    def stream_chat(self, payload, timeout=15):
        body = json.dumps(payload).encode("utf-8")
        raw = (
            f"POST /api/chat HTTP/1.1\r\nHost: {HOST}:{self.port}\r\n"
            f"Cookie: {self.cookie}\r\nX-Chat-Request: 1\r\nContent-Type: application/json\r\n"
            f"Content-Length: {len(body)}\r\n\r\n"
        ).encode("utf-8") + body
        with socket.create_connection((HOST, self.port), timeout=timeout) as peer:
            peer.settimeout(timeout)
            started = time.monotonic()
            peer.sendall(raw)
            with peer.makefile("rb") as wire:
                status = wire.readline(8193)
                headers = http.client.parse_headers(wire)
                require(
                    status.startswith(b"HTTP/1.1 200 ")
                    and headers.get("Transfer-Encoding", "").lower() == "chunked"
                    and headers.get("Content-Type", "").startswith("text/event-stream"),
                    f"expected HTTP 200 chunked SSE, got {status!r} {headers}",
                )
                yield peer, wire, started


def read_sse_events(wire, started):
    return [(frame["event"], json.loads(frame["data"]))
            for _, frame in SUITE["frames"](wire, started) if "event" in frame]


def build_chat_config(mysql_port, redis_port, model_port, feishu, *, server_overrides=None):
    cfg = SUITE["server_config"](mysql_port, redis_port, pool_size=4)
    cfg["server"].update(
        io_threads=1,
        worker_threads=2,
        model_queue_size=8,
        business_threads=2,
        business_queue_size=16,
        generation_lease_ms=1500,
    )
    if server_overrides:
        cfg["server"].update(server_overrides)
    ns = f"notify-chat:{uuid.uuid4().hex}"
    cfg["auth"].update(
        secure_cookie=False,
        key_namespace=f"{ns}:auth",
        session_namespace=f"{ns}:session",
    )
    cfg["models"] = [
        {
            "provider": "deepseek",
            "model": "deepseek-flash",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "api_key": MODEL_API_KEY,
            "timeout_ms": 15000,
            "connect_timeout_ms": 2000,
        },
        {
            "provider": "local-idle",
            "model": "short-idle-timeout",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "api_key": MODEL_API_KEY,
            "timeout_ms": 5000,
            "connect_timeout_ms": 2000,
            "stream_idle_timeout_ms": 400,
        },
        {
            "provider": "local-timeout",
            "model": "short-total-timeout",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "api_key": MODEL_API_KEY,
            "timeout_ms": 600,
            "connect_timeout_ms": 400,
        },
        {
            "provider": "local-connect",
            "model": "connect-timeout-model",
            "api": "openai-completions",
            "base_url": f"https://{HOST}:{model_port}/v1",
            "api_key": MODEL_API_KEY,
            "timeout_ms": 4000,
            "connect_timeout_ms": 400,
        },
    ]
    cfg["notifications"] = {
        "instance": "test-chat-notify",
        "timeout_ms": 3000,
        "queue_size": 64,
        "critical_cooldown_seconds": 0,
        "warning_cooldown_seconds": 0,
        "summary_interval_seconds": 3600,
        "summary_send_when_empty": False,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/critical"), "secret": SECRET_CRIT},
            "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/warning"), "secret": SECRET_WARN},
            "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
        },
    }
    return cfg


def assert_privacy_all(requests):
    forbidden = (MODEL_API_KEY, PROMPT_CANARY, REPLY_CANARY, REASONING_CANARY, SECRET_CRIT, SECRET_WARN)
    for req in requests:
        raw = json.dumps(req["payload"], ensure_ascii=False)
        for token in forbidden:
            require(token not in raw, f"privacy leak: found {token!r} in webhook payload:\n{raw}")


def check_upstream_errors_and_timeouts(binary, mysql_port, redis_port, model_port, feishu):
    feishu.clear()
    cfg = build_chat_config(mysql_port, redis_port, model_port, feishu)
    with SUITE["server_process"](binary, cfg, env=server_env()) as (port, process, _):
        wait_for_server(port, process)
        chat = ChatClient(port)
        chat.login()

        # 1. Upstream HTTP 502 -> Warning upstream_model_failed
        conv = chat.create_conversation("upstream-502")
        chat.api("/api/chat", 502, {
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "deepseek",
            "model": "deepseek-flash",
            "stream": False,
            "content": f"upstream-502:{PROMPT_CANARY}",
        })
        wait_for("upstream 502 warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        reqs = feishu.requests("/hook/warning")
        require(len(reqs) == 1, f"expected 1 warning for 502, got {len(reqs)}")
        verify_feishu_signature(reqs[0]["payload"], SECRET_WARN)
        require(reqs[0]["payload"]["card"]["header"]["template"] == "orange", "expected orange header")
        md = extract_card_markdown(reqs[0]["payload"])
        require("ai / upstream_model_failed" in md, f"missing upstream_model_failed:\n{md}")
        require("model=deepseek/deepseek-flash" in md, f"missing provider/model:\n{md}")
        require("upstream_status=502" in md, f"missing upstream_status=502:\n{md}")
        require("route=POST /api/chat" in md, f"missing route:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/ModelClient.cc:"), f"expected ModelClient.cc location, got {loc_file}")

        # 2. Upstream transport failure -> Warning upstream_model_failed
        feishu.clear()
        conv = chat.create_conversation("transport-drop")
        chat.api("/api/chat", 502, {
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "deepseek",
            "model": "deepseek-flash",
            "stream": False,
            "content": f"transport-drop:{PROMPT_CANARY}",
        })
        wait_for("transport drop warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        md = extract_card_markdown(feishu.requests("/hook/warning")[0]["payload"])
        require("ai / upstream_model_failed" in md, f"missing upstream_model_failed for transport:\n{md}")
        require("model=deepseek/deepseek-flash" in md, f"missing provider/model:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/ModelClient.cc:"), f"expected ModelClient.cc location, got {loc_file}")

        # 3. Upstream stream idle timeout -> Warning upstream_model_timeout
        feishu.clear()
        conv = chat.create_conversation("stream-idle")
        with chat.stream_chat({
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "local-idle",
            "model": "short-idle-timeout",
            "stream": True,
            "content": f"stream-idle-timeout:{PROMPT_CANARY}",
        }) as (_, wire, started):
            events = read_sse_events(wire, started)
        require(events[-1][0] == "error" and events[-1][1]["code"] == "upstream_idle_timeout", f"unexpected SSE: {events}")
        wait_for("stream idle timeout warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        md = extract_card_markdown(feishu.requests("/hook/warning")[0]["payload"])
        require("ai / upstream_model_timeout" in md, f"missing upstream_model_timeout:\n{md}")
        require("model=local-idle/short-idle-timeout" in md, f"missing provider/model:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/ModelClient.cc:"), f"expected ModelClient.cc location, got {loc_file}")

        # 4. Upstream total timeout -> Warning upstream_model_timeout
        feishu.clear()
        conv = chat.create_conversation("total-timeout")
        chat.api("/api/chat", 504, {
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "local-timeout",
            "model": "short-total-timeout",
            "stream": False,
            "content": f"total-timeout:{PROMPT_CANARY}",
        })
        wait_for("total timeout warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        md = extract_card_markdown(feishu.requests("/hook/warning")[0]["payload"])
        require("ai / upstream_model_timeout" in md, f"missing upstream_model_timeout for total timeout:\n{md}")
        require("model=local-timeout/short-total-timeout" in md, f"missing provider/model:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/ModelClient.cc:"), f"expected ModelClient.cc location, got {loc_file}")

        # 5. Upstream connect timeout -> Warning upstream_model_timeout
        feishu.clear()
        conv = chat.create_conversation("connect-timeout")
        with chat.stream_chat({
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "local-connect",
            "model": "connect-timeout-model",
            "stream": True,
            "content": f"connect-timeout:{PROMPT_CANARY}",
        }) as (_, wire, started):
            events = read_sse_events(wire, started)
        require(events[-1][0] == "error" and events[-1][1]["code"] == "upstream_connect_timeout", f"unexpected SSE: {events}")
        wait_for("connect timeout warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        md = extract_card_markdown(feishu.requests("/hook/warning")[0]["payload"])
        require("ai / upstream_model_timeout" in md, f"missing upstream_model_timeout for connect timeout:\n{md}")
        require("model=local-connect/connect-timeout-model" in md, f"missing provider/model:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/ModelClient.cc:"), f"expected ModelClient.cc location, got {loc_file}")

        # 6. Upstream in-stream protocol error -> Warning upstream_model_failed pointing to ChatCompletionsClient.cc
        feishu.clear()
        conv = chat.create_conversation("stream-protocol-error")
        with chat.stream_chat({
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "deepseek",
            "model": "deepseek-flash",
            "stream": True,
            "content": f"stream-protocol-error:{PROMPT_CANARY}",
        }) as (_, wire, started):
            events = read_sse_events(wire, started)
        require(events[-1][0] == "error", f"unexpected SSE: {events}")
        wait_for("stream protocol error warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        md = extract_card_markdown(feishu.requests("/hook/warning")[0]["payload"])
        require("ai / upstream_model_failed" in md, f"missing upstream_model_failed for stream error:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/ai/src/protocols/ChatCompletionsClient.cc:"),
                f"expected ChatCompletionsClient.cc location, got {loc_file}")

        require(len(feishu.requests("/hook/critical")) == 0,
                f"upstream model errors must not send critical alerts: {feishu.requests('/hook/critical')!r}")
        assert_privacy_all(feishu.requests())


def check_model_queue_full(binary, mysql_port, redis_port, model, feishu):
    feishu.clear()
    cfg = build_chat_config(
        mysql_port, redis_port, model.server_port, feishu,
        server_overrides={"worker_threads": 1, "model_queue_size": 1},
    )
    with SUITE["server_process"](binary, cfg, env=server_env()) as (port, process, _):
        wait_for_server(port, process)
        chat = ChatClient(port)
        chat.login()

        conv1 = chat.create_conversation("queue-running")
        conv2 = chat.create_conversation("queue-pending")
        conv3 = chat.create_conversation("queue-rejected")
        key1 = f"gate-running-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        key2 = f"gate-pending-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate1 = ModelGate(reply=REPLY_CANARY)
        gate2 = ModelGate(reply=REPLY_CANARY)
        with model.lock:
            model.gates[key1] = gate1
            model.gates[key2] = gate2

        def run_first():
            chat.api("/api/chat", 200, {
                "conversation_id": conv1,
                "request_id": uuid.uuid4().hex,
                "provider": "deepseek",
                "model": "deepseek-flash",
                "stream": False,
                "content": key1,
            }, timeout=15)

        t1 = threading.Thread(target=run_first)
        t1.start()
        try:
            require(gate1.started.wait(5), "first request did not occupy worker")
            with chat.stream_chat({
                "conversation_id": conv2,
                "request_id": uuid.uuid4().hex,
                "provider": "deepseek",
                "model": "deepseek-flash",
                "stream": True,
                "content": key2,
            }) as (_, wire, started):
                frames = SUITE["frames"](wire, started)
                require(next(frames)[1] == {"comment": "connected"}, "second request did not enter queue")
                require(not gate2.started.is_set(), "second request should be queued")

                # Third request must be rejected with 503 and trigger Warning worker_queue_full.
                rejection, _ = chat.api("/api/chat", 503, {
                    "conversation_id": conv3,
                    "request_id": uuid.uuid4().hex,
                    "provider": "deepseek",
                    "model": "deepseek-flash",
                    "stream": False,
                    "content": f"queue-rejected:{PROMPT_CANARY}",
                })
                require("队列" in rejection.get("error", ""), f"unexpected 503 payload: {rejection!r}")

                gate2.release.set()
                gate1.release.set()
                events = [(f["event"], json.loads(f["data"])) for _, f in frames if "event" in f]
                require([e for e, _ in events] == ["meta", "delta", "done"], f"unexpected queued SSE: {events}")
        finally:
            gate1.release.set()
            gate2.release.set()
            t1.join(timeout=10)

        wait_for("worker_queue_full warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        reqs = feishu.requests("/hook/warning")
        require(len(reqs) == 1, f"expected 1 worker_queue_full warning, got {len(reqs)}")
        verify_feishu_signature(reqs[0]["payload"], SECRET_WARN)
        require(reqs[0]["payload"]["card"]["header"]["template"] == "orange", "expected orange header")
        md = extract_card_markdown(reqs[0]["payload"])
        require("http / worker_queue_full" in md, f"missing http / worker_queue_full:\n{md}")
        require("route=POST /api/chat" in md, f"missing route=POST /api/chat:\n{md}")
        require("http_status=503" in md, f"missing http_status=503:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/core/src/ChatRoutes.cc:"), f"expected ChatRoutes.cc location, got {loc_file}")
        require(len(feishu.requests("/hook/critical")) == 0,
                f"queue full must not trigger critical: {feishu.requests('/hook/critical')!r}")
        assert_privacy_all(feishu.requests())


def check_lease_lost(binary, mysql_client, mysql_port, redis_port, model, feishu):
    feishu.clear()
    cfg = build_chat_config(
        mysql_port, redis_port, model.server_port, feishu,
        server_overrides={"worker_threads": 2, "generation_lease_ms": 1500},
    )
    with SUITE["server_process"](binary, cfg, env=server_env()) as (port, process, _):
        wait_for_server(port, process)
        chat = ChatClient(port)
        chat.login()

        conv = chat.create_conversation("lease-lost")
        key = f"lease-lost-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate_a = ModelGate(reply=REPLY_CANARY)
        gate_b = ModelGate(reply=REPLY_CANARY)
        gate_b.release.set()
        with model.lock:
            model.gates[key] = [gate_a, gate_b]

        meta_holder = {"ready": threading.Event(), "events": None, "error": None}

        def run_a():
            try:
                with chat.stream_chat({
                    "conversation_id": conv,
                    "request_id": uuid.uuid4().hex,
                    "provider": "deepseek",
                    "model": "deepseek-flash",
                    "stream": True,
                    "content": key,
                }, timeout=15) as (_, wire, started):
                    events = []
                    for _, frame in SUITE["frames"](wire, started):
                        if "event" not in frame:
                            continue
                        data = json.loads(frame["data"])
                        events.append((frame["event"], data))
                        if frame["event"] == "meta":
                            meta_holder["meta"] = data
                            meta_holder["ready"].set()
                    meta_holder["events"] = events
            except Exception as exc:
                meta_holder["error"] = exc
                meta_holder["ready"].set()

        t_a = threading.Thread(target=run_a)
        t_a.start()
        try:
            require(meta_holder["ready"].wait(5), "Task A did not emit meta")
            require(meta_holder["error"] is None, f"Task A failed early: {meta_holder['error']}")
            require(gate_a.started.wait(5), "Task A did not reach upstream")
            user_id = meta_holder["meta"]["user_message_id"]

            # Force lease expiration and let Task B take over the conversation.
            docker_output(*mysql_client, "-e", f"UPDATE conversations SET generation_deadline = 1 WHERE id = {int(conv)};")
            reply_b, _ = chat.api("/api/chat", 200, {
                "conversation_id": conv,
                "request_id": uuid.uuid4().hex,
                "provider": "deepseek",
                "model": "deepseek-flash",
                "stream": False,
                "regenerate_message_id": user_id,
            })
            require(reply_b["reply"] == REPLY_CANARY, f"Task B failed: {reply_b}")

            # Wait for LeaseRenewer to detect takeover and abort Task A.
            require(gate_a.released.wait(5), "LeaseRenewer did not abort stale Task A")
            t_a.join(timeout=10)
            require(meta_holder["error"] is None, f"Task A raised: {meta_holder['error']}")
            events = meta_holder["events"]
            require(events and events[-1][0] == "error" and events[-1][1]["code"] == "history_unavailable",
                    f"expected history_unavailable error for stale Task A, got {events}")
        finally:
            gate_a.release.set()
            t_a.join(timeout=10)

        wait_for("generation_lease_lost critical", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
        time.sleep(0.2)
        crit_reqs = feishu.requests("/hook/critical")
        require(len(crit_reqs) == 1, f"expected 1 generation_lease_lost critical, got {len(crit_reqs)}")
        verify_feishu_signature(crit_reqs[0]["payload"], SECRET_CRIT)
        require(crit_reqs[0]["payload"]["card"]["header"]["template"] == "red", "expected red header")
        md = extract_card_markdown(crit_reqs[0]["payload"])
        require("chat / generation_lease_lost" in md, f"missing chat / generation_lease_lost:\n{md}")
        require("model=deepseek/deepseek-flash" in md, f"missing provider/model:\n{md}")
        require("route=POST /api/chat" in md, f"missing route:\n{md}")
        loc_file, _ = assert_relative_code_location(md)
        require(loc_file.startswith("backend/core/src/ChatRoutes.cc:"), f"expected ChatRoutes.cc location, got {loc_file}")
        require(len(feishu.requests("/hook/warning")) == 0,
                f"lease loss must not emit warning alerts: {feishu.requests('/hook/warning')!r}")
        assert_privacy_all(feishu.requests())


def check_reply_save_failed(binary, mysql_container, mysql_client, mysql_port, redis_port, model, feishu):
    feishu.clear()
    cfg = build_chat_config(
        mysql_port, redis_port, model.server_port, feishu,
        server_overrides={"worker_threads": 2, "generation_lease_ms": 10000},
    )
    cfg["mysql"]["connect_timeout_seconds"] = 1
    cfg["mysql"]["io_timeout_seconds"] = 2

    with SUITE["server_process"](binary, cfg, env=server_env()) as (port, process, _):
        wait_for_server(port, process)
        chat = ChatClient(port)
        chat.login()

        # Request 1 (stream): will fail both mid-stream SaveProgress and final Finish -> must alert ONCE.
        conv_stream = chat.create_conversation("save-fail-stream")
        key_stream = f"save-fail-stream-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate_stream = ModelGate(reply=REPLY_CANARY)

        # Request 2 (non-stream): initial SaveProgress already succeeded, only final Finish fails -> alerts ONCE.
        conv_json = chat.create_conversation("save-fail-json")
        key_json = f"save-fail-json-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate_json = ModelGate(reply=REPLY_CANARY)

        with model.lock:
            model.gates[key_stream] = gate_stream
            model.gates[key_json] = gate_json

        stream_state = {"ready": threading.Event(), "events": None, "error": None}
        json_state = {"status": None, "error": None}

        def run_stream():
            try:
                with chat.stream_chat({
                    "conversation_id": conv_stream,
                    "request_id": uuid.uuid4().hex,
                    "provider": "deepseek",
                    "model": "deepseek-flash",
                    "stream": True,
                    "content": key_stream,
                }, timeout=15) as (_, wire, started):
                    events = []
                    for _, frame in SUITE["frames"](wire, started):
                        if "event" not in frame:
                            continue
                        data = json.loads(frame["data"])
                        events.append((frame["event"], data))
                        if frame["event"] == "meta":
                            stream_state["ready"].set()
                    stream_state["events"] = events
            except Exception as exc:
                stream_state["error"] = exc
                stream_state["ready"].set()

        def run_json():
            try:
                conn = http.client.HTTPConnection(HOST, port, timeout=15)
                try:
                    body = json.dumps({
                        "conversation_id": conv_json,
                        "request_id": uuid.uuid4().hex,
                        "provider": "deepseek",
                        "model": "deepseek-flash",
                        "stream": False,
                        "content": key_json,
                    }).encode("utf-8")
                    conn.request("POST", "/api/chat", body, {
                        "Content-Type": "application/json",
                        "X-Chat-Request": "1",
                        "Cookie": chat.cookie,
                    })
                    resp = conn.getresponse()
                    resp.read()
                    json_state["status"] = resp.status
                finally:
                    conn.close()
            except Exception as exc:
                json_state["error"] = exc

        t1 = threading.Thread(target=run_stream)
        t2 = threading.Thread(target=run_json)
        t1.start()
        t2.start()
        try:
            require(stream_state["ready"].wait(5), "stream request did not emit meta")
            require(stream_state["error"] is None, f"stream request failed early: {stream_state['error']}")
            require(gate_stream.started.wait(5), "stream request did not reach upstream")
            require(gate_json.started.wait(5), "non-stream request did not reach upstream")

            # Stop MySQL mid-generation so progress save & final finish both fail cleanly.
            docker_output("stop", "-t", "2", mysql_container)
            gate_stream.release.set()
            gate_json.release.set()

            t1.join(timeout=15)
            t2.join(timeout=15)
            require(stream_state["error"] is None, f"stream thread error: {stream_state['error']}")
            require(json_state["error"] is None, f"json thread error: {json_state['error']}")
            require(stream_state["events"] and stream_state["events"][-1][0] == "error",
                    f"expected SSE error on save failure, got {stream_state['events']}")
            require(json_state["status"] in (500, 503, 504),
                    f"expected 5xx on final save failure, got {json_state['status']}")
        finally:
            gate_stream.release.set()
            gate_json.release.set()
            t1.join(timeout=5)
            t2.join(timeout=5)
            docker_output("start", mysql_container)
            wait_for("MySQL restarted", 60, lambda: docker(*mysql_client, "-e", "SELECT 1").returncode == 0)

        wait_for("2 reply_save_failed critical alerts", 5, lambda: len(feishu.requests("/hook/critical")) >= 2)
        time.sleep(0.3)
        crit_reqs = feishu.requests("/hook/critical")
        require(len(crit_reqs) == 2,
                f"expected exactly 2 reply_save_failed alerts (1 per turn, no double report), got {len(crit_reqs)}")
        for req in crit_reqs:
            verify_feishu_signature(req["payload"], SECRET_CRIT)
            require(req["payload"]["card"]["header"]["template"] == "red", "expected red header")
            md = extract_card_markdown(req["payload"])
            require("chat / reply_save_failed" in md, f"missing chat / reply_save_failed:\n{md}")
            require("model=deepseek/deepseek-flash" in md, f"missing provider/model:\n{md}")
            require("route=POST /api/chat" in md, f"missing route:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/MySql.cc:"), f"expected originating MySql.cc location, got {loc_file}")
            require("db_code=" in md, f"expected db_code metadata in reply_save_failed card:\n{md}")
        require(len(feishu.requests("/hook/warning")) == 0,
                f"save failure must not emit bogus upstream_model_failed warnings: {feishu.requests('/hook/warning')!r}")
        assert_privacy_all(feishu.requests())

    return int(docker_output("port", mysql_container, "3306/tcp").rsplit(":", 1)[1])


def check_filtered_non_alerts(binary, mysql_port, redis_port, model, feishu):
    feishu.clear()
    cfg = build_chat_config(mysql_port, redis_port, model.server_port, feishu)
    with SUITE["server_process"](binary, cfg, env=server_env()) as (port, process, _):
        wait_for_server(port, process)
        chat = ChatClient(port)
        chat.login()

        # 1. Manual stop via /api/chat/stop (Cancelled) -> ZERO alerts
        conv_stop = chat.create_conversation("manual-stop")
        req_id_stop = uuid.uuid4().hex
        key_stop = f"manual-stop-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate_stop = ModelGate(partial=REPLY_CANARY)
        with model.lock:
            model.gates[key_stop] = gate_stop

        stop_holder = {"events": None, "error": None}

        def run_stop_stream():
            try:
                with chat.stream_chat({
                    "conversation_id": conv_stop,
                    "request_id": req_id_stop,
                    "provider": "deepseek",
                    "model": "deepseek-flash",
                    "stream": True,
                    "content": key_stop,
                }, timeout=10) as (_, wire, started):
                    stop_holder["events"] = read_sse_events(wire, started)
            except Exception as exc:
                stop_holder["error"] = exc

        t_stop = threading.Thread(target=run_stop_stream)
        t_stop.start()
        try:
            require(gate_stop.started.wait(5), "manual-stop stream did not reach upstream")
            chat.api("/api/chat/stop", 200, {"conversation_id": conv_stop, "request_id": req_id_stop})
            require(gate_stop.released.wait(5), "upstream not released on /api/chat/stop")
            t_stop.join(timeout=10)
            require(stop_holder["error"] is None, f"manual-stop error: {stop_holder['error']}")
        finally:
            gate_stop.release.set()
            t_stop.join(timeout=5)

        # 2. Client disconnect mid-stream (Cancelled) -> ZERO alerts
        conv_disc = chat.create_conversation("client-disconnect")
        key_disc = f"client-disc-{uuid.uuid4().hex}:{PROMPT_CANARY}"
        gate_disc = ModelGate(partial=REPLY_CANARY)
        with model.lock:
            model.gates[key_disc] = gate_disc
        try:
            with chat.stream_chat({
                "conversation_id": conv_disc,
                "request_id": uuid.uuid4().hex,
                "provider": "deepseek",
                "model": "deepseek-flash",
                "stream": True,
                "content": key_disc,
            }, timeout=10) as (peer, wire, started):
                frames = SUITE["frames"](wire, started)
                next(f for _, f in frames if f.get("event") == "meta")
                require(gate_disc.started.wait(5), "disconnect stream did not reach upstream")
                peer.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                peer.close()
            require(gate_disc.released.wait(5), "upstream not released on client disconnect")
        finally:
            gate_disc.release.set()

        # 3. ContextLengthExceeded -> ZERO alerts
        conv_ctx = chat.create_conversation("ctx-exceeded")
        res_ctx, _ = chat.api("/api/chat", 502, {
            "conversation_id": conv_ctx,
            "request_id": uuid.uuid4().hex,
            "provider": "deepseek",
            "model": "deepseek-flash",
            "stream": False,
            "content": f"context-too-long:{PROMPT_CANARY}",
        })
        require(res_ctx.get("code") == "context_length_exceeded", f"unexpected ctx error: {res_ctx}")

        # 4. UnsupportedReasoningPrefix fallback -> ZERO alerts
        conv_rp = chat.create_conversation("reasoning-prefix")
        with chat.stream_chat({
            "conversation_id": conv_rp,
            "request_id": uuid.uuid4().hex,
            "provider": "deepseek",
            "model": "deepseek-flash",
            "stream": True,
            "content": f"reasoning-prefix-rejected:{PROMPT_CANARY}",
        }) as (_, wire, started):
            events_first = read_sse_events(wire, started)
        require(events_first[-1][0] == "error", f"expected reasoning-only length error, got {events_first}")
        view, _ = chat.api(f"/api/conversation?id={conv_rp}", 200)
        partial = view["messages"][-1]
        require(partial.get("continue_from"), f"expected continue_from on reasoning-only partial: {partial}")
        with chat.stream_chat({
            "conversation_id": conv_rp,
            "request_id": uuid.uuid4().hex,
            "continue_message_id": partial["id"],
            "continue_from": partial["continue_from"],
            "stream": True,
        }) as (_, wire, started):
            events_cont = read_sse_events(wire, started)
        require(events_cont[-1][0] == "error" and events_cont[-1][1]["code"] == "reasoning_prefix_unsupported",
                f"expected reasoning_prefix_unsupported, got {events_cont}")

        # Wait briefly to verify no async webhook notifications were enqueued.
        time.sleep(0.5)
        require(len(feishu.requests()) == 0,
                f"filtered cases must emit ZERO webhook alerts, got {feishu.requests()!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for backend in ("reactor", "proactor"):
        parser.add_argument(f"--{backend}", type=Path, help=f"path to the {backend} server")
    args = parser.parse_args()
    servers = {}
    for backend in ("reactor", "proactor"):
        path = getattr(args, backend)
        if path is not None:
            servers[backend] = path.resolve()
    require(bool(servers), "at least one of --reactor or --proactor must be provided")

    for backend, binary in servers.items():
        actual = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
        require(actual == backend, f"expected {backend} server, got {actual}")

    with ExitStack() as stack:
        mysql_container, mysql_client, mysql_port, redis_port = start_databases_with_handles(stack)
        model = stack.enter_context(mock_model_server())
        feishu = stack.enter_context(mock_feishu())
        for backend, binary in servers.items():
            check_upstream_errors_and_timeouts(binary, mysql_port, redis_port, model.server_port, feishu)
            print(f"PASS {backend}/upstream errors and timeouts", flush=True)
            check_model_queue_full(binary, mysql_port, redis_port, model, feishu)
            print(f"PASS {backend}/model worker_queue_full", flush=True)
            check_lease_lost(binary, mysql_client, mysql_port, redis_port, model, feishu)
            print(f"PASS {backend}/generation_lease_lost", flush=True)
            check_filtered_non_alerts(binary, mysql_port, redis_port, model, feishu)
            print(f"PASS {backend}/filtered non-alerts (Cancelled/ContextLength/ReasoningPrefix)", flush=True)
            mysql_port = check_reply_save_failed(
                binary, mysql_container, mysql_client, mysql_port, redis_port, model, feishu
            )
            print(f"PASS {backend}/reply_save_failed", flush=True)


if __name__ == "__main__":
    main()
