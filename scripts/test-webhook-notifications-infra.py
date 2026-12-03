#!/usr/bin/env python3
"""End-to-end regression tests for DB, Auth, Turnstile, SMTP, and Quota webhook notifications (#81)."""

import argparse
from contextlib import ExitStack, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import runpy
import selectors
import socket
import socketserver
import ssl
import subprocess
import tempfile
import threading
import time
from itertools import takewhile
from urllib.parse import parse_qs
import uuid


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
WEBHOOK_SUITE = runpy.run_path(str(Path(__file__).with_name("test-webhook-notifications.py")))
HOST = SUITE["HOST"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]
mock_feishu = WEBHOOK_SUITE["mock_feishu"]
extract_card_markdown = WEBHOOK_SUITE["extract_card_markdown"]
assert_relative_code_location = WEBHOOK_SUITE["assert_relative_code_location"]
verify_feishu_signature = WEBHOOK_SUITE["verify_feishu_signature"]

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


def http_json(port, method, path, body=None, headers=None, timeout=10):
    req_headers = {"X-Chat-Request": "1"}
    encoded = None
    if body is not None:
        encoded = json.dumps(body).encode("utf-8")
        req_headers["Content-Type"] = "application/json"
    if headers:
        req_headers.update(headers)
    conn = http.client.HTTPConnection(HOST, port, timeout=timeout)
    try:
        conn.request(method, path, body=encoded, headers=req_headers)
        resp = conn.getresponse()
        raw = resp.read()
        return resp.status, dict(resp.getheaders()), raw
    finally:
        conn.close()


def wait_for_server(port, process):
    def probe():
        require(process.poll() is None, f"server exited unexpectedly with code {process.returncode}")
        try:
            status, _, _ = http_json(port, "GET", "/api/auth/config")
            return status == 200
        except OSError:
            return False

    wait_for(f"HTTP server on {HOST}:{port}", 15, probe)


def make_config(databases, feishu, *, mysql_port=None, redis_port=None, turnstile=False, cooldown=0):
    cfg = SUITE["server_config"](databases, pool_size=2)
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


