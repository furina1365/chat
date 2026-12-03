#!/usr/bin/env python3
"""Check administrator Turnstile through the real HTTP API with isolated databases."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import subprocess
import threading
from urllib.parse import parse_qs


HERE = Path(__file__).parent
REGISTRATION = runpy.run_path(str(HERE / "test-register-turnstile.py"))
SSE = REGISTRATION["sse"]
PASSWORD = "isolated administrator regression password"


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        if self.path != "/turnstile/v0/siteverify" or form.get("secret") != [REGISTRATION["SECRET"]]:
            self.send_error(400)
            return
        token, = form["response"]
        self.server.tokens.append(token)
        if token.startswith("admin_login-slow-"):
            self.server.ready.wait(3)
            self.server.release.wait(5)
        data = {"success": token != "admin_login-invalid", "hostname": REGISTRATION["HOSTNAME"],
                "action": "admin_login" if token.startswith("admin_login-") else "register"}
        if token == "admin_login-wrong-host":
            data["hostname"] = "nested." + data["hostname"]
        self.send_response(503 if token == "admin_login-unavailable" else 200)
        self.end_headers()
        self.wfile.write(json.dumps(data).encode())


def configuration(databases, enabled=True):
    config = REGISTRATION["enabled_config"](databases)
    config["auth"]["turnstile"]["enabled"] = enabled
    salt = "57d63be80ddc4338a34c94b005ef0871"
    digest = hashlib.scrypt(PASSWORD.encode(), salt=salt.encode(), n=32768, r=8, p=3,
                            maxmem=64 * 1024 * 1024, dklen=32).hex()
    config["auth"]["admin_password_hash"] = f"scrypt$32768$8$3${salt}${digest}"
    config["auth"]["login_attempts"] = 30
    return config


def admin_login(client, status=200, token=None, password=PASSWORD, code=None):
    body = {"password": password}
    if token is not None:
        body["turnstile_token"] = token
    data, cookie = client.api("/api/admin/login", status, body)
    if code:
        assert data["code"] == code and cookie is None, (data, cookie)
        return None
    assert data == {"ok": True} and cookie and "HttpOnly; SameSite=Lax; Max-Age=3600" in cookie, (data, cookie)
    return cookie.split(";", 1)[0]


def requires_challenge(binary, databases, env, siteverify):
    config = configuration(databases)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public["turnstile"]["enabled"] is True
        assert public["turnstile"]["site_key"] == REGISTRATION["SITE_KEY"]
        for token in (None, 42, "x" * 2049):
            admin_login(client, 403, token, code="turnstile_failed")
        assert not siteverify.tokens, siteverify.tokens
        for token in ("register-wrong-action", "admin_login-wrong-host", "admin_login-invalid"):
            admin_login(client, 403, token, code="turnstile_failed")
        admin_login(client, 503, "admin_login-unavailable", code="turnstile_unavailable")
        admin_login(client, 401, "admin_login-wrong-password", "bad password", "invalid_credentials")
        admin_login(client, 403, "admin_login-wrong-password", code="turnstile_failed")
        client.api("/api/admin/me", 401)

        client.cookie = admin_login(client, token="admin_login-accepted")
        assert client.cookie.startswith(config["auth"]["cookie_name"] + "_admin=")
        client.api("/api/admin/me", 200)
        client.api("/api/auth/me", 401)
        client.api("/api/auth/chat-credential", 401, {"turnstile_token": "admin_login-accepted"})
        client.api("/api/admin/logout", 200, {})
        client.api("/api/admin/me", 401)
        admin_login(client, 403, "admin_login-accepted", code="turnstile_failed")
        assert admin_login(client, token="admin_login-fresh") != client.cookie


def rate_limit(binary, databases, env, siteverify):
    config = configuration(databases)
    config["auth"]["login_attempts"] = 1
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        admin_login(client, 403, code="turnstile_failed")
        admin_login(client, 429, "admin_login-limited", code="rate_limited")
        assert "admin_login-limited" not in siteverify.tokens, siteverify.tokens


def independent_sessions(binary, databases, env, siteverify):
    config = configuration(databases, False)
    old_call_count = len(siteverify.tokens)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public["turnstile"]["enabled"] is False
        admin_login(client, 401, password="bad password", code="invalid_credentials")
        admin_cookie = admin_login(client)
        client.login()
        ordinary_cookie = client.cookie
        client.api("/api/admin/me", 401)
        assert len(siteverify.tokens) == old_call_count, siteverify.tokens

    config["auth"]["turnstile"]["enabled"] = True
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        client.cookie = f"{ordinary_cookie}; {admin_cookie}"
        client.api("/api/admin/me", 200)
        client.api("/api/auth/me", 200)
        assert len(siteverify.tokens) == old_call_count, siteverify.tokens

        with ThreadPoolExecutor(2) as callers:
            pending = [callers.submit(admin_login, client, token=f"admin_login-slow-{i}") for i in range(2)]
            try:
                siteverify.ready.wait(3)
                client.api("/api/conversations", 200)
                client.api("/api/admin/me", 200)
                assert not any(login.done() for login in pending), "a login did not wait for Siteverify"
            finally:
                siteverify.release.set()
            for login in pending:
                assert login.result(timeout=5) != admin_cookie

        client.api("/api/admin/logout", 200, {})
        client.api("/api/admin/me", 401)
        client.api("/api/auth/me", 200)
        client.cookie = f"{ordinary_cookie}; {admin_login(client, token='admin_login-after-logout')}"
        client.api("/api/auth/logout", 200, {})
        client.api("/api/auth/me", 401)
        client.api("/api/admin/me", 200)


def browser_regression(binary, databases, env, browser, enabled, screenshot=None):
    config = configuration(databases, False)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        client.login()
        env = {**env, "CHAT_ADMIN_TEST_PASSWORD": PASSWORD, "CHAT_ORDINARY_TEST_COOKIE": client.cookie}
    config["auth"]["turnstile"]["enabled"] = enabled
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        REGISTRATION["chat_ready"](port, process)
        args = ["node", HERE / "admin-turnstile-browser.cjs", f"http://{SSE.HOST}:{port}", browser,
                "on" if enabled else "off"]
        if screenshot:
            args.append(screenshot)
        subprocess.run(args, check=True, timeout=60, env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--browser", type=Path, help="Chrome executable for the Playwright regression")
    parser.add_argument("--screenshot", type=Path, help="capture the enabled admin login form during Playwright")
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
            with REGISTRATION["fixture"](ThreadingHTTPServer((SSE.HOST, 0), Siteverify)) as siteverify:
                siteverify.tokens = []
                siteverify.ready = threading.Barrier(3)
                siteverify.release = threading.Event()
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_address[1])}
                if args.case != "browser":
                    for scenario in (requires_challenge, rate_limit, independent_sessions):
                        scenario(binary, databases, env, siteverify)
                        print(f"PASS {name}/{scenario.__name__}", flush=True)
                if args.browser and args.case != "http":
                    browser_regression(binary, databases, env, args.browser, True, args.screenshot)
                    browser_regression(binary, databases, env, args.browser, False)
                    print(f"PASS {name}/browser", flush=True)


if __name__ == "__main__":
    main()
