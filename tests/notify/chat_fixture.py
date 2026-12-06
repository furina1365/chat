"""Control isolated dependencies for chat notification integration tests."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import select
import socket
import struct
import threading
import uuid

from tests.support import gtest
from tests.support import http as SUITE
from tests.support.databases import HOST, start_databases, start_fault_mysql
from tests.support.notify import mock_feishu, wait_for_server


SECRET_CRIT = "chat-notify-critical-secret-82"
SECRET_WARN = "chat-notify-warning-secret-82"
MODEL_API_KEY = "sk-super-secret-model-api-key-never-leak-82"
PROMPT_CANARY = "CANARY_PRIVATE_USER_PROMPT_82"
REPLY_CANARY = "CANARY_PRIVATE_ASSISTANT_REPLY_82"
REASONING_CANARY = "CANARY_PRIVATE_REASONING_THOUGHT_82"

MESSAGE_UPDATE_RULES = {
    "initial-progress": "state <> 'generating' OR sequence = 0",
    "midstream-progress": "state <> 'generating' OR sequence <= 1",
    "progress-and-completion": "sequence <= 1",
    "failed": "state <> 'failed'",
    "interrupted": "state <> 'interrupted'",
}


def server_env():
    env = os.environ.copy()
    excluded = env.get("no_proxy") or env.get("NO_PROXY")
    if excluded != "*":
        excluded = f"{HOST},{excluded}" if excluded else HOST
    env["no_proxy"] = env["NO_PROXY"] = excluded
    return env


class ModelGate:
    def __init__(self, *, partial=None, reply=REPLY_CANARY, reasoning=None, total_tokens=None):
        self.partial = partial
        self.reply = reply
        self.reasoning = reasoning
        self.total_tokens = total_tokens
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

    def _finish_gate(self, stream, gate):
        if stream:
            if gate.reasoning:
                self._send_sse_delta(gate.reasoning, reasoning=True)
            if gate.reply:
                self._send_sse_delta(gate.reply, reasoning=False)
            self.wfile.write(
                b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
            )
            if gate.total_tokens is not None:
                usage = json.dumps({"choices": [], "usage": {"total_tokens": gate.total_tokens}})
                self.wfile.write(f"data: {usage}\n\n".encode("utf-8"))
            self.wfile.write(b'data: [DONE]\n\n')
            self.wfile.flush()
        else:
            msg = {"content": gate.reply}
            if gate.reasoning:
                msg["reasoning_content"] = gate.reasoning
            response = {"choices": [{"message": msg, "finish_reason": "stop"}]}
            if gate.total_tokens is not None:
                response["usage"] = {"total_tokens": gate.total_tokens}
            body = json.dumps(response).encode("utf-8")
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
                        self._finish_gate(stream, gate)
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


def build_chat_config(databases, model_port, feishu, *, server_overrides=None):
    cfg = SUITE.server_config(databases, pool_size=4)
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
    ns = f"{databases.namespace}:notify-chat:{uuid.uuid4().hex}"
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


class FixtureControl(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send_json(self, payload):
        wire = json.dumps(payload).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)

    def do_GET(self):
        if self.path == "/fixture/webhooks":
            self.send_json(self.server.feishu.requests())
        else:
            self.send_error(404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        try:
            payload = json.loads(self.rfile.read(length))
            if self.path == "/fixture/gate":
                prompt = payload["prompt"]
                gates = []
                for options in payload["runs"]:
                    gate = ModelGate(partial=REPLY_CANARY if options.get("partial") else None,
                                     total_tokens=options.get("total_tokens"))
                    if options.get("immediate"):
                        gate.release.set()
                    gates.append(gate)
                self.server.gates[prompt] = gates
                with self.server.model.lock:
                    self.server.model.gates[prompt] = gates.copy()
            elif self.path in ("/fixture/gate-state", "/fixture/release"):
                gate = self.server.gates[payload["prompt"]][payload["run"]]
                if self.path == "/fixture/gate-state":
                    self.send_json({"started": gate.started.is_set(), "finished": gate.released.is_set()})
                    return
                gate.release.set()
            elif self.path in ("/fixture/expire-lease", "/fixture/lease-deadline", "/fixture/restrict-message-update"):
                conversation = payload["conversation_id"]
                if type(conversation) is not int or not 0 < conversation < 2**64:
                    raise ValueError("invalid conversation ID")
                if self.path == "/fixture/expire-lease":
                    self.server.databases.mysql(
                        "UPDATE conversations SET generation_deadline = 1 "
                        f"WHERE id = {conversation};"
                    )
                elif self.path == "/fixture/lease-deadline":
                    deadline = self.server.databases.mysql(
                        "SELECT COALESCE(generation_deadline, 0) FROM conversations "
                        f"WHERE id = {conversation};"
                    )
                    self.send_json({"deadline": int(deadline)})
                    return
                else:
                    rule = MESSAGE_UPDATE_RULES[payload["rule"]]
                    self.server.databases.mysql(
                        "ALTER TABLE messages ADD CONSTRAINT fixture_restrict_message_update "
                        f"CHECK (conversation_id <> {conversation} OR {rule});"
                    )
            elif self.path == "/fixture/stop-mysql" and self.server.fault_mysql:
                self.server.fault_mysql()
            elif self.path == "/fixture/webhooks/clear":
                self.server.feishu.clear()
            else:
                self.send_error(404)
                return
        except (KeyError, IndexError, TypeError, ValueError) as error:
            self.send_error(400, str(error))
            return
        except RuntimeError as error:
            self.send_error(500, str(error))
            return
        self.send_response(204)
        self.end_headers()


@contextmanager
def fixture_control(databases, model, feishu, fault_mysql):
    with ThreadingHTTPServer((HOST, 0), FixtureControl) as server:
        server.databases = databases
        server.model = model
        server.feishu = feishu
        server.fault_mysql = fault_mysql
        server.gates = {}
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            for gates in server.gates.values():
                for gate in gates:
                    gate.release.set()
            server.shutdown()
            thread.join(timeout=5)


SCENARIOS = {
    "UpstreamFailures": {},
    "ModelQueueFull": {"worker_threads": 1, "model_queue_size": 1},
    "GenerationLeaseLost": {"worker_threads": 2, "generation_lease_ms": 1500},
    "QueuedLeaseLostBeforeFirstProgress": {"worker_threads": 1, "model_queue_size": 2,
                                          "generation_lease_ms": 1500},
    "InitialProgressSaveFailed": {"generation_lease_ms": 10000},
    "MidstreamProgressSaveFailed": {"generation_lease_ms": 10000},
    "ProgressAndCompletionSaveFailed": {"generation_lease_ms": 10000},
    "QueuedCancellationSaveFailed": {"worker_threads": 1, "model_queue_size": 1,
                                     "generation_lease_ms": 10000},
    "QueuedQuotaRejectionSaveFailed": {"worker_threads": 1, "model_queue_size": 1,
                                       "site_token_quota": 1, "generation_lease_ms": 10000},
    "QueuedContinuationRestoreFailed": {"worker_threads": 1, "model_queue_size": 1,
                                        "site_token_quota": 1, "generation_lease_ms": 10000},
    "FilteredCases": {},
    "ReplySaveFailed": {"worker_threads": 2, "generation_lease_ms": 10000},
}


def run_case(binary, command, scenario):
    with ExitStack() as stack:
        databases = start_databases(stack)
        outage = scenario == "ReplySaveFailed"
        stop_mysql = None
        if outage:
            mysql = start_fault_mysql(stack, databases)
            databases = mysql.databases
            stop_mysql = mysql.stop
        model = stack.enter_context(mock_model_server())
        feishu = stack.enter_context(mock_feishu())
        control = stack.enter_context(fixture_control(databases, model, feishu, stop_mysql))
        config = build_chat_config(databases, model.server_port, feishu, server_overrides=SCENARIOS[scenario])
        if outage:
            config["mysql"].update(connect_timeout_seconds=1, io_timeout_seconds=2)
        port, process, _ = stack.enter_context(SUITE.server_process(binary, config, env=server_env()))
        wait_for_server(port, process)
        chat = SUITE.Chat(port, process)
        chat.login()
        env = {
            **os.environ, "CHAT_TEST_PORT": str(port), "CHAT_TEST_SESSION_COOKIE": chat.cookie,
            "CHAT_TEST_NOTIFY_CONTROL": str(control.server_port),
        }
        return gtest.run([*command, f"--gtest_filter=ChatNotification.{scenario}"], env=env, timeout=70).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("--reply-save-failed", action="store_true")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a test executable is required")
    scenarios = ["ReplySaveFailed"] if args.reply_save_failed else [name for name in SCENARIOS if name != "ReplySaveFailed"]
    return int(any([run_case(args.server.resolve(), args.command, name) != 0 for name in scenarios]))


if __name__ == "__main__":
    raise SystemExit(main())
