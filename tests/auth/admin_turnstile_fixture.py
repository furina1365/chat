"""Run native administrator tests with an isolated siteverify mock and server."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import threading
from urllib.parse import parse_qs

from tests.support.databases import start_databases
from tests.support import gtest
from tests.support import http, registration
from tests.support.admin import PASSWORD, configuration


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send_json(self, status, data):
        encoded = json.dumps(data).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        try:
            self.wfile.write(encoded)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        if self.path != "/fixture/tokens":
            self.send_error(404)
            return
        with self.server.lock:
            self.send_json(200, self.server.tokens)

    def do_POST(self):
        if self.path == "/fixture/release":
            self.server.release.set()
            self.send_json(200, {})
            return
        if self.path == "/fixture/restart" and self.server.restart is not None:
            try:
                self.server.restart()
            except (RuntimeError, AssertionError) as error:
                self.send_json(500, {"fixture_error": str(error)})
            else:
                self.send_json(200, {})
            return
        if self.path != "/turnstile/v0/siteverify":
            self.send_error(404)
            return

        form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        if form.get("secret") != [registration.SECRET]:
            self.send_error(400)
            return
        token, = form["response"]
        with self.server.lock:
            self.server.tokens.append(token)
        if token.startswith("admin_login-slow-"):
            self.server.release.wait(5)
        data = {"success": token != "admin_login-invalid", "hostname": registration.HOSTNAME,
                "action": "admin_login" if token.startswith("admin_login-") else "register"}
        if token == "admin_login-wrong-host":
            data["hostname"] = "nested." + data["hostname"]
        self.send_json(503 if token == "admin_login-unavailable" else 200, data)


@contextmanager
def siteverify():
    with registration.fixture(ThreadingHTTPServer((http.HOST, 0), Siteverify)) as mock:
        mock.tokens = []
        mock.lock = threading.Lock()
        mock.release = threading.Event()
        mock.restart = None
        try:
            yield mock
        finally:
            mock.release.set()


def run_case(server, tests, databases, name, *, enabled=True, login_attempts=30):
    with siteverify() as mock, http.reserved_server_port() as port, ExitStack() as process:
        config = configuration(databases, enabled)
        config["server"]["port"] = port
        config["auth"]["login_attempts"] = login_attempts
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(mock.server_port)}

        def start():
            _, child, _ = process.enter_context(http.server_process(server, config, env=env))
            registration.chat_ready(port, child)

        def restart():
            process.close()
            config["auth"]["turnstile"]["enabled"] = True
            start()

        start()
        if not enabled:
            mock.restart = restart
        native_env = {
            **env,
            "CHAT_TEST_PORT": str(port),
            "CHAT_TEST_ADMIN_PASSWORD": PASSWORD,
            "CHAT_TEST_ADMIN_COOKIE_NAME": config["auth"]["cookie_name"],
            "CHAT_TEST_ADMIN_SITE_KEY": registration.SITE_KEY,
        }
        return gtest.run(
            [tests, f"--gtest_filter=AdminTurnstileTest.{name}"], env=native_env, timeout=30).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    cases = (
        ("RequiresChallenge", {}),
        ("RateLimit", {"login_attempts": 1}),
        ("IndependentSessions", {"enabled": False}),
    )

    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = sum(run_case(args.server.resolve(), args.tests.resolve(), databases, name, **options) != 0
                       for name, options in cases)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
