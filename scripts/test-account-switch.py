#!/usr/bin/env python3
"""Exercise ordinary account switching against isolated Reactor and Proactor servers."""

import argparse
from collections import Counter
from contextlib import ExitStack
import hashlib
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import runpy
import subprocess
import time
import uuid


HERE = Path(__file__).resolve().parent
CREDENTIAL = runpy.run_path(str(HERE / "test-chat-credential.py"))
REGISTRATION = CREDENTIAL["REGISTRATION"]
SSE = CREDENTIAL["SSE"]
PASSWORD = REGISTRATION["PASSWORD"]
ADMIN_PASSWORD = "isolated account switch admin password"


def configure_admin(config):
    salt = uuid.uuid4().hex
    digest = hashlib.scrypt(ADMIN_PASSWORD.encode(), salt=salt.encode(), n=32768, r=8, p=3,
                            maxmem=64 * 1024 * 1024, dklen=32).hex()
    config["auth"]["admin_password_hash"] = f"scrypt$32768$8$3${salt}${digest}"


def register(client, *, protected=False):
    username = "switch_" + uuid.uuid4().hex[:16]
    body = {"username": username, "password": PASSWORD}
    if protected:
        body["turnstile_token"] = "register-" + uuid.uuid4().hex
    client.api("/api/auth/register", 201, body)
    return username


def login(client, username, *, password=PASSWORD, status=200):
    return client.api("/api/auth/login", status, {"identifier": username, "password": password,
                                                  "turnstile_token": "login-" + uuid.uuid4().hex})


def cookie_value(set_cookie):
    return set_cookie.split(";", 1)[0]


def check_account(client, username):
    data, _ = client.api("/api/auth/me", 200)
    assert data["user"]["username"] == username, data


def session_isolation(port, process):
    browser = REGISTRATION["chat_ready"](port, process)
    first, second = register(browser, protected=True), register(browser, protected=True)
    backup = SSE.Chat(port, process)
    backup.cookie = cookie_value(login(backup, first)[1])
    original = SSE.Chat(port, process)
    original.cookie = cookie_value(login(original, first)[1])
    _, admin_cookie = browser.api("/api/admin/login", 200, {"password": ADMIN_PASSWORD,
                                                            "turnstile_token": "admin_login-" + uuid.uuid4().hex})
    browser.cookie = f"{original.cookie}; {cookie_value(admin_cookie)}"

    failure, cookie = login(browser, second, password="incorrect password", status=401)
    assert failure["code"] == "invalid_credentials" and cookie is None, failure
    check_account(browser, first)
    request = CREDENTIAL["question"](browser, "first session survives failed switch")
    browser.api("/api/chat", 200, request)

    _, replacement = login(browser, second)
    browser.cookie = f"{cookie_value(replacement)}; {cookie_value(admin_cookie)}"
    check_account(browser, second)
    original.api("/api/auth/me", 401)
    original.api("/api/chat", 401, request)
    check_account(backup, first)
    request = CREDENTIAL["question"](backup, "other device survives successful switch")
    backup.api("/api/chat", 200, request)
    browser.api("/api/admin/me", 200)


def idle_expiry(port, process):
    client = REGISTRATION["chat_ready"](port, process)
    username = register(client, protected=True)
    _, session_cookie = login(client, username)
    client.cookie = cookie_value(session_cookie)
    for _ in range(3):
        time.sleep(1.1)
        account, cookie = client.api("/api/auth/me", 200)
        assert account["user"]["username"] == username and cookie is None, (account, cookie)
    time.sleep(3.2)
    client.api("/api/auth/me", 401)


def browser_scenarios(binary, name, ports, model, env, chromium):
    config = CREDENTIAL["configuration"](ports, model, enabled=False)
    config["auth"]["secure_cookie"] = False
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        ready = REGISTRATION["chat_ready"](port, process)
        first, second = register(ready), register(ready)
        browser_env = {**env, "CHAT_FIRST_ACCOUNT": first, "CHAT_SECOND_ACCOUNT": second, "CHAT_PASSWORD": PASSWORD}
        subprocess.run(["node", HERE / "account-switch-browser.cjs", f"http://{SSE.HOST}:{port}/", chromium],
                       env=browser_env, check=True, timeout=60)
    print(f"PASS {name}/account-switch-browser", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--chromium", help="also run the Chromium regressions")
    parser.add_argument("--browser-only", action="store_true", help="skip the HTTP regression")
    args = parser.parse_args()
    if args.browser_only and not args.chromium:
        parser.error("--browser-only requires --chromium")
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    with ExitStack() as stack:
        ports = SSE.start_databases(stack)
        fixture = REGISTRATION["fixture"]
        with CREDENTIAL["QUOTA"]["model_server"]() as model, \
                fixture(ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL["Siteverify"])) as siteverify:
            siteverify.tokens = Counter()
            env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
            for name, binary in binaries:
                assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
                if not args.browser_only:
                    config = CREDENTIAL["configuration"](ports, model)
                    configure_admin(config)
                    with SSE.server_process(binary, config, env=env) as (port, process, _):
                        session_isolation(port, process)
                    print(f"PASS {name}/account-switch-session-isolation", flush=True)
                    config["auth"]["session_idle_seconds"] = 3
                    with SSE.server_process(binary, config, env=env) as (port, process, _):
                        idle_expiry(port, process)
                    print(f"PASS {name}/account-switch-idle-expiry", flush=True)
                if args.chromium:
                    browser_scenarios(binary, name, ports, model, env, args.chromium)


if __name__ == "__main__":
    main()
