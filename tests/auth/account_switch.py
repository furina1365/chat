#!/usr/bin/env python3
"""Exercise ordinary account switching against isolated Reactor and Proactor servers."""

from tests.support import http as SSE
from tests.support import credential as CREDENTIAL
from tests.support import registration as REGISTRATION
from tests.support import quota as QUOTA

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import socket
from socketserver import StreamRequestHandler, ThreadingTCPServer
import subprocess
import threading
import time
import uuid


HERE = Path(__file__).resolve().parent
PASSWORD = REGISTRATION.PASSWORD
ADMIN_PASSWORD = "isolated account switch admin password"


def redis_reply(stream):
    header = stream.readline()
    if header.startswith(b"$"):
        size = int(header[1:])
        return header + (stream.read(size + 2) if size >= 0 else b"")
    if header.startswith(b"*"):
        return header + b"".join(redis_reply(stream) for _ in range(int(header[1:])))
    return header


class RedisSessionOutcomeGate(StreamRequestHandler):
    def handle(self):
        with socket.create_connection((SSE.HOST, self.server.redis_port)) as upstream, upstream.makefile("rb") as replies:
            try:
                while header := self.rfile.readline():
                    wire = [header]
                    arguments = []
                    for _ in range(int(header[1:])):
                        size = self.rfile.readline()
                        argument = self.rfile.read(int(size[1:]) + 2)
                        arguments.append(argument[:-2])
                        wire.extend((size, argument))
                    fault = None
                    if arguments[0] == b"EVAL" and b"local previous_expiry=" in arguments[1]:
                        with self.server.lock:
                            if self.server.faults:
                                fault = self.server.faults.pop(0)
                    if fault == "reject-retry":
                        self.request.sendall(b"-ERR injected unavailable retry\r\n")
                        continue
                    upstream.sendall(b"".join(wire))
                    reply = redis_reply(replies)
                    if fault == "drop-after-write":
                        self.server.write_applied = reply.startswith(b":") and int(reply[1:]) > 0
                        return
                    if not reply:
                        return
                    self.request.sendall(reply)
            except OSError:
                pass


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
    browser = REGISTRATION.chat_ready(port, process)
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
    request = CREDENTIAL.question(browser, "first session survives failed switch")
    browser.api("/api/chat", 200, request)

    _, replacement = login(browser, second)
    old_renewal = original.cookie.replace("=", "_renewal=", 1)
    browser.cookie = f"{cookie_value(replacement)}; {old_renewal}; {cookie_value(admin_cookie)}"
    check_account(browser, second)
    original.api("/api/auth/me", 401)
    original.api("/api/chat", 401, request)
    check_account(backup, first)
    request = CREDENTIAL.question(backup, "other device survives successful switch")
    backup.api("/api/chat", 200, request)
    browser.api("/api/admin/me", 200)


def idle_expiry(port, process):
    client = REGISTRATION.chat_ready(port, process)
    username = register(client, protected=True)
    _, session_cookie = login(client, username)
    client.cookie = cookie_value(session_cookie)
    for _ in range(3):
        time.sleep(1.1)
        account, cookie = client.api("/api/auth/me", 200)
        assert account["user"]["username"] == username, account
        assert cookie_value(cookie) == cookie_value(session_cookie).replace("=", "_renewal=", 1), cookie
        assert "Max-Age=3" in cookie and "HttpOnly" in cookie, cookie
        client.cookie = cookie_value(cookie)
    time.sleep(3.2)
    client.api("/api/auth/me", 401)


