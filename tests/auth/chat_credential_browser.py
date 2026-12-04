#!/usr/bin/env python3
"""Run Chromium chat credential regressions against isolated Reactor or Proactor servers."""

from tests.support.databases import start_databases
from tests.support import http as SSE
from tests.support import credential as CREDENTIAL
from tests.support import registration as REGISTRATION
from tests.support import quota as QUOTA

import argparse
from collections import Counter
from contextlib import ExitStack
from copy import deepcopy
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import time


HERE = Path(__file__).resolve().parent
TTL = 6


class BrowserModel(QUOTA.Model):
    def stream(self, question, request):
        if question not in ("browser-capped", "finish-after-expiry", "stop-after-expiry"):
            return super().stream(question, request)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.event({"choices": [{"delta": {"content": "answer"}}]})
        if question == "finish-after-expiry":
            time.sleep(TTL + 0.5)
        if question == "stop-after-expiry":
            time.sleep(TTL + 3)
        reason = "length" if question == "browser-capped" else "stop"
        self.event({"choices": [{"delta": {}, "finish_reason": reason}]})
        self.wfile.write(b"data: [DONE]\n\n")


def scenarios(binary, name, databases, model, env, chrome, *, protected):
    config = CREDENTIAL.configuration(databases, model, enabled=protected, ttl=TTL, uses=2)
    config["auth"]["secure_cookie"] = False
    config["models"][0]["timeout_ms"] = (TTL + 8) * 1000
    config["models"][0]["stream_idle_timeout_ms"] = (TTL + 6) * 1000
    with ExitStack() as servers:
        port, process, _ = servers.enter_context(SSE.server_process(binary, config, env=env, serve_frontend=True))
        REGISTRATION.chat_ready(port, process)
        session_port, session_process = port, process
        if protected:
            # Seed pre-upgrade sessions for scenarios that start without a grant.
            legacy = deepcopy(config)
            legacy["server"]["port"] = REGISTRATION.server_config(databases)["server"]["port"]
            legacy["auth"]["turnstile"]["enabled"] = False
            session_port, session_process, _ = servers.enter_context(SSE.server_process(binary, legacy, env=env))
        client = REGISTRATION.chat_ready(session_port, session_process)
        username = CREDENTIAL.sign_in(client)
        browser_env = {
            **env, "CHAT_BROWSER_TEST_USERNAME": username, "CHAT_BROWSER_TEST_PASSWORD": REGISTRATION.PASSWORD,
        }
        subprocess.run(
            ["node", HERE / "chat-credential-browser.cjs", f"http://{SSE.HOST}:{port}/", chrome,
             str(TTL) if protected else "off", f"http://{SSE.HOST}:{session_port}/"],
            env=browser_env, check=True, timeout=120,
        )
        if protected:
            assert model.calls["response-lost"] == 1, model.calls
        print(f"PASS {name}/browser-chat-credential/{'enabled' if protected else 'disabled'}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--chromium", required=True, help="path to a Chromium or Chrome executable")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    with ExitStack() as stack:
        databases = start_databases(stack)
        for name, binary in binaries:
            assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
            fixture = REGISTRATION.fixture
            with fixture(ThreadingHTTPServer((SSE.HOST, 0), BrowserModel)) as model, \
                    fixture(ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL.Siteverify)) as siteverify:
                model.calls = Counter()
                model.gates = {}
                siteverify.tokens = Counter()
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
                for protected in (True, False):
                    scenarios(binary, name, databases, model, env, args.chromium, protected=protected)


if __name__ == "__main__":
    main()
