"""Provide isolated dependency and notification endpoints for infrastructure regressions."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import selectors
import socket
import tempfile
import threading
import time
from urllib.parse import parse_qs
import uuid

from tests.support import gtest
from tests.notify.webhook_fixture import NativeFixture, WebhookControl
from tests.support import http as SUITE
from tests.support.databases import start_databases
from tests.support.notify import mock_feishu, wait_for_server
from tests.support.registration import fixture
from tests.support.smtp import tls_inbox


HOST = SUITE.HOST


TURNSTILE_SITE_KEY = "fixture-site-key"
TURNSTILE_SECRET = "fixture-secret-key"
TURNSTILE_HOSTNAME = "chat.example.test"


class ControllableTcpProxy:
    """Loopback TCP proxy that can cut and restore connectivity to MySQL/Redis/SMTP on demand."""

    def __init__(self, target_host, target_port):
        self.target_host = target_host
        self.target_port = target_port
        self._lock = threading.Lock()
        self._enabled = True
        self._stop = False
        self._sockets = set()
        self._listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listener.bind((HOST, 0))
        self._listener.listen(64)
        self._listener.settimeout(0.2)
        self.port = self._listener.getsockname()[1]
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def cut(self):
        with self._lock:
            self._enabled = False
            sockets = list(self._sockets)
            self._sockets.clear()
        for sock in sockets:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def restore(self):
        with self._lock:
            self._enabled = True

    def close(self):
        with self._lock:
            self._stop = True
        self.cut()
        try:
            self._listener.close()
        except OSError:
            pass
        self._thread.join(timeout=5)

    def _accept_loop(self):
        while True:
            with self._lock:
                if self._stop:
                    return
            try:
                client, _ = self._listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            with self._lock:
                if self._stop or not self._enabled:
                    client.close()
                    continue
                self._sockets.add(client)
            threading.Thread(target=self._bridge, args=(client,), daemon=True).start()

    def _bridge(self, client):
        upstream = None
        try:
            upstream = socket.create_connection((self.target_host, self.target_port), timeout=5)
            with self._lock:
                if self._stop or not self._enabled:
                    return
                self._sockets.add(upstream)
            client.setblocking(False)
            upstream.setblocking(False)
            sel = selectors.DefaultSelector()
            sel.register(client, selectors.EVENT_READ, upstream)
            sel.register(upstream, selectors.EVENT_READ, client)
            try:
                while True:
                    with self._lock:
                        if self._stop or not self._enabled:
                            return
                    events = sel.select(timeout=0.1)
                    for key, _ in events:
                        src = key.fileobj
                        dst = key.data
                        try:
                            data = src.recv(65536)
                        except BlockingIOError:
                            continue
                        except OSError:
                            return
                        if not data:
                            return
                        view = memoryview(data)
                        while view:
                            try:
                                sent = dst.send(view)
                                view = view[sent:]
                            except BlockingIOError:
                                time.sleep(0.005)
                            except OSError:
                                return
            finally:
                sel.close()
        except OSError:
            pass
        finally:
            with self._lock:
                self._sockets.discard(client)
                if upstream is not None:
                    self._sockets.discard(upstream)
            for sock in (client, upstream):
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass


@contextmanager
def tcp_proxy(target_port):
    proxy = ControllableTcpProxy(HOST, target_port)
    try:
        yield proxy
    finally:
        proxy.close()


class MockSiteverifyHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length).decode("utf-8") if length > 0 else ""
        form = parse_qs(raw)
        token = (form.get("response") or [""])[0]
        action = self.server.action_for_token(token)
        if token in ("cut-redis-after-siteverify", "cut-redis-after-chat-siteverify") and self.server.on_cut_redis is not None:
            self.server.on_cut_redis()
        if token == "invalid-token":
            status, body = 200, json.dumps({"success": False, "error-codes": ["invalid-input-response"]}).encode()
        elif token == "upstream-503":
            status, body = 503, b"service unavailable"
        elif token == "invalid-json":
            status, body = 200, b"{not valid json"
        elif token == "internal-error":
            status, body = 200, json.dumps({"success": False, "error-codes": ["internal-error"]}).encode()
        else:
            status, body = 200, json.dumps({
                "success": True,
                "hostname": TURNSTILE_HOSTNAME,
                "action": action,
            }).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass


class MockSiteverifyServer:
    def __init__(self):
        self._httpd = ThreadingHTTPServer((HOST, 0), MockSiteverifyHandler)
        self._httpd.on_cut_redis = None
        self._httpd.action_for_token = self._action_for_token
        self.port = self._httpd.server_address[1]
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)

    @staticmethod
    def _action_for_token(token):
        if token.startswith("login-") or token == "cut-redis-after-siteverify":
            return "login"
        if token.startswith("chat-") or token == "cut-redis-after-chat-siteverify":
            return "chat_credential"
        return "register"

    def set_cut_redis(self, callback):
        self._httpd.on_cut_redis = callback

    def start(self):
        self._thread.start()

    def close(self):
        self._httpd.shutdown()
        self._thread.join(timeout=5)
        self._httpd.server_close()


@contextmanager
def mock_siteverify():
    server = MockSiteverifyServer()
    server.start()
    try:
        yield server
    finally:
        server.close()


def make_config(databases, feishu, *, mysql_port=None, redis_port=None, turnstile=False, cooldown=0):
    cfg = SUITE.server_config(databases, pool_size=2)
    if mysql_port is not None:
        cfg["mysql"]["port"] = mysql_port
    if redis_port is not None:
        cfg["redis"]["port"] = redis_port
    cfg["server"]["io_threads"] = 1
    cfg["server"]["worker_threads"] = 1
    cfg["server"]["business_threads"] = 2
    cfg["server"]["business_queue_size"] = 16
    cfg["mysql"]["connect_timeout_seconds"] = 1
    cfg["mysql"]["io_timeout_seconds"] = 2
    cfg["mysql"]["acquire_timeout_ms"] = 1000
    cfg["redis"]["connect_timeout_ms"] = 500
    cfg["redis"]["io_timeout_ms"] = 500
    cfg["redis"]["acquire_timeout_ms"] = 500
    cfg["auth"]["secure_cookie"] = False
    cfg["auth"]["key_namespace"] += ":infra:" + uuid.uuid4().hex[:8]
    if turnstile:
        cfg["auth"]["turnstile"] = {
            "enabled": True,
            "site_key": TURNSTILE_SITE_KEY,
            "secret_key": TURNSTILE_SECRET,
            "expected_hostnames": [TURNSTILE_HOSTNAME],
            "timeout_ms": 2000,
        }
    else:
        cfg["auth"].pop("turnstile", None)
    cfg["notifications"] = {
        "instance": "infra-test-instance",
        "timeout_ms": 3000,
        "queue_size": 64,
        "critical_cooldown_seconds": cooldown,
        "warning_cooldown_seconds": cooldown,
        "summary_interval_seconds": 3600,
        "summary_send_when_empty": False,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/critical"), "secret": "crit-sec"},
            "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/warning"), "secret": "warn-sec"},
            "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
        },
    }
    return cfg


class MockModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        _ = self.rfile.read(length) if length > 0 else b""
        if self.server.on_request is not None:
            self.server.on_request()
        payload = json.dumps({
            "id": "chatcmpl-infra-test",
            "object": "chat.completion",
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": "ok"},
                "finish_reason": "stop",
            }],
            "usage": {"prompt_tokens": 10, "completion_tokens": 10, "total_tokens": 20},
        }).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass


class MockModelServer:
    def __init__(self):
        self._httpd = ThreadingHTTPServer((HOST, 0), MockModelHandler)
        self._httpd.on_request = None
        self.port = self._httpd.server_address[1]
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)

    def set_on_request(self, callback):
        self._httpd.on_request = callback

    def start(self):
        self._thread.start()

    def close(self):
        self._httpd.shutdown()
        self._thread.join(timeout=5)
        self._httpd.server_close()


@contextmanager
def mock_model():
    server = MockModelServer()
    server.start()
    try:
        yield server
    finally:
        server.close()


class InfraFixture(NativeFixture):
    def __init__(self, server, databases, feishu, siteverify, model, smtp, proxies):
        super().__init__(server, databases, feishu)
        self.siteverify = siteverify
        self.model = model
        self.smtp = smtp
        self.proxies = proxies
        self.session_namespace = ""
        self.redis_acl_username = None

    def execute(self, command):
        action = command["action"]
        if action == "port":
            return {"port": self.port}
        if action == "fault":
            proxy = self.proxies[command["dependency"]]
            if command["cut"]:
                proxy.cut()
            else:
                proxy.restore()
            return {}
        if action == "cut_redis_on":
            when = command["when"]
            self.siteverify.set_cut_redis(self.proxies["redis"].cut if when == "siteverify" else None)
            self.model.set_on_request(self.proxies["redis"].cut if when == "model" else None)
            return {}
        if action == "redis_permission":
            if self.redis_acl_username is None or command["name"] not in (
                    "hset", "del", "set", "exists", "zrem", "zscan", "zrangebyscore"):
                raise ValueError("invalid Redis fault")
            permission = "+" if command["allowed"] else "-"
            self.databases.redis("ACL", "SETUSER", self.redis_acl_username, permission + command["name"])
            return {}
        if action == "session_redis_times":
            session = command["session"]
            if (self.redis_acl_username is None or not isinstance(session, str) or len(session) != 64
                    or any(c not in "0123456789abcdef" for c in session)):
                raise ValueError("invalid fixture session")
            times = self.databases._redis("HMGET", f"{self.session_namespace}:{session}", "active", "expires")
            if any(value is None for value in times):
                raise ValueError("fixture session is missing active or expires")
            return [int(value) for value in times]
        if action in {"mail", "mail_received"}:
            recipient = command["recipient"]
            if "/" in recipient or "\\" in recipient:
                raise ValueError("invalid fixture recipient")
            path = self.smtp.messages / recipient
            return path.is_file() if action == "mail_received" else path.read_text()
        if action == "reject_password_notice":
            self.smtp.rejected_subject = "Password changed"
            return {}
        if action == "start":
            self.close()
            self.smtp.rejected_subject = None
            self.siteverify.set_cut_redis(None)
            self.model.set_on_request(None)
            for proxy in self.proxies.values():
                proxy.restore()
            turnstile = command.get("turnstile", False)
            config = make_config(self.databases, self.feishu,
                                 mysql_port=self.proxies["mysql"].port,
                                 redis_port=self.proxies["redis"].port,
                                 turnstile=turnstile)
            config["server"].update(command.get("server", {}))
            config["auth"].update(command.get("auth", {}))
            if "mysql_pool_size" in command:
                config["mysql"]["pool_size"] = command["mysql_pool_size"]
            self.session_namespace = config["auth"]["session_namespace"]
            self.redis_acl_username = None
            if command.get("redis_acl_faults"):
                credentials = self.running.enter_context(self.databases.redis_acl_user())
                self.redis_acl_username = credentials["username"]
                config["redis"].update(credentials)
            config["models"] = [SUITE.model_config("quota-model", self.model.port, 5)]
            if command.get("smtp"):
                config["email"]["smtp"].update(host=HOST, port=self.proxies["smtp"].port,
                                                security="tls", from_address="sender@example.test",
                                                ca_file=str(self.smtp.certificate), timeout_ms=2000)
            env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(self.siteverify.port)}
            port, self.child, _ = self.running.enter_context(SUITE.server_process(self.server, config, env=env))
            wait_for_server(port, self.child)
            self.port = port
            return {"port": port}
        return super().execute(command)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack, redis_acl=True)
        feishu = stack.enter_context(mock_feishu())
        siteverify = stack.enter_context(mock_siteverify())
        model = stack.enter_context(mock_model())
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-notify-infra-")))
        smtp = stack.enter_context(tls_inbox(root))
        proxies = {}
        for name, port in (("mysql", databases.mysql_port), ("redis", databases.redis_port),
                           ("smtp", smtp.server_address[1])):
            proxies[name] = stack.enter_context(tcp_proxy(port))
        control = stack.enter_context(fixture(ThreadingHTTPServer((HOST, 0), WebhookControl)))
        control.control = InfraFixture(args.server.resolve(), databases, feishu, siteverify, model, smtp, proxies)
        stack.callback(control.control.close)
        env = {**os.environ, "CHAT_TEST_NOTIFY_CONTROL_PORT": str(control.server_port),
               "CHAT_TEST_NOTIFY_FEISHU_PORT": str(feishu.port)}
        return gtest.run([args.tests.resolve()], env=env, timeout=135).returncode


if __name__ == "__main__":
    raise SystemExit(main())
