#!/usr/bin/env python3
"""Verify conversation model & reasoning-effort persistence across API and Chromium."""

import argparse
from contextlib import ExitStack
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import subprocess
import threading
import time
import uuid

HERE = Path(__file__).resolve().parent
SSE = runpy.run_path(str(HERE / "test-sse-idle-timeout.py"))
HOST = SSE["HOST"]
DB_PASSWORD = SSE["DB_PASSWORD"]
require = SSE["require"]
PASSWORD = "model-restore-regression-password"


class MockUpstream(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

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


def start_mysql_and_redis(stack):
    mysql, mysql_port = SSE["published_container"](
        stack, "mysql:8.4", 3306,
        "-e", f"MYSQL_ROOT_PASSWORD={DB_PASSWORD}",
        "-e", "MYSQL_DATABASE=sse_test",
        "-e", "MYSQL_USER=sse_test",
        "-e", f"MYSQL_PASSWORD={DB_PASSWORD}",
    )
    redis, redis_port = SSE["published_container"](stack, "redis:8.0-alpine", 6379)
    mysql_client = (
        "exec", "-i", "-e", f"MYSQL_PWD={DB_PASSWORD}", mysql,
        "mysql", "--protocol=tcp", "-h", HOST, "-u", "sse_test", "sse_test",
    )
    SSE["wait_for"]("MySQL", 60, lambda: SSE["docker"](*mysql_client, "-e", "SELECT 1").returncode == 0)
    SSE["docker_output"](*mysql_client, input=(SSE["ROOT"] / "backend/db/schema.sql").read_text())
    SSE["wait_for"]("Redis", 10, lambda: SSE["docker"]("exec", redis, "redis-cli", "ping").stdout.strip() == "PONG")
    return mysql_client, mysql_port, redis_port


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


def assert_message_model(message, expected_provider, expected_model, expected_effort=None):
    if expected_provider is None:
        for field in ("provider", "model", "reasoning_effort"):
            require(field not in message, f"expected {field} to be omitted, got {message}")
        return
    require(message.get("provider") == expected_provider, f"expected provider {expected_provider!r}, got {message}")
    require(message.get("model") == expected_model, f"expected model {expected_model!r}, got {message}")
    if expected_effort is None:
        require("reasoning_effort" not in message, f"expected reasoning_effort omitted, got {message}")
    else:
        require(message.get("reasoning_effort") == expected_effort,
                f"expected reasoning_effort {expected_effort!r}, got {message}")


def verify_api_contract(chat, upstream, mysql_client):
    conv, _ = chat.api("/api/conversations", 201, {"title": "API contract"})
    conv_id = conv["conversation"]["id"]

    # 1. Plain model without reasoning effort
    r1, _ = chat.api("/api/chat", 200, {
        "conversation_id": conv_id,
        "request_id": uuid.uuid4().hex,
        "provider": "openai",
        "model": "gpt-alt",
        "stream": False,
        "content": "hello plain",
    })
    user_id = r1["user_message_id"]
    a1_id = r1["assistant_message_id"]

    view, _ = chat.api(f"/api/conversation?id={conv_id}", 200)
    require(len(view["messages"]) == 2, f"expected 2 messages, got {view}")
    assert_message_model(view["messages"][0], None, None)
    assert_message_model(view["messages"][1], "openai", "gpt-alt", None)

    page, _ = chat.api(f"/api/conversation/messages?conversation_id={conv_id}", 200)
    by_id = {m["id"]: m for m in page["items"]}
    assert_message_model(by_id[user_id], None, None)
    assert_message_model(by_id[a1_id], "openai", "gpt-alt", None)

    ctx, _ = chat.api(f"/api/conversation/context?conversation_id={conv_id}&last_message_id={a1_id}", 200)
    assert_message_model(ctx["items"][0], None, None)
    assert_message_model(ctx["items"][1], "openai", "gpt-alt", None)

    # 2. Regenerate with reasoning-effort model (Max) & switch branches via /api/conversation/select
    r2, _ = chat.api("/api/chat", 200, {
        "conversation_id": conv_id,
        "request_id": uuid.uuid4().hex,
        "provider": "deepseek",
        "model": "deepseek-v4-pro",
        "reasoning_effort": "max",
        "stream": False,
        "regenerate_message_id": user_id,
    })
    a2_id = r2["assistant_message_id"]

    view2, _ = chat.api(f"/api/conversation?id={conv_id}", 200)
    assert_message_model(view2["messages"][0], None, None)
    assert_message_model(view2["messages"][1], "deepseek", "deepseek-v4-pro", "max")

    sel1, _ = chat.api("/api/conversation/select", 200, {"conversation_id": conv_id, "message_id": a1_id})
    assert_message_model(sel1["messages"][0], None, None)
    assert_message_model(sel1["messages"][1], "openai", "gpt-alt", None)

    sel2, _ = chat.api("/api/conversation/select", 200, {"conversation_id": conv_id, "message_id": a2_id})
    assert_message_model(sel2["messages"][1], "deepseek", "deepseek-v4-pro", "max")

    page2, _ = chat.api(f"/api/conversation/messages?conversation_id={conv_id}", 200)
    by_id2 = {m["id"]: m for m in page2["items"]}
    assert_message_model(by_id2[user_id], None, None)
    assert_message_model(by_id2[a1_id], "openai", "gpt-alt", None)
    assert_message_model(by_id2[a2_id], "deepseek", "deepseek-v4-pro", "max")

    ctx2, _ = chat.api(f"/api/conversation/context?conversation_id={conv_id}&last_message_id={a2_id}", 200)
    assert_message_model(ctx2["items"][1], "deepseek", "deepseek-v4-pro", "max")

    # 3. Failed assistant message retains recorded model & effort
    fail_conv, _ = chat.api("/api/conversations", 201, {"title": "Failed reply"})
    fail_id = fail_conv["conversation"]["id"]
    chat.api("/api/chat", 502, {
        "conversation_id": fail_id,
        "request_id": uuid.uuid4().hex,
        "provider": "deepseek",
        "model": "deepseek-v4-flash",
        "reasoning_effort": "max",
        "stream": False,
        "content": "trigger-fail",
    })
    fail_view, _ = chat.api(f"/api/conversation?id={fail_id}", 200)
    require(fail_view["messages"][-1]["state"] == "failed", f"expected failed state, got {fail_view}")
    assert_message_model(fail_view["messages"][-1], "deepseek", "deepseek-v4-flash", "max")

    # 4. Generating and interrupted assistant message retain recorded model & effort
    upstream.slow_started.clear()
    upstream.slow_release.clear()
    gen_conv, _ = chat.api("/api/conversations", 201, {"title": "Generating reply"})
    gen_id = gen_conv["conversation"]["id"]
    req_id = uuid.uuid4().hex

    def stream_slow():
        conn = HTTPConnection(HOST, chat.port, timeout=15)
        try:
            conn.request("POST", "/api/chat", json.dumps({
                "conversation_id": gen_id,
                "request_id": req_id,
                "provider": "deepseek",
                "model": "deepseek-v4-pro",
                "reasoning_effort": "max",
                "stream": True,
                "content": "slow-generate api",
            }), {"Cookie": chat.cookie, "X-Chat-Request": "1", "Content-Type": "application/json"})
            resp = conn.getresponse()
            resp.read()
        except OSError:
            pass
        finally:
            conn.close()

    worker = threading.Thread(target=stream_slow, daemon=True)
    worker.start()
    try:
        require(upstream.slow_started.wait(timeout=5), "slow upstream did not start")
        gen_view, _ = chat.api(f"/api/conversation?id={gen_id}", 200)
        require(gen_view["messages"][-1]["state"] == "generating", f"expected generating state, got {gen_view}")
        assert_message_model(gen_view["messages"][-1], "deepseek", "deepseek-v4-pro", "max")

        chat.api("/api/chat/stop", 200, {"conversation_id": gen_id, "request_id": req_id})
        upstream.slow_release.set()
        worker.join(timeout=5)
        SSE["wait_for"]("interrupted state", 5, lambda: (
            chat.api(f"/api/conversation?id={gen_id}", 200)[0]["messages"][-1]["state"] == "interrupted"
        ))
        int_view, _ = chat.api(f"/api/conversation?id={gen_id}", 200)
        assert_message_model(int_view["messages"][-1], "deepseek", "deepseek-v4-pro", "max")
    finally:
        upstream.slow_release.set()
        worker.join(timeout=5)

    # 5. Legacy assistant message without model columns omits provider/model/reasoning_effort across all 4 endpoints
    legacy_conv, _ = chat.api("/api/conversations", 201, {"title": "Legacy history"})
    legacy_id = legacy_conv["conversation"]["id"]
    leg_r, _ = chat.api("/api/chat", 200, {
        "conversation_id": legacy_id,
        "request_id": uuid.uuid4().hex,
        "provider": "openai",
        "model": "gpt-alt",
        "stream": False,
        "content": "legacy question",
    })
    leg_a_id = leg_r["assistant_message_id"]
    SSE["docker_output"](
        *mysql_client,
        "-e",
        f"UPDATE messages SET model_provider=NULL, model_name=NULL, reasoning_effort=NULL WHERE id={int(leg_a_id)};",
    )
    leg_view, _ = chat.api(f"/api/conversation?id={legacy_id}", 200)
    assert_message_model(leg_view["messages"][0], None, None)
    assert_message_model(leg_view["messages"][1], None, None)
    leg_sel, _ = chat.api("/api/conversation/select", 200, {"conversation_id": legacy_id, "message_id": leg_a_id})
    assert_message_model(leg_sel["messages"][1], None, None)
    leg_page, _ = chat.api(f"/api/conversation/messages?conversation_id={legacy_id}", 200)
    for item in leg_page["items"]:
        assert_message_model(item, None, None)
    leg_ctx, _ = chat.api(f"/api/conversation/context?conversation_id={legacy_id}&last_message_id={leg_a_id}", 200)
    for item in leg_ctx["items"]:
        assert_message_model(item, None, None)


def run_browser_flows(binary, backend_name, upstream, mysql_client, mysql_port, redis_port, chromium):
    with upstream.lock:
        upstream.calls.clear()
        upstream.failed_once.clear()
    primary_specs = [
        ("alpha", "default-plain", "openai-completions"),
        ("openai", "gpt-alt", "openai-completions"),
        ("deepseek", "deepseek-v4-pro", "openai-completions"),
        ("deepseek", "deepseek-v4-flash", "openai-completions"),
    ]
    # Phase 1: full multi-model browser flow (reload, follow-up, regenerate, max effort, multi-conv, branches, race, polling)
    username = f"restore_{uuid.uuid4().hex[:12]}"
    namespace = f"restore-browser:{uuid.uuid4().hex}"
    node_env = {**os.environ}

    saved_state = {}
    with SSE["chat_server"](
        binary, upstream, mysql_port, redis_port,
        models=make_models(upstream.server_port, primary_specs),
        namespace=namespace,
        serve_frontend=True,
    ) as chat:
        # Register a dedicated account for browser tests
        chat.api("/api/auth/register", 201, {"username": username, "password": PASSWORD})
        user_chat = SSE["Chat"](chat.port, chat.process)
        _, cookie = user_chat.api("/api/auth/login", 200, {"identifier": username, "password": PASSWORD})
        user_chat.cookie = cookie.split(";", 1)[0]

        # Pre-seed a legacy conversation with NULL model columns for Phase 2 check
        legacy_conv, _ = user_chat.api("/api/conversations", 201, {"title": "Legacy no-model conversation"})
        legacy_id = legacy_conv["conversation"]["id"]
        leg_reply, _ = user_chat.api("/api/chat", 200, {
            "conversation_id": legacy_id,
            "request_id": uuid.uuid4().hex,
            "provider": "openai",
            "model": "gpt-alt",
            "stream": False,
            "content": "legacy prompt",
        })
        SSE["docker_output"](
            *mysql_client,
            "-e",
            f"UPDATE messages SET model_provider=NULL, model_name=NULL, reasoning_effort=NULL WHERE id={int(leg_reply['assistant_message_id'])};",
        )

        # Pre-seed a slow-generating conversation for polling manual-override protection test
        poll_conv, _ = user_chat.api("/api/conversations", 201, {"title": "Polling conversation"})
        poll_id = poll_conv["conversation"]["id"]
        upstream.slow_started.clear()
        upstream.slow_release.clear()

        def run_slow_poll_chat():
            conn = HTTPConnection(HOST, chat.port, timeout=30)
            try:
                conn.request("POST", "/api/chat", json.dumps({
                    "conversation_id": poll_id,
                    "request_id": uuid.uuid4().hex,
                    "provider": "openai",
                    "model": "gpt-alt",
                    "stream": True,
                    "content": "slow-generate browser poll",
                }), {"Cookie": user_chat.cookie, "X-Chat-Request": "1", "Content-Type": "application/json"})
                resp = conn.getresponse()
                resp.read()
            except OSError:
                pass
            finally:
                conn.close()

        slow_thread = threading.Thread(target=run_slow_poll_chat, daemon=True)
        slow_thread.start()
        try:
            require(upstream.slow_started.wait(timeout=5), "slow poll upstream did not start")
            SSE["wait_for"]("generating message saved", 5, lambda: (
                len(user_chat.api(f"/api/conversation?id={poll_id}", 200)[0]["messages"]) == 2
            ))
            browser_env = {
                **node_env,
                "CHAT_USERNAME": username,
                "CHAT_PASSWORD": PASSWORD,
                "CHAT_POLL_CONVERSATION_ID": poll_id,
                "CHAT_UPSTREAM_CONTROL_URL": f"http://{HOST}:{upstream.server_port}/control/release-slow",
            }
            out = subprocess.check_output(
                ["node", str(HERE / "conversation-model-restore-browser.cjs"),
                 f"http://{HOST}:{chat.port}/", chromium, "primary"],
                env=browser_env, text=True, timeout=90,
            )
            saved_state = json.loads(out.strip().splitlines()[-1])
        finally:
            upstream.slow_release.set()
            slow_thread.join(timeout=5)

    # Verify mock upstream observed the expected model & effort payloads from Phase 1
    with upstream.lock:
        calls = list(upstream.calls)
    expected_calls = [
        ("plain turn 2", "gpt-alt", None),
        ("max turn 2", "deepseek-v4-pro", "max"),
    ]
    for prompt_text, expected_model, expected_effort in expected_calls:
        matching = [c for c in calls if c["last_user"] == prompt_text]
        require(len(matching) >= 2, f"expected send + regenerate calls for {prompt_text!r}, got {matching}")
        for call in matching:
            require(call["model"] == expected_model and call["reasoning_effort"] == expected_effort,
                    f"upstream mismatch for {prompt_text!r}: {call}")

    regen_fail_calls = [(c["model"], c["reasoning_effort"]) for c in calls if c["last_user"] == "regen fail-once prompt"]
    require(regen_fail_calls == [
        ("gpt-alt", None),
        ("deepseek-v4-pro", "max"),
        ("deepseek-v4-pro", "max"),
    ], f"expected initial gpt-alt + failed/retried deepseek-v4-pro max calls, got {regen_fail_calls}")

    pre_meta_calls = [(c["model"], c["reasoning_effort"]) for c in calls if c["last_user"] == "pre-meta manual switch"]
    require(pre_meta_calls == [("gpt-alt", None)], f"expected pre-meta send on gpt-alt, got {pre_meta_calls}")

    after_pre_meta_calls = [(c["model"], c["reasoning_effort"]) for c in calls if c["last_user"] == "after pre-meta switch"]
    require(after_pre_meta_calls == [("deepseek-v4-flash", "max")],
            f"expected follow-up send on deepseek-v4-flash max, got {after_pre_meta_calls}")

    # Phase 2: restart server with retired model (`gpt-alt` removed) and effort-stripped `deepseek-v4-pro`
    retired_specs = [
        ("deepseek", "deepseek-v4-flash", "openai-completions"),
        ("deepseek", "deepseek-v4-pro", "openai-responses"),
    ]
    with SSE["chat_server"](
        binary, upstream, mysql_port, redis_port,
        models=make_models(upstream.server_port, retired_specs),
        namespace=namespace,
        serve_frontend=True,
    ) as chat:
        browser_env = {
            **node_env,
            "CHAT_USERNAME": username,
            "CHAT_PASSWORD": PASSWORD,
            "CHAT_RETIRED_CONV_ID": saved_state["plainConvId"],
            "CHAT_STRIPPED_EFFORT_CONV_ID": saved_state["maxConvId"],
            "CHAT_LEGACY_CONV_ID": legacy_id,
        }
        subprocess.run(
            ["node", str(HERE / "conversation-model-restore-browser.cjs"),
             f"http://{HOST}:{chat.port}/", chromium, "fallback"],
            env=browser_env, check=True, timeout=60,
        )
    print(f"PASS {backend_name}/browser-model-restore", flush=True)


def run_backend(backend_name, binary, upstream, mysql_client, mysql_port, redis_port, chromium):
    reported = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
    require(reported == backend_name, f"expected {backend_name} binary, got {reported!r}")

    primary_specs = [
        ("alpha", "default-plain", "openai-completions"),
        ("openai", "gpt-alt", "openai-completions"),
        ("deepseek", "deepseek-v4-pro", "openai-completions"),
        ("deepseek", "deepseek-v4-flash", "openai-completions"),
    ]
    with SSE["chat_server"](
        binary, upstream, mysql_port, redis_port,
        models=make_models(upstream.server_port, primary_specs),
    ) as chat:
        verify_api_contract(chat, upstream, mysql_client)
    print(f"PASS {backend_name}/api-history-model-fields", flush=True)

    if chromium:
        run_browser_flows(binary, backend_name, upstream, mysql_client, mysql_port, redis_port, chromium)
    else:
        print(f"SKIP {backend_name}/browser-model-restore (pass --chromium to run browser tests)", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--chromium", default=None,
                        help="path to Chromium/Chrome binary to also run browser regressions (requires playwright-core on NODE_PATH)")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("provide at least one of --reactor and --proactor")

    with ExitStack() as stack:
        mysql_client, mysql_port, redis_port = start_mysql_and_redis(stack)
        upstream = stack.enter_context(ThreadingHTTPServer((HOST, 0), MockUpstream))
        upstream.lock = threading.Lock()
        upstream.calls = []
        upstream.failed_once = set()
        upstream.slow_started = threading.Event()
        upstream.slow_release = threading.Event()
        thread = threading.Thread(target=upstream.serve_forever, daemon=True)
        thread.start()
        stack.callback(thread.join)
        stack.callback(upstream.shutdown)

        for name, binary in binaries:
            run_backend(name, binary, upstream, mysql_client, mysql_port, redis_port, args.chromium)


if __name__ == "__main__":
    main()