def check_mysql_and_redis_outages(binary, databases, feishu, siteverify):
    with tcp_proxy(databases.mysql_port) as mysql_proxy, tcp_proxy(databases.redis_port) as redis_proxy:
        # 1. MySQL outage -> Critical mysql_unavailable pointing to MySql.cc:<line>, single alert
        feishu.clear()
        cfg = make_config(databases, feishu, mysql_port=mysql_proxy.port, redis_port=redis_proxy.port, turnstile=False, cooldown=0)
        with SUITE["server_process"](binary, cfg) as (port, process, _):
            wait_for_server(port, process)
            client = SUITE["Chat"](port, process)
            client.login()
            client.api("/api/conversations", 201, {"title": "before-mysql-outage"})
            require(len(feishu.requests()) == 0, f"normal setup emitted alerts: {feishu.requests()!r}")

            mysql_proxy.cut()
            data, _ = client.api("/api/conversations?limit=10", 503)
            require(data.get("code") == "unavailable", f"expected unavailable on MySQL outage, got {data}")
            wait_for("mysql_unavailable critical alert", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.3)
            crit = feishu.requests("/hook/critical")
            require(len(crit) == 1, f"expected exactly 1 mysql_unavailable alert per request, got {len(crit)}: {crit!r}")
            require(len(feishu.requests("/hook/warning")) == 0, "MySQL outage must not emit warning")
            verify_feishu_signature(crit[0]["payload"], "crit-sec")
            md = extract_card_markdown(crit[0]["payload"])
            require("db / mysql_unavailable" in md, f"expected db / mysql_unavailable:\n{md}")
            require("route=GET /api/conversations" in md, f"expected sanitized route:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/MySql.cc:"),
                    f"expected MySql.cc originating location, got {loc_file}\n{md}")

            # 2. Restore MySQL, cut Redis -> Critical redis_unavailable pointing to Redis.cc:<line>, single alert
            mysql_proxy.restore()
            feishu.clear()
            redis_proxy.cut()
            data, _ = client.api("/api/auth/me", 503)
            require(data.get("code") in ("unavailable", "outcome_unknown"), f"unexpected Redis outage code: {data}")
            wait_for("redis_unavailable critical alert", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.3)
            crit = feishu.requests("/hook/critical")
            require(len(crit) == 1, f"expected exactly 1 redis_unavailable alert per request, got {len(crit)}")
            require(len(feishu.requests("/hook/warning")) == 0, "Redis outage must not emit warning")
            md = extract_card_markdown(crit[0]["payload"])
            require("db / redis_unavailable" in md, f"expected db / redis_unavailable:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/Redis.cc:"),
                    f"expected Redis.cc originating location, got {loc_file}\n{md}")
            redis_proxy.restore()

        # 3. Turnstile-enabled login where Redis fails AFTER Siteverify succeeds ->
        #    MUST report Critical redis_unavailable at Redis.cc:<line>, NOT warning turnstile_unavailable!
        feishu.clear()
        cfg = make_config(databases, feishu, mysql_port=mysql_proxy.port, redis_port=redis_proxy.port, turnstile=True, cooldown=0)
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.port)}
        with SUITE["server_process"](binary, cfg, env=env) as (port, process, _):
            wait_for_server(port, process)
            username = "turn_redis_" + uuid.uuid4().hex[:10]
            password = "StrongPassword123!"
            status, _, raw = http_json(port, "POST", "/api/auth/register", {
                "username": username,
                "password": password,
                "turnstile_token": "reg-ok",
            })
            require(status == 201, f"register failed: {status} {raw!r}")
            require(len(feishu.requests()) == 0, f"normal Turnstile register emitted alerts: {feishu.requests()!r}")

            siteverify.set_cut_redis(redis_proxy.cut)
            try:
                status, _, raw = http_json(port, "POST", "/api/auth/login", {
                    "identifier": username,
                    "password": password,
                    "turnstile_token": "cut-redis-after-siteverify",
                })
            finally:
                siteverify.set_cut_redis(None)
                redis_proxy.restore()
            require(status == 503, f"expected 503 when Redis fails in Turnstile::Verify, got {status} {raw!r}")
            require(b'"turnstile_unavailable"' in raw, f"expected turnstile_unavailable HTTP code, got {raw!r}")
            wait_for("redis_unavailable from Turnstile path", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.3)
            crit = feishu.requests("/hook/critical")
            warn = feishu.requests("/hook/warning")
            require(len(crit) == 1, f"expected 1 critical redis_unavailable, got {len(crit)}: {crit!r}")
            require(len(warn) == 0, f"Turnstile Redis failure must NOT report warning turnstile_unavailable, got {warn!r}")
            md = extract_card_markdown(crit[0]["payload"])
            require("db / redis_unavailable" in md, f"expected db / redis_unavailable:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/Redis.cc:"),
                    f"expected Redis.cc location through Turnstile::Verify, got {loc_file}\n{md}")


class SmtpInbox(socketserver.StreamRequestHandler):
    def handle(self):
        self.wfile.write(b"220 infra test SMTP fixture\r\n")
        while line := self.rfile.readline():
            command = line.partition(b" ")[0].strip().upper()
            if command == b"DATA":
                self.wfile.write(b"354 Send message\r\n")
                lines = iter(self.rfile.readline, b"")
                self.server.messages.append(b"".join(takewhile(lambda ln: ln != b".\r\n", lines)).decode())
            elif command == b"QUIT":
                self.wfile.write(b"221 Bye\r\n")
                return
            self.wfile.write(b"250 OK\r\n")


