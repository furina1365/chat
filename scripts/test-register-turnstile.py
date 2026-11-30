#!/usr/bin/env python3
"""Check registration Turnstile through the real HTTP API with isolated databases."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import os
from pathlib import Path
import socketserver
import subprocess
import threading
from urllib.parse import parse_qs
import uuid

spec = importlib.util.spec_from_file_location(
    "sse_regression", Path(__file__).with_name("test-sse-idle-timeout.py")
)
sse = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sse)

PASSWORD = "isolated registration regression password"
SITE_KEY = "fixture-site-key"
SECRET = "fixture-secret-key"
HOSTNAME = "chat.example.test"
VALID = {"success": True, "hostname": HOSTNAME, "action": "register"}


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        if self.path != "/turnstile/v0/siteverify" or form.get("secret") != [SECRET]:
            self.send_error(400)
            return
        token, = form.get("response", [])
        self.server.tokens.append(token)
        status = 200
        if token in ("slow-first", "slow-second"):
            self.server.slow.wait(4)
            self.server.release.wait(5)
            return
        if token == "duplicate":
            self.server.duplicate.wait(4)
        if token == "invalid-token":
            reply = {"success": False, "error-codes": ["invalid-input-response"]}
        elif token == "service-error":
            reply = {"success": False, "error-codes": ["internal-error"]}
        elif token == "wrong-action":
            reply = {**VALID, "action": "chat_credential"}
        elif token == "wrong-host":
            reply = {**VALID, "hostname": "nested." + HOSTNAME}
        elif token == "invalid-response":
            reply = {"success": "true"}
        elif token == "upstream-error":
            status, reply = 503, VALID
        elif token == "oversized-response":
            reply = {**VALID, "padding": "x" * 100000}
        elif token == "invalid-json":
            reply = b"{not valid JSON"
        else:
            reply = VALID
        self.send_response(status)
        self.end_headers()
        try:
            self.wfile.write(reply if isinstance(reply, bytes) else json.dumps(reply).encode())
        except (BrokenPipeError, ConnectionResetError):
            pass


class SmtpProbe(socketserver.BaseRequestHandler):
    def handle(self):
        self.server.attempted.set()


@contextmanager
def fixture(server):
    with server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def server_config(ports):
    config = sse.server_config(*ports, pool_size=4)
    config["server"].update(io_threads=2, business_threads=1)
    config["auth"]["key_namespace"] += ":turnstile-test:" + uuid.uuid4().hex
    return config


def chat_ready(port, process):
    client = sse.Chat(port, process)

    def probe():
        if process.poll() is not None:
            raise AssertionError(f"server exited at startup with status {process.returncode}")
        try:
            client.api("/api/auth/config", 200)
            return True
        except OSError:
            return False

    sse.wait_for("chat server", 10, probe)
    return client


def registration():
    return {"username": "turnstile_" + uuid.uuid4().hex[:14], "password": PASSWORD}


def default_config_allows_legacy_registration(binary, ports, env):
    config = server_config(ports)
    config["auth"].pop("turnstile", None)
    with sse.server_process(binary, config, env=env) as (port, process, _):
        client = chat_ready(port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public == {"registration_enabled": True,
                          "turnstile": {"enabled": False, "chat_enabled": False, "site_key": ""}}, public
        client.api("/api/auth/register", 201, registration())


def enabled_config(ports):
    config = server_config(ports)
    config["auth"]["turnstile"] = {
        "enabled": True,
        "site_key": SITE_KEY,
        "secret_key": SECRET,
        "expected_hostnames": [HOSTNAME],
        "timeout_ms": 2500,
    }
    return config


def configuration_validation(binary, ports, env):
    for field, values in {
        "site_key": ("", "with whitespace"),
        "secret_key": ("", "with whitespace"),
        "expected_hostnames": ([], HOSTNAME, ["*.example.test"], ["localhost"], ["127.0.0.1"]),
        "timeout_ms": (1, 30001, 1000.5),
    }.items():
        for value in values:
            config = enabled_config(ports)
            config["auth"]["turnstile"][field] = value
            with sse.server_process(binary, config, env=env) as (_, process, log):
                assert process.wait(timeout=5) == 1
                log.seek(0)
                output = log.read()
                assert f"auth.turnstile.{field}" in output and SECRET not in output, output


def closed_and_rate_limited(binary, ports, env, siteverify):
    config = enabled_config(ports)
    config["auth"]["registration_enabled"] = False
    with sse.server_process(binary, config, env=env) as (port, process, _):
        client = chat_ready(port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public["registration_enabled"] is False
        assert_rejected(client, {**registration(), "turnstile_token": "closed"}, 403, "registration_closed")

    config = enabled_config(ports)
    config["auth"]["operation_attempts"] = 1
    with sse.server_process(binary, config, env=env) as (port, process, _):
        client = chat_ready(port, process)
        assert_rejected(client, registration(), 403, "turnstile_failed")
        assert_rejected(client, {**registration(), "turnstile_token": "rate-limited"}, 429, "rate_limited")
    assert not siteverify.tokens, siteverify.tokens


def enabled_registration_requires_challenge(binary, ports, env, siteverify, smtp):
    config = enabled_config(ports)
    config["email"]["smtp"].update(host=sse.HOST, port=smtp.server_address[1], from_address="sender@example.test")
    with sse.server_process(binary, config, env=env) as (port, process, log):
        client = chat_ready(port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public == {"registration_enabled": True,
                          "turnstile": {"enabled": True, "chat_enabled": False, "site_key": SITE_KEY}}, public
        for fields in ({}, {"turnstile_token": 123}, {"turnstile_token": "x" * 2049}):
            rejected = {**registration(), "email": "rejected@example.test", **fields}
            assert_rejected(client, rejected, 403, "turnstile_failed")
        invalid = {**registration(), "username": "invalid username", "turnstile_token": "invalid-fields"}
        client.api("/api/auth/register", 400, invalid)
        assert not siteverify.tokens, siteverify.tokens

        for token, status, code in (
            ("invalid-token", 403, "turnstile_failed"), ("wrong-action", 403, "turnstile_failed"),
            ("wrong-host", 403, "turnstile_failed"), ("service-error", 503, "turnstile_unavailable"),
            ("invalid-response", 503, "turnstile_unavailable"), ("upstream-error", 503, "turnstile_unavailable"),
            ("oversized-response", 503, "turnstile_unavailable"), ("invalid-json", 503, "turnstile_unavailable"),
        ):
            rejected = {**registration(), "turnstile_token": token, "email": "rejected@example.test"}
            assert_rejected(client, rejected, status, code)
        assert not smtp.attempted.is_set(), "a rejected registration tried to send mail"

        accepted = {**registration(), "turnstile_token": "valid&form+encoding"}
        data, _ = client.api("/api/auth/register", 201, accepted)
        assert data["user"]["username"] == accepted["username"] and data["email_delivery"] == "not_requested", data
        assert siteverify.tokens[-1] == accepted["turnstile_token"], siteverify.tokens

        duplicate = [{**registration(), "turnstile_token": "duplicate"} for _ in range(2)]
        with ThreadPoolExecutor(max_workers=2) as callers:
            outcomes = list(callers.map(lambda body: registration_outcome(port, process, body), duplicate))
        assert sorted(outcomes) == [201, 403], outcomes
        rejected = duplicate[outcomes.index(403)]
        client.api("/api/auth/login", 401, {"identifier": rejected["username"], "password": PASSWORD})

        slow = [{**registration(), "turnstile_token": token} for token in ("slow-first", "slow-second")]
        with ThreadPoolExecutor(max_workers=2) as callers:
            results = [callers.submit(assert_rejected, sse.Chat(port, process), body, 503, "turnstile_unavailable") for body in slow]
            try:
                siteverify.slow.wait(4)
                _, cookie = client.api("/api/auth/login", 200, {"identifier": accepted["username"], "password": PASSWORD})
                client.cookie = cookie.split(";", 1)[0]
                client.api("/api/conversations", 200)
                assert not any(result.done() for result in results), "verification blocked login or history"
                for result in results:
                    result.result(timeout=6)
            finally:
                siteverify.release.set()
        log.seek(0)
        output = log.read()
        assert SECRET not in output and accepted["turnstile_token"] not in output, "verification secret or token in logs"
        with_email = {**registration(), "turnstile_token": "valid-with-email", "email": "verify@example.test"}
        data, _ = client.api("/api/auth/register", 201, with_email)
        assert data["email_delivery"] == "failed" and smtp.attempted.wait(2), data


def assert_rejected(client, body, status, code):
    data, _ = client.api("/api/auth/register", status, body)
    assert data["code"] == code, data
    client.api("/api/auth/login", 401, {"identifier": body["username"], "password": PASSWORD})


def registration_outcome(port, process, body):
    assert process.poll() is None
    client = HTTPConnection(sse.HOST, port, timeout=5)
    try:
        client.request("POST", "/api/auth/register", json.dumps(body), {
            "Content-Type": "application/json", "X-Chat-Request": "1",
        })
        response = client.getresponse()
        data = json.loads(response.read())
        if response.status == 403:
            assert data["code"] == "turnstile_failed", data
        assert response.status in (201, 403), data
        return response.status
    finally:
        client.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--default-only", action="store_true")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("Reactor", args.reactor), ("Proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    for name, binary in binaries:
        actual = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
        assert actual == name.lower(), f"expected {name}, found {actual}"
    with ExitStack() as stack:
        ports = sse.start_databases(stack)
        for name, binary in binaries:
            with fixture(ThreadingHTTPServer((sse.HOST, 0), Siteverify)) as siteverify, \
                    fixture(socketserver.ThreadingTCPServer((sse.HOST, 0), SmtpProbe)) as smtp:
                siteverify.tokens = []
                siteverify.duplicate = threading.Barrier(2)
                siteverify.slow = threading.Barrier(3)
                siteverify.release = threading.Event()
                smtp.attempted = threading.Event()
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_address[1])}
                default_config_allows_legacy_registration(binary, ports, env)
                assert not siteverify.tokens, siteverify.tokens
                if not args.default_only:
                    configuration_validation(binary, ports, env)
                    closed_and_rate_limited(binary, ports, env, siteverify)
                    enabled_registration_requires_challenge(binary, ports, env, siteverify, smtp)
            print(f"{name}: registration Turnstile passed", flush=True)


if __name__ == "__main__":
    main()