def overlapping_switch(port, process, siteverify, late_kind):
    setup = REGISTRATION.chat_ready(port, process)
    first, winner_name = register(setup, protected=True), register(setup, protected=True)
    late_name = register(setup, protected=True) if late_kind == "login" else "late_" + uuid.uuid4().hex[:16]
    winner = SSE.Chat(port, process)
    late = SSE.Chat(port, process)
    winner.cookie = late.cookie = cookie_value(login(winner, first)[1])
    account_field = "identifier" if late_kind == "login" else "username"
    late_request = {account_field: late_name, "password": PASSWORD,
                    "turnstile_token": f"{late_kind}-slow-{uuid.uuid4().hex}"}

    siteverify.login_waiting = threading.Barrier(2)
    siteverify.login_release = threading.Event()
    with ThreadPoolExecutor(max_workers=1) as callers:
        pending = callers.submit(late.api, f"/api/auth/{late_kind}", 409, late_request)
        try:
            siteverify.login_waiting.wait(4)
            winner.cookie = cookie_value(login(winner, winner_name)[1])
        finally:
            siteverify.login_release.set()
        rejected, cookie = pending.result(timeout=5)
    assert rejected["code"] == "session_changed" and cookie is None, (rejected, cookie)
    if late_kind == "register":
        assert rejected["user"]["username"] == late_name, rejected
    check_account(winner, winner_name)
    late.api("/api/auth/me", 401)

    # A new attempt with the same stale Cookie requires deliberate recovery and normal verification.
    denied, _ = login(late, late_name, status=409)
    assert denied["code"] == "session_changed", denied
    recovery = {"identifier": late_name, "password": PASSWORD, "recover_session": True}
    failed, cookie = late.api("/api/auth/login", 403, {**recovery, "turnstile_token": "login-invalid"})
    assert failed["code"] == "turnstile_failed" and cookie is None, failed
    _, replacement = late.api("/api/auth/login", 200, {**recovery, "turnstile_token": "login-" + uuid.uuid4().hex})
    late.cookie = cookie_value(replacement)
    check_account(late, late_name)
    check_account(winner, winner_name)


def lost_redis_outcome(binary, databases, model, env):
    with REGISTRATION.fixture(ThreadingTCPServer((SSE.HOST, 0), RedisSessionOutcomeGate)) as redis:
        redis.redis_port = databases.redis_port
        redis.lock = threading.Lock()
        redis.faults = []
        config = CREDENTIAL.configuration(databases, model)
        config["redis"]["port"] = redis.server_address[1]
        with SSE.server_process(binary, config, env=env) as (port, process, _):
            client = REGISTRATION.chat_ready(port, process)
            first, target = register(client, protected=True), register(client, protected=True)
            for method, error_code in (("login", "outcome_unknown"), ("register", "registration_session_outcome_unknown")):
                client.cookie = cookie_value(login(SSE.Chat(port, process), first)[1])
                username = target if method == "login" else "unknown_" + uuid.uuid4().hex[:16]
                field = "identifier" if method == "login" else "username"
                body = {field: username, "password": PASSWORD, "turnstile_token": f"{method}-{uuid.uuid4().hex}"}
                redis.write_applied = False
                with redis.lock:
                    redis.faults = ["drop-after-write", "reject-retry"]
                failure, cookie = client.api(f"/api/auth/{method}", 503, body)
                assert redis.write_applied and not redis.faults
                assert failure["code"] == error_code and cookie is None, (failure, cookie)
                if method == "register":
                    assert failure["user"]["username"] == username, failure
                client.api("/api/auth/me", 401)
                client.cookie = cookie_value(client.api("/api/auth/login", 200, {
                    "identifier": username, "password": PASSWORD, "recover_session": True,
                    "turnstile_token": "login-" + uuid.uuid4().hex,
                })[1])
                check_account(client, username)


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
        databases = SSE.start_databases(stack)
        fixture = REGISTRATION.fixture
        with QUOTA.model_server() as model, \
                fixture(ThreadingHTTPServer((SSE.HOST, 0), CREDENTIAL.Siteverify)) as siteverify:
            siteverify.tokens = Counter()
            env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
            for name, binary in binaries:
                assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
                if not args.browser_only:
                    config = CREDENTIAL.configuration(databases, model)
                    configure_admin(config)
                    with SSE.server_process(binary, config, env=env) as (port, process, _):
                        session_isolation(port, process)
                        for late_kind in ("login", "register"):
                            overlapping_switch(port, process, siteverify, late_kind)
                            print(f"PASS {name}/account-switch-overlapping-{late_kind}", flush=True)
                    print(f"PASS {name}/account-switch-session-isolation", flush=True)
                    config["auth"]["session_idle_seconds"] = 3
                    with SSE.server_process(binary, config, env=env) as (port, process, _):
                        idle_expiry(port, process)
                    print(f"PASS {name}/account-switch-idle-expiry", flush=True)
                    lost_redis_outcome(binary, databases, model, env)
                    print(f"PASS {name}/account-switch-redis-outcome-unknown", flush=True)
                if args.chromium:
                    browser_scenarios(binary, name, databases, model, env, args.chromium, scenario="drafts")
                    browser_scenarios(binary, name, databases, model, env, args.chromium)
                    browser_scenarios(binary, name, databases, model, env, args.chromium, scenario="legacy")
                    browser_scenarios(binary, name, databases, model, env, args.chromium, scenario="settings")


if __name__ == "__main__":
    main()