@contextmanager
def tls_smtp_inbox():
    with tempfile.TemporaryDirectory(prefix="chat-infra-smtp-") as directory:
        certificate = Path(directory) / "certificate.pem"
        key = Path(directory) / "key.pem"
        subprocess.run([
            "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
            "-noenc", "-days", "1", "-subj", f"/CN={HOST}", "-addext", f"subjectAltName=IP:{HOST}",
            "-out", certificate, "-keyout", key,
        ], check=True, capture_output=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(certificate, key)
        server = socketserver.ThreadingTCPServer((HOST, 0), SmtpInbox)
        server.messages = []
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server, str(certificate)
        finally:
            server.shutdown()
            thread.join(timeout=5)
            server.server_close()


def check_turnstile_and_smtp(binary, databases, feishu, siteverify):
    # 1. Turnstile upstream errors -> Warning turnstile_unavailable at Turnstile.cc:<line>;
    #    Turnstile invalid token -> 403 turnstile_failed with ZERO alerts;
    #    Turnstile chat-credential Redis outage -> Critical redis_unavailable at Redis.cc:<line>.
    with tcp_proxy(databases.redis_port) as redis_proxy:
        feishu.clear()
        cfg = make_config(databases, feishu, redis_port=redis_proxy.port, turnstile=True, cooldown=0)
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.port)}
        with SUITE["server_process"](binary, cfg, env=env) as (port, process, _):
            wait_for_server(port, process)
            # Invalid token -> 403 turnstile_failed, ZERO alerts
            status, _, raw = http_json(port, "POST", "/api/auth/register", {
                "username": "ts_invalid_" + uuid.uuid4().hex[:8],
                "password": "StrongPassword123!",
                "turnstile_token": "invalid-token",
            })
            require(status == 403 and b'"turnstile_failed"' in raw, f"expected 403 turnstile_failed, got {status} {raw!r}")
            time.sleep(0.3)
            require(len(feishu.requests()) == 0, f"turnstile_failed must not emit alerts: {feishu.requests()!r}")

            # Upstream 503 -> Warning turnstile_unavailable at Turnstile.cc:<line>
            status, _, raw = http_json(port, "POST", "/api/auth/register", {
                "username": "ts_err_" + uuid.uuid4().hex[:8],
                "password": "StrongPassword123!",
                "turnstile_token": "upstream-503",
            })
            require(status == 503 and b'"turnstile_unavailable"' in raw, f"expected 503 turnstile_unavailable, got {status} {raw!r}")
            wait_for("turnstile_unavailable warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
            time.sleep(0.2)
            warn = feishu.requests("/hook/warning")
            require(len(warn) == 1, f"expected 1 turnstile warning, got {len(warn)}")
            require(len(feishu.requests("/hook/critical")) == 0, "Turnstile 503 must not emit critical")
            md = extract_card_markdown(warn[0]["payload"])
            require("auth / turnstile_unavailable" in md, f"expected auth / turnstile_unavailable:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/auth/src/Turnstile.cc:"),
                    f"expected Turnstile.cc location, got {loc_file}\n{md}")

            # Valid register + chat-credential where Redis fails right after Siteverify -> Critical redis_unavailable
            feishu.clear()
            client = SUITE["Chat"](port, process)
            data, cookie = client.api("/api/auth/register", 201, {
                "username": "ts_chat_" + uuid.uuid4().hex[:8],
                "password": "StrongPassword123!",
                "turnstile_token": "reg-ok-chat",
            })
            require("user" in data and cookie, f"register failed: {data}")
            client.cookie = cookie.split(";", 1)[0]
            siteverify.set_cut_redis(redis_proxy.cut)
            try:
                err, _ = client.api("/api/auth/chat-credential", 503, {"turnstile_token": "cut-redis-after-chat-siteverify"})
            finally:
                siteverify.set_cut_redis(None)
                redis_proxy.restore()
            require(err.get("code") == "turnstile_unavailable", f"unexpected chat-credential error: {err}")
            wait_for("redis_unavailable on chat-credential", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.2)
            crit = feishu.requests("/hook/critical")
            require(len(crit) == 1, f"expected 1 critical redis_unavailable, got {len(crit)}")
            require(len(feishu.requests("/hook/warning")) == 0, "chat-credential Redis failure must not emit warning")
            md = extract_card_markdown(crit[0]["payload"])
            require("db / redis_unavailable" in md, f"expected db / redis_unavailable:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/Redis.cc:"),
                    f"expected Redis.cc location on chat-credential, got {loc_file}\n{md}")

    # 2. Configured SMTP host failing -> Warning email_delivery_failed at Mailer.cc:<line>, NO email/password leaked.
    secret_email = f"private-user-{uuid.uuid4().hex[:8]}@example.test"
    secret_reg_email = f"private-reg-{uuid.uuid4().hex[:8]}@example.test"
    secret_bind_email = f"private-bind-{uuid.uuid4().hex[:8]}@example.test"
    secret_password = "SuperSecretPasswordDoNotLeak99!"
    new_password = "NewSuperSecretPasswordDoNotLeak88!"

    with tls_smtp_inbox() as (inbox, ca_file), tcp_proxy(inbox.server_address[1]) as smtp_proxy:
        feishu.clear()
        cfg = make_config(databases, feishu, turnstile=False, cooldown=0)
        cfg["email"]["smtp"].update(
            host=HOST,
            port=smtp_proxy.port,
            security="tls",
            from_address="sender@example.test",
            ca_file=ca_file,
            timeout_ms=2000,
        )
        with SUITE["server_process"](binary, cfg) as (port, process, _):
            wait_for_server(port, process)
            # First bind secret_email while SMTP proxy is healthy so forgot/change-password paths actually trigger SMTP.
            user_client = SUITE["Chat"](port, process)
            username = "smtp_u_" + uuid.uuid4().hex[:8]
            reg_data, cookie = user_client.api("/api/auth/register", 201, {
                "username": username,
                "password": secret_password,
                "email": secret_email,
            })
            require(reg_data["email_delivery"] == "sent" and cookie, f"expected sent during setup, got {reg_data}")
            user_client.cookie = cookie.split(";", 1)[0]
            code = re.search(r"您的验证码：(\d{6})", inbox.messages[-1]).group(1)
            user_client.api("/api/auth/password/verify", 200, {"password": secret_password})
            user_client.api("/api/auth/email/bind", 200, {"email": secret_email, "code": code})
            require(len(feishu.requests()) == 0, f"healthy SMTP setup emitted alerts: {feishu.requests()!r}")

            # Now cut SMTP so all 4 email delivery flows fail cleanly!
            smtp_proxy.cut()

            def assert_smtp_warning(expected_route):
                wait_for(f"email_delivery_failed for {expected_route}", 5,
                         lambda: len(feishu.requests("/hook/warning")) >= 1)
                time.sleep(0.2)
                warns = feishu.requests("/hook/warning")
                require(len(warns) == 1, f"{expected_route}: expected 1 warning, got {len(warns)}: {warns!r}")
                require(len(feishu.requests("/hook/critical")) == 0, f"{expected_route}: must not emit critical")
                raw_json = json.dumps(warns[0]["payload"], ensure_ascii=False)
                for sensitive in (secret_email, secret_reg_email, secret_bind_email, secret_password, new_password):
                    require(sensitive not in raw_json, f"sensitive value {sensitive!r} leaked into card: {raw_json}")
                md = extract_card_markdown(warns[0]["payload"])
                require("auth / email_delivery_failed" in md, f"expected auth / email_delivery_failed:\n{md}")
                require(f"route={expected_route}" in md, f"expected route={expected_route}:\n{md}")
                loc_file, _ = assert_relative_code_location(md)
                require(loc_file.startswith("backend/auth/src/Mailer.cc:"),
                        f"expected Mailer.cc location, got {loc_file}\n{md}")

            # 2a. /api/auth/email/code (use a fresh user without bind-code cooldown)
            code_client = SUITE["Chat"](port, process)
            _, code_cookie = code_client.api("/api/auth/register", 201, {
                "username": "smtp_c_" + uuid.uuid4().hex[:8],
                "password": secret_password,
            })
            code_client.cookie = code_cookie.split(";", 1)[0]
            code_client.api("/api/auth/password/verify", 200, {"password": secret_password})
            feishu.clear()
            err, _ = code_client.api("/api/auth/email/code", 503, {"email": secret_bind_email})
            require(err.get("code") == "unavailable", f"expected unavailable on email/code, got {err}")
            assert_smtp_warning("POST /api/auth/email/code")

            # 2b. /api/auth/register with email
            feishu.clear()
            reg2_client = SUITE["Chat"](port, process)
            reg2, _ = reg2_client.api("/api/auth/register", 201, {
                "username": "smtp_r_" + uuid.uuid4().hex[:8],
                "password": secret_password,
                "email": secret_reg_email,
            })
            require(reg2["email_delivery"] == "failed", f"expected email_delivery=failed, got {reg2}")
            assert_smtp_warning("POST /api/auth/register")

            # 2c. /api/auth/password/forgot (202 Accepted)
            feishu.clear()
            status, _, _ = http_json(port, "POST", "/api/auth/password/forgot", {"email": secret_email})
            require(status == 202, f"expected 202 on forgot, got {status}")
            assert_smtp_warning("POST /api/auth/password/forgot")

            # 2d. /api/auth/password (200 OK change password -> NotifyPasswordChanged)
            feishu.clear()
            user_client.api("/api/auth/password", 200, {
                "old_password": secret_password,
                "new_password": new_password,
            })
            assert_smtp_warning("POST /api/auth/password")

    # 3. Empty email.smtp.host -> ZERO alerts on all email endpoints!
    feishu.clear()
    cfg = make_config(databases, feishu, turnstile=False, cooldown=0)
    cfg["email"]["smtp"]["host"] = ""
    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        # Register with email while smtp.host is empty
        empty_client = SUITE["Chat"](port, process)
        reg, cookie = empty_client.api("/api/auth/register", 201, {
            "username": "nosmtp_" + uuid.uuid4().hex[:8],
            "password": secret_password,
            "email": f"nosmtp-{uuid.uuid4().hex[:8]}@example.test",
        })
        require(reg["email_delivery"] == "failed" and cookie, f"expected failed with empty smtp.host, got {reg}")
        empty_client.cookie = cookie.split(";", 1)[0]
        # Verify password & call /api/auth/email/code
        empty_client.api("/api/auth/password/verify", 200, {"password": secret_password})
        empty_client.api("/api/auth/email/code", 503, {"email": "nobody@example.test"})
        # Call /api/auth/password/forgot for existing bound email (secret_email)
        status, _, _ = http_json(port, "POST", "/api/auth/password/forgot", {"email": secret_email})
        require(status == 202, f"expected 202 on forgot with empty smtp.host, got {status}")
        # Login as user with bound email (secret_email) and change password -> NotifyPasswordChanged
        bound_client = SUITE["Chat"](port, process)
        _, bound_cookie = bound_client.api("/api/auth/login", 200, {"identifier": secret_email, "password": new_password})
        require(bound_cookie, "bound login returned no cookie")
        bound_client.cookie = bound_cookie.split(";", 1)[0]
        bound_client.api("/api/auth/password", 200, {"old_password": new_password, "new_password": secret_password})
        time.sleep(0.4)
        require(len(feishu.requests()) == 0,
                f"empty email.smtp.host must emit ZERO alerts, got {feishu.requests()!r}")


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


