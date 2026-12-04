#!/usr/bin/env python3
"""Run the conversation model and reasoning-effort browser regressions."""

from tests.support.databases import start_databases
from tests.support import http as SSE
from tests.chat.model_restore_fixture import PRIMARY_MODELS, make_models, upstream_server

import argparse
from contextlib import ExitStack
from http.client import HTTPConnection
import json
import os
from pathlib import Path
import subprocess
import threading
import uuid

HERE = Path(__file__).resolve().parent
HOST = SSE.HOST
require = SSE.require
PASSWORD = "model-restore-regression-password"


def run_browser_flows(binary, backend_name, upstream, databases, chromium):
    with upstream.lock:
        upstream.calls.clear()
        upstream.failed_once.clear()
    # Phase 1: full multi-model browser flow (reload, follow-up, regenerate, max effort, multi-conv, branches, race, polling)
    username = f"restore_{uuid.uuid4().hex[:12]}"
    namespace = f"{databases.namespace}:restore:{uuid.uuid4().hex}"
    node_env = {**os.environ}

    saved_state = {}
    with SSE.chat_server(
        binary, upstream, databases,
        models=make_models(upstream.server_port, PRIMARY_MODELS),
        namespace=namespace,
        serve_frontend=True,
    ) as chat:
        # Register a dedicated account for browser tests
        chat.api("/api/auth/register", 201, {"username": username, "password": PASSWORD})
        user_chat = SSE.Chat(chat.port, chat.process)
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
        databases.mysql(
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
            SSE.wait_for("generating message saved", 5, lambda: (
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
    with SSE.chat_server(
        binary, upstream, databases,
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--chromium", required=True, help="Chromium/Chrome executable")
    parser.add_argument("--browser-only", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("provide at least one of --reactor and --proactor")

    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(upstream_server(databases))

        for name, binary in binaries:
            actual = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
            require(actual == name, f"expected {name} binary, got {actual!r}")
            run_browser_flows(binary, name, upstream, databases, args.chromium)


if __name__ == "__main__":
    main()
