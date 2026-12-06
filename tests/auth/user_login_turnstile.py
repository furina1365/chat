#!/usr/bin/env python3
"""Check ordinary login Turnstile in Chromium."""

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
    body = {**REGISTRATION.registration(), "turnstile_token": "register-" + uuid.uuid4().hex}
    REGISTRATION.assert_signed_in(client, body, "not_requested")
    return body["username"]


def browser_regression(binary, databases, model, env, browser, protected, screenshot):
    config = CREDENTIAL.configuration(databases, model, enabled=protected)
    config["auth"]["secure_cookie"] = False
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        client = REGISTRATION.chat_ready(port, process)
        username = register(client)
        args = ["node", HERE / "user-login-turnstile-browser.cjs", f"http://{SSE.HOST}:{port}/",
                browser, "on" if protected else "off"]
        if protected and screenshot:
            args.append(screenshot)
        subprocess.run(args, check=True, timeout=60,
                       env={**env, "CHAT_USER_TEST_USERNAME": username, "CHAT_USER_TEST_PASSWORD": PASSWORD})


def browser_retry_after(binary, databases, model, env, browser, screenshot=None):
    config = CREDENTIAL.configuration(databases, model, enabled=False)
    config["auth"].update(secure_cookie=False, login_attempts=1, login_window_seconds=5)
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        username = register(REGISTRATION.chat_ready(port, process))
        args = ["node", HERE / "user-login-turnstile-browser.cjs", f"http://{SSE.HOST}:{port}/", browser, "rate-limit"]
        if screenshot:
            args.append(screenshot)
        subprocess.run(args, check=True, timeout=60,
                       env={**env, "CHAT_USER_TEST_USERNAME": username, "CHAT_USER_TEST_PASSWORD": PASSWORD})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--browser", type=Path, help="Chrome executable for the Playwright regression")
    parser.add_argument("--screenshot", type=Path, help="capture the enabled ordinary login form")
    parser.add_argument("--case", choices=("browser",), help="run Chromium verification")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    if not args.browser:
        parser.error("pass --browser for browser verification")
    with ExitStack() as stack:
        databases = start_databases(stack)
        for name, binary in binaries:
            assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
            with QUOTA.model_server() as model, REGISTRATION.fixture(
                    ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL.Siteverify)) as siteverify:
                siteverify.tokens = Counter()
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
                for protected in (True, False):
                    browser_regression(binary, databases, model, env, args.browser, protected, args.screenshot)
                browser_retry_after(binary, databases, model, env, args.browser)
                print(f"PASS {name}/browser-user-login-turnstile", flush=True)



if __name__ == "__main__":
    main()