def check_quota_and_4xx_filters(binary, databases, feishu):
    with mock_model() as model, tcp_proxy(databases.redis_port) as redis_proxy:
        # 1. Personal quota exceeded -> ZERO alerts; Site quota exceeded -> Critical site_token_quota_exceeded;
        #    /api/token-usage with Redis down -> Critical redis_unavailable at Redis.cc:<line>;
        #    Normal 4xx (400/401/403/404/409/429) -> ZERO alerts.
        feishu.clear()
        cfg = make_config(databases, feishu, redis_port=redis_proxy.port, turnstile=False, cooldown=0)
        cfg["server"]["personal_token_quota"] = 20
        cfg["server"]["site_token_quota"] = 40
        cfg["auth"]["login_attempts"] = 2
        cfg["auth"]["login_window_seconds"] = 60
        cfg["models"] = [{
            "provider": "local-test",
            "api": "openai-completions",
            "model": "quota-model",
            "base_url": f"http://{HOST}:{model.port}/v1",
            "api_key": "dummy-key",
            "timeout_ms": 5000,
        }]
        with SUITE["server_process"](binary, cfg) as (port, process, _):
            wait_for_server(port, process)
            user1 = SUITE["Chat"](port, process)
            user1.login()
            conv1, _ = user1.api("/api/conversations", 201, {"title": "quota-u1"})
            cid1 = conv1["conversation"]["id"]

            # 1a. Consume 20 tokens (hits personal_limit=20, site=20 < 40).
            user1.api("/api/chat", 200, {
                "conversation_id": cid1,
                "request_id": uuid.uuid4().hex,
                "provider": "local-test",
                "model": "quota-model",
                "stream": False,
                "content": "first personal message",
            })
            # Next request from user1 hits personal_token_quota_exceeded -> MUST emit ZERO alerts!
            err, _ = user1.api("/api/chat", 429, {
                "conversation_id": cid1,
                "request_id": uuid.uuid4().hex,
                "provider": "local-test",
                "model": "quota-model",
                "stream": False,
                "content": "second personal message",
            })
            require(err.get("code") == "personal_token_quota_exceeded", f"expected personal quota exceeded, got {err}")
            time.sleep(0.3)
            require(len(feishu.requests()) == 0,
                    f"personal_token_quota_exceeded must NOT emit alerts: {feishu.requests()!r}")

            # 1b. Second user consumes 20 tokens (site reaches 40 == site_limit=40).
            user2 = SUITE["Chat"](port, process)
            user2.login()
            conv2, _ = user2.api("/api/conversations", 201, {"title": "quota-u2"})
            cid2 = conv2["conversation"]["id"]
            user2.api("/api/chat", 200, {
                "conversation_id": cid2,
                "request_id": uuid.uuid4().hex,
                "provider": "local-test",
                "model": "quota-model",
                "stream": False,
                "content": "second user message",
            })
            # Third user hits site_token_quota_exceeded -> MUST emit Critical site_token_quota_exceeded!
            user3 = SUITE["Chat"](port, process)
            user3.login()
            conv3, _ = user3.api("/api/conversations", 201, {"title": "quota-u3"})
            cid3 = conv3["conversation"]["id"]
            feishu.clear()
            err, _ = user3.api("/api/chat", 429, {
                "conversation_id": cid3,
                "request_id": uuid.uuid4().hex,
                "provider": "local-test",
                "model": "quota-model",
                "stream": False,
                "content": "blocked by site quota",
            })
            require(err.get("code") == "site_token_quota_exceeded", f"expected site quota exceeded, got {err}")
            wait_for("site_token_quota_exceeded critical alert", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.2)
            crit = feishu.requests("/hook/critical")
            require(len(crit) == 1, f"expected 1 site_token_quota_exceeded alert, got {len(crit)}")
            require(len(feishu.requests("/hook/warning")) == 0, "site quota must not emit warning")
            md = extract_card_markdown(crit[0]["payload"])
            require("quota / site_token_quota_exceeded" in md, f"expected quota / site_token_quota_exceeded:\n{md}")
            require("http_status=429" in md, f"expected http_status=429:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/core/src/ChatRoutes.cc:"),
                    f"expected ChatRoutes.cc location, got {loc_file}\n{md}")

            # 1c. Normal 4xx (400/401/403/404/409/429) -> ZERO alerts!
            feishu.clear()
            # 400 invalid JSON
            conn = http.client.HTTPConnection(HOST, port, timeout=5)
            try:
                conn.request("POST", "/api/auth/login", body=b"{invalid-json",
                             headers={"Content-Type": "application/json", "X-Chat-Request": "1"})
                resp = conn.getresponse()
                resp.read()
                require(resp.status == 400, f"expected 400 invalid JSON, got {resp.status}")
            finally:
                conn.close()
            # 401 unauthenticated
            st, _, _ = http_json(port, "GET", "/api/auth/me")
            require(st == 401, f"expected 401 unauthenticated, got {st}")
            # 403 CSRF rejected (no X-Chat-Request)
            conn = http.client.HTTPConnection(HOST, port, timeout=5)
            try:
                conn.request("POST", "/api/auth/login", body=b"{}", headers={"Content-Type": "application/json"})
                resp = conn.getresponse()
                resp.read()
                require(resp.status == 403, f"expected 403 CSRF rejected, got {resp.status}")
            finally:
                conn.close()
            # 403 Origin rejected
            st, _, _ = http_json(port, "GET", "/api/auth/config", headers={"Origin": "https://evil.example.test"})
            require(st == 403, f"expected 403 Origin rejected, got {st}")
            # 404 Not Found
            user1.api("/api/conversation?id=99999999", 404)
            # 409 Conflict (duplicate username)
            dup_name = "dup_" + uuid.uuid4().hex[:10]
            st, _, _ = http_json(port, "POST", "/api/auth/register", {"username": dup_name, "password": "StrongPassword123!"})
            require(st == 201, f"first register expected 201, got {st}")
            st, _, _ = http_json(port, "POST", "/api/auth/register", {"username": dup_name, "password": "StrongPassword123!"})
            require(st == 409, f"duplicate register expected 409, got {st}")
            # 401 wrong password x2 + 429 login rate limit
            for expected_status in (401, 401, 429):
                st, _, _ = http_json(port, "POST", "/api/auth/login", {"identifier": dup_name, "password": "WrongPassword!"})
                require(st == expected_status, f"login expected {expected_status}, got {st}")
            time.sleep(0.4)
            require(len(feishu.requests()) == 0,
                    f"normal 4xx must emit ZERO alerts, got {feishu.requests()!r}")

            # 1d. /api/token-usage with Redis down -> Critical redis_unavailable at Redis.cc:<line>
            feishu.clear()
            redis_proxy.cut()
            try:
                err, _ = user1.api("/api/token-usage", 503)
                require(err.get("code") in ("unavailable", "outcome_unknown", "token_usage_unavailable"),
                        f"unexpected /api/token-usage error: {err}")
            finally:
                redis_proxy.restore()
            wait_for("redis_unavailable on /api/token-usage", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)
            time.sleep(0.2)
            crit = feishu.requests("/hook/critical")
            require(len(crit) == 1, f"expected 1 critical on /api/token-usage Redis outage, got {len(crit)}")
            md = extract_card_markdown(crit[0]["payload"])
            require("db / redis_unavailable" in md, f"expected db / redis_unavailable:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/db/src/Redis.cc:"),
                    f"expected Redis.cc location on /api/token-usage, got {loc_file}\n{md}")

        # 2. Runtime quota_settlement_pending: cut Redis while model is generating ->
        #    Ledger::Settle fails -> Warning quota_settlement_pending at Ledger.cc:<line>,
        #    and SIGTERM exits cleanly without emitting any extra webhook in ~Ledger().
        feishu.clear()
        cfg = make_config(databases, feishu, redis_port=redis_proxy.port, turnstile=False, cooldown=0)
        cfg["server"]["personal_token_quota"] = 100000
        cfg["server"]["site_token_quota"] = 200000
        cfg["models"] = [{
            "provider": "local-test",
            "api": "openai-completions",
            "model": "quota-model",
            "base_url": f"http://{HOST}:{model.port}/v1",
            "api_key": "dummy-key",
            "timeout_ms": 5000,
        }]
        with SUITE["server_process"](binary, cfg) as (port, process, _):
            wait_for_server(port, process)
            client = SUITE["Chat"](port, process)
            client.login()
            conv, _ = client.api("/api/conversations", 201, {"title": "settle-pending"})
            cid = conv["conversation"]["id"]

            model.set_on_request(redis_proxy.cut)
            try:
                reply, _ = client.api("/api/chat", 200, {
                    "conversation_id": cid,
                    "request_id": uuid.uuid4().hex,
                    "provider": "local-test",
                    "model": "quota-model",
                    "stream": False,
                    "content": "trigger settlement pending",
                })
                require(reply.get("reply") == "ok", f"expected ok reply, got {reply}")
            finally:
                model.set_on_request(None)

            wait_for("quota_settlement_pending warning", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
            time.sleep(0.2)
            warns = feishu.requests("/hook/warning")
            require(len(warns) == 1, f"expected 1 quota_settlement_pending warning, got {len(warns)}")
            require(len(feishu.requests("/hook/critical")) == 0, "quota_settlement_pending must not emit critical")
            md = extract_card_markdown(warns[0]["payload"])
            require("quota / quota_settlement_pending" in md, f"expected quota / quota_settlement_pending:\n{md}")
            loc_file, _ = assert_relative_code_location(md)
            require(loc_file.startswith("backend/quota/Ledger.cc:"),
                    f"expected Ledger.cc location, got {loc_file}\n{md}")

            # Verify SIGTERM with pending settlements exits quickly and sends NO webhook from ~Ledger().
            feishu.clear()
            start_stop = time.monotonic()
            process.terminate()
            process.wait(timeout=4)
            elapsed = time.monotonic() - start_stop
            require(elapsed < 2.5, f"SIGTERM with pending quota settlements was too slow: {elapsed:.2f}s")
            time.sleep(0.2)
            require(len(feishu.requests()) == 0,
                    f"~Ledger() must NOT send webhook on shutdown, got {feishu.requests()!r}")
            redis_proxy.restore()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for backend in ("reactor", "proactor"):
        parser.add_argument(f"--{backend}", type=Path, help=f"path to the {backend} server")
    args = parser.parse_args()
    servers = {}
    for backend in ("reactor", "proactor"):
        path = getattr(args, backend)
        if path is not None:
            servers[backend] = path.resolve()
    require(bool(servers), "at least one of --reactor or --proactor must be provided")

    for backend, binary in servers.items():
        actual = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
        require(actual == backend, f"expected a {backend} server, got {actual}")

    with ExitStack() as stack:
        databases = SUITE["start_databases"](stack)
        feishu = stack.enter_context(mock_feishu())
        siteverify = stack.enter_context(mock_siteverify())
        for backend, binary in servers.items():
            check_mysql_and_redis_outages(binary, databases, feishu, siteverify)
            print(f"PASS {backend}/mysql + redis + turnstile-redis root-cause propagation", flush=True)
            check_turnstile_and_smtp(binary, databases, feishu, siteverify)
            print(f"PASS {backend}/turnstile + smtp failures + empty smtp silence", flush=True)
            check_quota_and_4xx_filters(binary, databases, feishu)
            print(f"PASS {backend}/quota alerts + settlement pending + 4xx filters", flush=True)


if __name__ == "__main__":
    main()
