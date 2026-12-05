"""Run native registration tests with isolated Siteverify, SMTP and storage."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socketserver
import tempfile
import threading
from urllib.parse import parse_qs

from tests.support import gtest
from tests.support import http, quota, registration
from tests.support.databases import start_databases
from tests.support.smtp import tls_inbox


HOSTNAME = registration.HOSTNAME
SECRET = registration.SECRET
VALID = {"success": True, "hostname": HOSTNAME, "action": "register"}


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send_json(self, status, value):
        output = json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(output)))
        self.end_headers()
        self.wfile.write(output)

    def do_GET(self):
        if self.path == "/fixture/state":
            with self.server.tokens_lock:
                tokens = list(self.server.tokens)
            self.send_json(200, {"tokens": tokens, "smtp_attempted": self.server.smtp.attempted.is_set(),
                                 "model_calls": dict(self.server.model.calls)})
        elif self.path == "/fixture/log":
            log = self.server.log
            self.send_json(200, os.pread(log.fileno(), 128 * 1024, 0).decode())
        else:
            self.send_error(404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/fixture/acl":
            account = self.server.databases.redis_acl_credentials["username"]
            try:
                command = "+hset" if json.loads(body)["allow"] else "-hset"
                self.server.databases.redis("ACL", "SETUSER", account, command)
                self.send_json(200, {})
            except RuntimeError as error:
                self.send_json(500, {"error": str(error)})
            return
        if self.path in ("/fixture/config", "/fixture/config/siteverify-port"):
            candidate = json.loads(body)
            env = self.server.env
            if self.path == "/fixture/config/siteverify-port":
                env = {**env, "CHAT_TEST_SITEVERIFY_PORT": candidate["port"]}
                candidate = candidate["config"]
            with http.server_process(self.server.binary, candidate, env=env) as (_, process, log):
                status = process.wait(timeout=5)
                log.seek(0)
                self.send_json(200, {"status": status, "output": log.read()})
            return
        form = parse_qs(body.decode())
        if self.path != "/turnstile/v0/siteverify" or form.get("secret") != [SECRET]:
            self.send_error(400)
            return
        token, = form.get("response", [])
        with self.server.tokens_lock:
            self.server.tokens.append(token)
        status = 200
        if token in ("slow-first", "slow-second"):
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
            reply = {**VALID, "action": "login"} if token.startswith("login-") else VALID
        self.send_response(status)
        self.end_headers()
        try:
            self.wfile.write(reply if isinstance(reply, bytes) else json.dumps(reply).encode())
        except (BrokenPipeError, ConnectionResetError):
            pass


class SmtpProbe(socketserver.BaseRequestHandler):
    def handle(self):
        self.server.attempted.set()


def change_pending_account(databases, recipient):
    changes = {
        "disabled-during-registration@example.test":
            "UPDATE users SET disabled = 1 WHERE username = 'register_disabled_during_mail';",
        "credentials-during-registration@example.test":
            "UPDATE users SET password_hash = 'revoked' WHERE username = 'register_hash_changed_in_mail';",
    }
    if recipient in changes:
        result = databases.mysql(changes[recipient] + " SELECT ROW_COUNT();")
        if result != "1":
            raise AssertionError(f"Account for {recipient} was not updated before delivery")


def run_case(binary, test, databases, scenario):
    with ExitStack() as stack:
        model = stack.enter_context(quota.model_server())
        mock = stack.enter_context(registration.fixture(ThreadingHTTPServer((http.HOST, 0), Siteverify)))
        smtp = stack.enter_context(registration.fixture(socketserver.ThreadingTCPServer((http.HOST, 0), SmtpProbe)))
        mock.tokens = []
        mock.tokens_lock = threading.Lock()
        mock.release = threading.Event()
        mock.duplicate = threading.Barrier(2)
        mock.binary = binary
        mock.databases = databases
        mock.smtp = smtp
        mock.model = model
        smtp.attempted = threading.Event()
        mock.env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(mock.server_port)}
        config = registration.enabled_config(databases)
        if scenario in ("Default", "TrustedMail"):
            config["auth"].pop("turnstile")
        elif scenario == "Closed":
            config["auth"]["registration_enabled"] = False
        elif scenario == "Limited":
            config["auth"]["operation_attempts"] = 1
        elif scenario == "Enabled":
            config["auth"]["turnstile"]["chat"] = {"credential_max_generations": 1}
            config["redis"].update(databases.redis_acl_credentials)
            config["email"]["smtp"].update(host=http.HOST, port=smtp.server_address[1],
                                             from_address="sender@example.test")
        config["models"] = [{**http.model_config("deepseek-flash", model.server_port, 10), "provider": "deepseek"}]
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-registration-")))
        native_env = {**mock.env, "CHAT_TEST_REGISTER_PASSWORD": registration.PASSWORD,
                      "CHAT_TEST_REGISTER_SITE_KEY": registration.SITE_KEY,
                      "CHAT_TEST_REGISTER_SECRET": SECRET}
        if scenario in ("TrustedMail", "AccountChangesDuringMail"):
            inbox = stack.enter_context(tls_inbox(
                root, before_delivery=lambda recipient: change_pending_account(databases, recipient)))
            config["email"]["smtp"].update(host=http.HOST, port=inbox.server_address[1],
                                             ca_file=str(inbox.certificate),
                                             from_address="sender@example.test")
            native_env["CHAT_TEST_SMTP_INBOX"] = str(inbox.messages)
        path = root / "config.json"
        path.write_text(json.dumps(config))
        native_env["CHAT_TEST_CONFIG"] = str(path)
        if scenario != "Configuration":
            port, process, mock.log = stack.enter_context(http.server_process(binary, config, env=mock.env))
            registration.chat_ready(port, process)
            native_env["CHAT_TEST_PORT"] = str(port)
        try:
            return gtest.run([test, f"--gtest_filter=RegistrationTest.{scenario}"],
                                  env=native_env, timeout=65).returncode
        finally:
            mock.release.set()
            if scenario == "Enabled":
                databases.redis("ACL", "SETUSER", databases.redis_acl_credentials["username"], "+hset")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("test", type=Path)
    args = parser.parse_args()

    with ExitStack() as stack:
        databases = start_databases(stack, redis_acl=True)
        failures = 0
        for name in ("Default", "Configuration", "Closed", "Limited", "Enabled", "TrustedMail",
                     "AccountChangesDuringMail"):
            failures += run_case(args.server.resolve(), args.test.resolve(), databases, name) != 0
        return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
