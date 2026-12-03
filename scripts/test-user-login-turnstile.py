#!/usr/bin/env python3
"""Check ordinary login Turnstile through real HTTP and the browser."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing
from hashlib import sha256
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import subprocess
import threading
import uuid


HERE = Path(__file__).resolve().parent
CREDENTIAL = runpy.run_path(str(HERE / "test-chat-credential.py"))
REGISTRATION = CREDENTIAL["REGISTRATION"]
SSE = CREDENTIAL["SSE"]
PASSWORD = REGISTRATION["PASSWORD"]


def login(client, username, status=200, *, token=None, password=PASSWORD, code=None):
    body = {"identifier": username, "password": password}
    if token is not None:
        body["turnstile_token"] = token
    result, cookie = client.api("/api/auth/login", status, body)
    if code:
        assert result["code"] == code and cookie is None, (result, cookie)
    return result, cookie


def register(client):
    body = {**REGISTRATION["registration"](), "turnstile_token": "register-" + uuid.uuid4().hex}
    REGISTRATION["assert_signed_in"](client, body, "not_requested")
    return body["username"]


def challenge_required(binary, databases, model, siteverify, env):
    config = CREDENTIAL["configuration"](databases, model)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        account = REGISTRATION["chat_ready"](port, process)
        username = register(account)
        client = SSE.Chat(port, process)
        before = siteverify.tokens.copy()
        for token in (None, 123, "x" * 2049):
            login(client, username, 403, token=token, code="turnstile_failed")
        assert siteverify.tokens == before, siteverify.tokens


def enabled_login(binary, databases, model, env):
    config = CREDENTIAL["configuration"](databases, model, uses=1)
    config["server"]["business_threads"] = 1
    config["mysql"]["pool_size"] = 1
    config["auth"]["login_attempts"] = 20
    with databases.redis_acl_user() as redis_user, ExitStack() as stack:
        config["redis"].update(redis_user)
        port, process, _ = stack.enter_context(SSE.server_process(binary, config, env=env))
        client = REGISTRATION["chat_ready"](port, process)
        first = register(client)
        previous, _ = client.api("/api/auth/me", 200)
        other = SSE.Chat(port, process)
        second = register(other)
        for token in ("register-wrong-action", "admin_login-wrong-action", "chat-wrong-action",
                      "login-invalid", "login-wrong-host"):
            login(client, second, 403, token=token, code="turnstile_failed")
        login(client, second, 503, token="login-unavailable", code="turnstile_unavailable")
        login(client, second, 401, token="login-bad-password", password="wrong password", code="invalid_credentials")
        login(client, second, 403, token="login-bad-password", code="turnstile_failed")
        databases.redis("ACL", "SETUSER", redis_user["username"], "-hset")
        try:
            login(client, second, 503, token="login-session-unavailable", code="unavailable")
        finally:
            databases.redis("ACL", "SETUSER", redis_user["username"], "+hset")
        assert client.api("/api/auth/me", 200)[0] == previous
        client.api("/api/chat", 200, CREDENTIAL["QUOTA"]["question"](client, "grant-after-failed-switch"))

        result, cookie = login(client, second, token="login-success")
        assert result["user"]["username"] == second and result["session_id"] != previous["session_id"], result
        assert cookie and all(flag in cookie for flag in ("HttpOnly", "SameSite=Lax", "Path=/")), cookie
        client.api("/api/auth/me", 401)
        client.cookie = cookie.split(";", 1)[0]
        assert client.api("/api/auth/me", 200)[0] == result
        assert other.api("/api/auth/me", 200)[0]["user"]["username"] == second
        client.api("/api/chat", 200, CREDENTIAL["QUOTA"]["question"](client, "first-chat-after-login"))
        exhausted, _ = client.api("/api/chat", 403, CREDENTIAL["QUOTA"]["question"](client, "exhausted-login-grant"))
        assert exhausted["code"] == "chat_credential_required", exhausted

        client.api("/api/auth/logout", 200, {})
        client.api("/api/auth/me", 401)
        login(client, second, 403, token="login-success", code="turnstile_failed")
        login(client, first, 403, code="turnstile_failed")
        assert login(client, second, token="login-after-logout")[1] != cookie


def verification_does_not_block_history(binary, databases, model, siteverify, env):
    config = CREDENTIAL["configuration"](databases, model)
    config["server"]["business_threads"] = 1
    config["mysql"]["pool_size"] = 1
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        username = register(client)
        siteverify.login_waiting = threading.Barrier(3)
        siteverify.login_release = threading.Event()
        with ThreadPoolExecutor(max_workers=2) as callers:
            pending = [callers.submit(login, SSE.Chat(port, process), username, 401, token=f"login-slow-{i}",
                                      password="wrong password", code="invalid_credentials") for i in range(2)]
            try:
                siteverify.login_waiting.wait(4)
                client.api("/api/conversations", 200)
                client.api("/api/auth/me", 200)
                client.api("/api/auth/sessions", 200)
                assert not any(future.done() for future in pending), "history or session queries waited for Siteverify"
            finally:
                siteverify.login_release.set()
            for future in pending:
                future.result(timeout=5)


def rate_limited_and_disabled(binary, databases, model, siteverify, env):
    config = CREDENTIAL["configuration"](databases, model)
    config["auth"]["login_attempts"] = 1
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        username = register(client)
        login(client, username, 403, code="turnstile_failed")
        login(client, username, 429, token="login-rate-limited", code="rate_limited")
        assert not siteverify.tokens["login-rate-limited"], siteverify.tokens

    config = CREDENTIAL["configuration"](databases, model, enabled=False)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        username = register(client)
        before = siteverify.tokens.copy()
        login(client, username, 401, password="wrong password", code="invalid_credentials")
        assert login(client, username)[1]
        assert siteverify.tokens == before, siteverify.tokens


def overlapping_rate_limits(binary, databases, model, env):
    config = CREDENTIAL["configuration"](databases, model, enabled=False)
    config["auth"]["login_attempts"] = 1
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        username = register(REGISTRATION["chat_ready"](port, process))
        prefix = config["auth"]["key_namespace"] + ":login:"
        global_key = prefix + "global"
        identifier_key = prefix + sha256(username.encode()).hexdigest()

        def seconds_left(key):
            ttl_ms = int(databases.redis("PTTL", key))
            assert ttl_ms > 0, ttl_ms
            return (ttl_ms + 999) // 1000

        for global_count, global_ttl, identifier_ttl, blocking_key, final_identifier_count in (
            (100, "3500", "8500", identifier_key, "1"),
            (100, "8500", "3500", global_key, "1"),
            (99, "8500", "3500", global_key, "2"),
            (98, "8500", "3500", identifier_key, "2"),
        ):
            assert databases.redis("SET", global_key, str(global_count), "PX", global_ttl) == "OK"
            assert databases.redis("SET", identifier_key, "1", "PX", identifier_ttl) == "OK"
            before = seconds_left(blocking_key)
            with closing(HTTPConnection(SSE.HOST, port, timeout=5)) as connection:
                connection.request("POST", "/api/auth/login", json.dumps({"identifier": username, "password": PASSWORD}),
                                   {"X-Chat-Request": "1", "Content-Type": "application/json"})
                response = connection.getresponse()
                body = json.loads(response.read())
                assert response.status == 429 and body["code"] == "rate_limited", (response.status, body)
                wait = int(response.getheader("Retry-After"))
                after = seconds_left(blocking_key)
                assert after <= wait <= before, (after, wait, before)
                assert body["error"] == f"操作过于频繁，请在 {wait} 秒后重试。", body
            assert databases.redis("GET", global_key) == str(global_count + 1)
            assert databases.redis("GET", identifier_key) == final_identifier_count


def browser_regression(binary, databases, model, env, browser, protected, screenshot):
    config = CREDENTIAL["configuration"](databases, model, enabled=protected)
    config["auth"]["secure_cookie"] = False
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        username = register(client)
        args = ["node", HERE / "user-login-turnstile-browser.cjs", f"http://{SSE.HOST}:{port}/",
                browser, "on" if protected else "off"]
        if protected and screenshot:
            args.append(screenshot)
        subprocess.run(args, check=True, timeout=60,
                       env={**env, "CHAT_USER_TEST_USERNAME": username, "CHAT_USER_TEST_PASSWORD": PASSWORD})


def browser_retry_after(binary, databases, model, env, browser, screenshot=None):
    config = CREDENTIAL["configuration"](databases, model, enabled=False)
    config["auth"].update(secure_cookie=False, login_attempts=1, login_window_seconds=5)
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        username = register(REGISTRATION["chat_ready"](port, process))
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
    parser.add_argument("--case", choices=("http", "browser"), help="run just one regression seam")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    if (args.case == "browser" or args.screenshot) and not args.browser:
        parser.error("pass --browser for browser verification")
    with ExitStack() as stack:
        databases = SSE.start_databases(stack)
        for name, binary in binaries:
            assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
            with CREDENTIAL["QUOTA"]["model_server"]() as model, REGISTRATION["fixture"](
                    ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL["Siteverify"])) as siteverify:
                siteverify.tokens = Counter()
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
                if args.case != "browser":
                    challenge_required(binary, databases, model, siteverify, env)
                    enabled_login(binary, databases, model, env)
                    verification_does_not_block_history(binary, databases, model, siteverify, env)
                    rate_limited_and_disabled(binary, databases, model, siteverify, env)
                    overlapping_rate_limits(binary, databases, model, env)
                    print(f"PASS {name}/http-user-login-turnstile", flush=True)
                if args.browser and args.case != "http":
                    for protected in (True, False):
                        browser_regression(binary, databases, model, env, args.browser, protected, args.screenshot)
                    browser_retry_after(binary, databases, model, env, args.browser)
                    print(f"PASS {name}/browser-user-login-turnstile", flush=True)


if __name__ == "__main__":
    main()
