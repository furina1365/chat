#!/usr/bin/env python3
"""Run the account-switch and account-settings browser scenarios."""

from tests.support.databases import start_databases
from tests.support import http as SSE
from tests.support import credential as CREDENTIAL
from tests.support import registration as REGISTRATION
from tests.support import quota as QUOTA

import argparse
from collections import Counter
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import uuid


HERE = Path(__file__).resolve().parent
PASSWORD = REGISTRATION.PASSWORD



def register(client):
    username = "switch_" + uuid.uuid4().hex[:16]
    client.api("/api/auth/register", 201, {"username": username, "password": PASSWORD})
    return username


def browser_scenarios(binary, name, databases, model, env, chromium, *, scenario=None):
    config = CREDENTIAL.configuration(databases, model, enabled=False)
    config["auth"]["secure_cookie"] = False
    if scenario == "legacy":
        config["auth"]["session_idle_seconds"] = 5
    if scenario == "settings":
        config["auth"]["password_verification_seconds"] = 4
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        ready = REGISTRATION.chat_ready(port, process)
        first, second = register(ready), register(ready)
        browser_env = {**env, "CHAT_FIRST_ACCOUNT": first, "CHAT_SECOND_ACCOUNT": second, "CHAT_PASSWORD": PASSWORD}
        args = ["node", HERE / "account-switch-browser.cjs", f"http://{SSE.HOST}:{port}/", chromium]
        if scenario:
            args.append(scenario)
        subprocess.run(args, env=browser_env, check=True, timeout=60)
    print(f"PASS {name}/account-switch-browser{f'-{scenario}' if scenario else ''}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--chromium", required=True, help="Chrome executable for Playwright")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    with ExitStack() as stack:
        databases = start_databases(stack)
        fixture = REGISTRATION.fixture
        with QUOTA.model_server() as model, \
                fixture(ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL.Siteverify)) as siteverify:
            siteverify.tokens = Counter()
            env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
            for name, binary in binaries:
                assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
                for scenario in ("drafts", None, "legacy", "settings"):
                    browser_scenarios(binary, name, databases, model, env, args.chromium, scenario=scenario)



if __name__ == "__main__":
    main()
