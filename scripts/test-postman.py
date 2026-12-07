#!/usr/bin/env python3
"""Run Git-native Postman v3 collections against isolated Chat server stacks."""

from __future__ import annotations

import argparse
import base64
from contextlib import ExitStack, contextmanager
import hashlib
import http.server
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from postman_support import PostmanCliError, find_postman_cli, load_run_summary  # noqa: E402
from tests.support.databases import HOST, MYSQL_USER, start_databases  # noqa: E402

TURNSTILE_SITE_KEY = "test-site-key"
TURNSTILE_SECRET = "test-turnstile-secret"
TURNSTILE_HOSTNAME = "chat.example.test"


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def scrypt_hash(password: str) -> str:
    salt = secrets.token_hex(16)
    digest = hashlib.scrypt(
        password.encode("utf-8"),
        salt=salt.encode("utf-8"),
        n=32768,
        r=8,
        p=3,
        maxmem=64 * 1024 * 1024,
        dklen=32,
    ).hex()
    return f"scrypt$32768$8$3${salt}${digest}"


class MockModelServer:
    """Deterministic loopback OpenAI/DeepSeek mock upstream for Postman regressions."""

    def __init__(self) -> None:
        self.calls: list[tuple[str, dict[str, str], dict]] = []
        self._lock = threading.Lock()
        self.stop_cancelled = threading.Event()
        self._server = self._build_server()
        self.port = self._server.server_address[1]
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    def _build_server(self) -> http.server.ThreadingHTTPServer:
        parent = self
        fixture = ROOT / "postman/fixtures/chat-attachment.png"
        expected_image = "data:image/png;base64," + base64.b64encode(fixture.read_bytes()).decode("ascii")

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def _send_sse(self, payload: dict | str) -> None:
                text = payload if isinstance(payload, str) else json.dumps(payload, ensure_ascii=False)
                self.wfile.write(f"data: {text}\r\n\r\n".encode("utf-8"))
                self.wfile.flush()

            def do_POST(self) -> None:
                length = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(length).decode("utf-8"))
                with parent._lock:
                    parent.calls.append((self.path, dict(self.headers), body))

                messages = body.get("messages", [])
                last_msg = messages[-1] if messages else {}
                content = last_msg.get("content", "")
                prompt = content if isinstance(content, str) else " ".join(
                    part.get("text", "") for part in content if part.get("type") == "text"
                )
                proof = "export const attachmentProof = 'postman-file-body-146';" in prompt
                reply_text = "你好世界"
                if isinstance(content, list):
                    images = [part["image_url"]["url"] for part in content if part.get("type") == "image_url"]
                    if images == [expected_image] and "请查看截图。" in prompt and proof:
                        reply_text = "图片与文字已读取"
                    elif images == [expected_image] and "再看一次截图。" in prompt:
                        reply_text = "图片已读取"
                elif proof and "请阅读并概述这些附件的主要内容。" in prompt:
                    reply_text = "附件正文已读取"
                is_continuation = self.path.endswith("/beta/chat/completions")
                stream = bool(body.get("stream", False))

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream" if stream else "application/json")
                self.end_headers()

                try:
                    if is_continuation:
                        if not stream:
                            reply = {
                                "choices": [{
                                    "message": {"content": "，续写完成"},
                                    "finish_reason": "stop",
                                }],
                                "usage": {"prompt_tokens": 12, "completion_tokens": 8, "total_tokens": 20},
                            }
                            self.wfile.write(json.dumps(reply, ensure_ascii=False).encode("utf-8"))
                            return
                        self._send_sse({"choices": [{"index": 0, "delta": {"content": "，续写完成"}, "finish_reason": None}]})
                        self._send_sse({
                            "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                            "usage": {"prompt_tokens": 12, "completion_tokens": 8, "total_tokens": 20},
                        })
                        self._send_sse("[DONE]")
                        return

                    if prompt == "__pm_cutoff__":
                        if not stream:
                            reply = {
                                "choices": [{
                                    "message": {"content": "截断前半段", "reasoning_content": "先思考片段。"},
                                    "finish_reason": "length",
                                }],
                                "usage": {"prompt_tokens": 10, "completion_tokens": 6, "total_tokens": 16},
                            }
                            self.wfile.write(json.dumps(reply, ensure_ascii=False).encode("utf-8"))
                            return
                        self._send_sse({"choices": [{"index": 0, "delta": {"reasoning_content": "先思考片段。"}, "finish_reason": None}]})
                        self._send_sse({"choices": [{"index": 0, "delta": {"content": "截断前半段"}, "finish_reason": None}]})
                        self._send_sse({
                            "choices": [{"index": 0, "delta": {}, "finish_reason": "length"}],
                            "usage": {"prompt_tokens": 10, "completion_tokens": 6, "total_tokens": 16},
                        })
                        self._send_sse("[DONE]")
                        return

                    if prompt == "__pm_slow_stop__":
                        self._send_sse({"choices": [{"index": 0, "delta": {"content": "开始输出"}, "finish_reason": None}]})
                        for _ in range(120):
                            time.sleep(0.05)
                            self.wfile.write(b": keepalive\n\n")
                            self.wfile.flush()
                        self._send_sse({"choices": [{"index": 0, "delta": {"content": "未中断结束"}, "finish_reason": "stop"}]})
                        self._send_sse("[DONE]")
                        return

                    if not stream:
                        reply = {
                            "choices": [{
                                "message": {"content": reply_text, "reasoning_content": "先整理思路。"},
                                "finish_reason": "stop",
                            }],
                            "usage": {"prompt_tokens": 10, "completion_tokens": 8, "total_tokens": 18},
                        }
                        self.wfile.write(json.dumps(reply, ensure_ascii=False).encode("utf-8"))
                        return

                    self._send_sse({"choices": [{"index": 0, "delta": {"reasoning_content": "先整理思路。"}, "finish_reason": None}]})
                    for piece in (("你好", "世界") if reply_text == "你好世界" else (reply_text,)):
                        self._send_sse({"choices": [{"index": 0, "delta": {"content": piece}, "finish_reason": None}]})
                        time.sleep(0.01)
                    self._send_sse({
                        "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                        "usage": {"prompt_tokens": 10, "completion_tokens": 8, "total_tokens": 18},
                    })
                    self._send_sse("[DONE]")
                except (BrokenPipeError, ConnectionResetError):
                    if prompt == "__pm_slow_stop__":
                        parent.stop_cancelled.set()

        server = http.server.ThreadingHTTPServer((HOST, 0), Handler)
        server.daemon_threads = True
        return server

    def __enter__(self) -> MockModelServer:
        self._thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self._server.shutdown()
        self._server.server_close()


class _MailHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        self.wfile.write(b"220 localhost ESMTP\r\n")
        recipient = ""
        while True:
            line = self.rfile.readline()
            if not line:
                break
            command = line.decode("utf-8", errors="replace").strip()
            upper = command.upper()
            if upper.startswith(("EHLO", "HELO")):
                self.wfile.write(b"250-localhost\r\n250 8BITMIME\r\n")
            elif upper.startswith("RCPT TO:"):
                recipient = command.split(":", 1)[1].strip().strip("<>")
                self.wfile.write(b"250 OK\r\n")
            elif upper == "DATA":
                self.wfile.write(b"354 End with dot\r\n")
                chunks: list[bytes] = []
                while True:
                    part = self.rfile.readline()
                    if part in (b".\r\n", b""):
                        break
                    chunks.append(part)
                text = b"".join(chunks).decode("utf-8", errors="replace")
                with self.server.lock:
                    self.server.messages.append((recipient.lower(), text))
                self.wfile.write(b"250 Accepted\r\n")
            elif upper == "QUIT":
                self.wfile.write(b"221 Bye\r\n")
                break
            else:
                self.wfile.write(b"250 OK\r\n")


class _TlsMailServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def get_request(self):
        sock, address = super().get_request()
        return self.tls.wrap_socket(sock, server_side=True), address


class MockMailBridge:
    """Local TLS mock SMTP receiver plus loopback /code?email=... test bridge."""

    def __init__(self, temp_dir: Path) -> None:
        self.cert_path = temp_dir / "smtp-cert.pem"
        self.key_path = temp_dir / "smtp-key.pem"
        subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-keyout", str(self.key_path), "-out", str(self.cert_path),
                "-subj", "/CN=localhost",
                "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        self.smtp = _TlsMailServer((HOST, 0), _MailHandler)
        self.smtp.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.smtp.tls.load_cert_chain(str(self.cert_path), str(self.key_path))
        self.smtp.lock = threading.Lock()
        self.smtp.messages: list[tuple[str, str]] = []
        self.smtp_port = self.smtp.server_address[1]
        self._smtp_thread = threading.Thread(target=self.smtp.serve_forever, daemon=True)

        self._after: dict[str, int] = {}
        self.bridge = self._build_bridge()
        self.bridge_port = self.bridge.server_address[1]
        self._bridge_thread = threading.Thread(target=self.bridge.serve_forever, daemon=True)

    def _wait_code(self, email: str) -> str:
        after = self._after.get(email, 0)
        for _ in range(100):
            with self.smtp.lock:
                snapshot = list(self.smtp.messages)
            for idx in range(len(snapshot) - 1, after - 1, -1):
                recipient, text = snapshot[idx]
                if recipient != email:
                    continue
                match = re.search(r"\b(\d{6})\b", text)
                if match:
                    self._after[email] = len(snapshot)
                    return match.group(1)
            time.sleep(0.05)
        raise TimeoutError(f"Timed out waiting for verification code for {email}")

    def _build_bridge(self) -> http.server.ThreadingHTTPServer:
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self) -> None:
                parsed = urllib.parse.urlparse(self.path)
                email = urllib.parse.parse_qs(parsed.query).get("email", [""])[0].strip().lower()
                if parsed.path != "/code" or not email.startswith("pm_") or not email.endswith("@example.test"):
                    self.send_error(404)
                    return
                try:
                    code = parent._wait_code(email)
                except TimeoutError:
                    self.send_error(504)
                    return
                payload = json.dumps({"code": code}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        server = http.server.ThreadingHTTPServer((HOST, 0), Handler)
        server.daemon_threads = True
        return server

    def __enter__(self) -> MockMailBridge:
        self._smtp_thread.start()
        self._bridge_thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self.bridge.shutdown()
        self.bridge.server_close()
        self.smtp.shutdown()
        self.smtp.server_close()


class MockSiteverifyServer:
    """Loopback Cloudflare Turnstile Siteverify mock for chat-turnstile suite."""

    def __init__(self) -> None:
        self.requests: list[tuple[str, str]] = []
        self._lock = threading.Lock()
        self._server = self._build_server()
        self.port = self._server.server_address[1]
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    def _build_server(self) -> http.server.ThreadingHTTPServer:
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_POST(self) -> None:
                length = int(self.headers.get("Content-Length", "0"))
                form = urllib.parse.parse_qs(self.rfile.read(length).decode("utf-8"))
                secret = (form.get("secret") or [""])[0]
                token = (form.get("response") or [""])[0]
                with parent._lock:
                    parent.requests.append((self.path, token))

                if self.path != "/turnstile/v0/siteverify" or secret != TURNSTILE_SECRET:
                    reply = {"success": False, "error-codes": ["invalid-input-secret"]}
                elif token.startswith("ok_"):
                    # Token format: ok_<action>_<nonce>, where action is register|login|admin_login|chat_credential.
                    parts = token.split("_")
                    if len(parts) >= 4 and parts[1] in ("admin", "chat"):
                        action = f"{parts[1]}_{parts[2]}"
                    elif len(parts) >= 3:
                        action = parts[1]
                    else:
                        action = "unknown"
                    reply = {
                        "success": True,
                        "action": action,
                        "hostname": TURNSTILE_HOSTNAME,
                    }
                else:
                    reply = {"success": False, "error-codes": ["invalid-input-response"]}

                payload = json.dumps(reply).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        server = http.server.ThreadingHTTPServer((HOST, 0), Handler)
        server.daemon_threads = True
        return server

    def __enter__(self) -> MockSiteverifyServer:
        self._thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self._server.shutdown()
        self._server.server_close()


def wait_server_ready(port: int, proc: subprocess.Popen, log_path: Path, timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            logs = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
            raise RuntimeError(f"Server exited early with code {proc.returncode}:\n{logs[-4000:]}")
        try:
            with socket.create_connection((HOST, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for server on {HOST}:{port}")


@contextmanager
def running_server(
    binary: Path,
    databases,
    model_port: int,
    mail: MockMailBridge | None,
    *,
    admin_password_hash: str,
    turnstile_enabled: bool,
    siteverify_port: int | None = None,
    credential_max_generations: int = 1,
):
    port = free_port()
    with tempfile.TemporaryDirectory(prefix="chat-postman-srv-") as tmp:
        tmp_path = Path(tmp)
        config = json.loads((ROOT / "config.json.example").read_text(encoding="utf-8"))
        config["server"].update({
            "host": HOST,
            "port": port,
            "enable_test_routes": True,
            "io_threads": 2,
            "worker_threads": 4,
            "business_threads": 2,
            "business_queue_size": 64,
            "model_queue_size": 8,
            "personal_token_quota": 1_000_000,
            "site_token_quota": 2_000_000,
        })
        config["mysql"].update({
            "host": HOST,
            "port": databases.mysql_port,
            "database": databases.database,
            "username": MYSQL_USER,
            "password": databases.mysql_password,
            "pool_size": 8,
            "acquire_timeout_ms": 1000,
            "connect_timeout_seconds": 3,
            "io_timeout_seconds": 3,
        })
        config["redis"].update({
            "host": HOST,
            "port": databases.redis_port,
            "username": databases.redis_username,
            "password": databases.redis_password,
            "pool_size": 8,
            "acquire_timeout_ms": 1000,
            "connect_timeout_ms": 1000,
            "io_timeout_ms": 1000,
        })
        ns = databases.namespace
        config["auth"].update({
            "admin_password_hash": admin_password_hash,
            "registration_enabled": True,
            "key_namespace": f"{ns}:auth:account",
            "session_namespace": f"{ns}:auth:session",
            "cookie_name": "chat_pm_session",
            "secure_cookie": False,
            "login_attempts": 1000,
            "operation_attempts": 1000,
            "allowed_origins": [],
        })
        config["auth"]["turnstile"].update({
            "enabled": turnstile_enabled,
            "site_key": TURNSTILE_SITE_KEY if turnstile_enabled else "",
            "secret_key": TURNSTILE_SECRET if turnstile_enabled else "",
            "expected_hostnames": [TURNSTILE_HOSTNAME] if turnstile_enabled else [],
            "timeout_ms": 5000,
            "chat": {
                "credential_ttl_seconds": 1800,
                "credential_max_generations": credential_max_generations,
            },
        })
        config["email"].update({
            "key_namespace": f"{ns}:auth:email",
            "resend_interval_seconds": 1,
        })
        if mail is not None:
            config["email"]["smtp"].update({
                "host": HOST,
                "port": mail.smtp_port,
                "security": "tls",
                "from_address": "chat@example.test",
                "from_name": "Chat Test",
                "ca_file": str(mail.cert_path),
                "timeout_ms": 3000,
            })
        else:
            config["email"]["smtp"]["host"] = ""

        config["models"] = [{
            "provider": "deepseek",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "model": "deepseek-v4-flash",
            "supports_image_input": True,
            "max_output_tokens": 512,
            "temperature": None,
            "top_p": None,
            "timeout_ms": 15000,
            "connect_timeout_ms": 3000,
            "stream_idle_timeout_ms": 15000,
            "max_response_bytes": 4194304,
            "max_stream_bytes": 67108864,
            "max_sse_event_bytes": 262144,
            "api_key": "fixture-key",
        }]
        config["models"].append({**config["models"][0], "model": "deepseek-v4-pro", "supports_image_input": False})

        config_path = tmp_path / "config.json"
        config_path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")
        (tmp_path / "frontend").symlink_to(ROOT / "frontend", target_is_directory=True)
        log_path = tmp_path / "server.log"
        env = dict(os.environ)
        if siteverify_port is not None:
            env["CHAT_TEST_SITEVERIFY_PORT"] = str(siteverify_port)

        with log_path.open("w+", encoding="utf-8") as log_file:
            proc = subprocess.Popen(
                [str(binary.resolve())],
                cwd=str(tmp_path),
                env=env,
                stdout=log_file,
                stderr=log_file,
            )
            try:
                wait_server_ready(port, proc, log_path)
                yield port, log_path
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)


SUITE_EXPECTED_UPSTREAM_CALLS = {
    "chat": 10,
    "turnstile": 2,
}


def extract_summary_stats(summary: dict, collection_path: Path, output_dir: Path) -> tuple[int, int, int, int, int]:
    """Return (executed_requests, skipped_requests, total_assertions, failed_assertions, request_errors)."""
    stats = summary.get("stats") or {}

    def _get(group: str, key: str, default: int = 0) -> int:
        node = stats.get(group, {})
        if isinstance(node, dict) and key in node:
            return int(node[key])
        return default

    executed = _get("executedRequests", "executed")
    request_errors = _get("executedRequests", "errors")
    assertions_total = _get("tests", "executed")
    assertions_failed = _get("tests", "failed")
    failures_list = summary.get("failures") or []
    if assertions_failed == 0 and isinstance(failures_list, list) and failures_list:
        assertions_failed = len(failures_list)
    total_files = len(list(collection_path.rglob("*.request.yaml")))
    skipped = max(0, total_files - executed)
    # Also scan streaming execution log for pm.execution.skipRequest() markers.
    for exec_file in sorted(output_dir.glob("*.collection-run-executions.yaml")):
        text = exec_file.read_text(encoding="utf-8", errors="replace")
        skipped_entries = len(re.findall(r"(?m)^\s*skipped:\s*true\s*$", text))
        skipped = max(skipped, skipped_entries)
    return executed, skipped, assertions_total, assertions_failed, request_errors


def run_suite(
    postman_cli: str,
    binary: Path,
    backend_label: str,
    suite: str,
    collection_path: Path,
    environment_path: Path,
    output_root: Path,
    *,
    no_mail: bool,
    expected_upstream_calls: int | None,
) -> None:
    suite_output = output_root / f"{backend_label}-{suite}"
    if suite_output.exists():
        shutil.rmtree(suite_output)
    suite_output.mkdir(parents=True, exist_ok=True)

    admin_password = f"AdminPm_{secrets.token_hex(8)}!"
    admin_hash = scrypt_hash(admin_password)
    turnstile_enabled = suite == "turnstile"

    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(MockModelServer())
        temp_dir = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-pm-deps-")))
        mail = None if (no_mail or turnstile_enabled) else stack.enter_context(MockMailBridge(temp_dir))
        siteverify = stack.enter_context(MockSiteverifyServer()) if turnstile_enabled else None

        port, server_log = stack.enter_context(
            running_server(
                binary,
                databases,
                model.port,
                mail,
                admin_password_hash=admin_hash,
                turnstile_enabled=turnstile_enabled,
                siteverify_port=siteverify.port if siteverify else None,
                credential_max_generations=1,
            )
        )

        cmd = [
            postman_cli,
            "collection",
            "run",
            str(collection_path.resolve()),
            "-e",
            str(environment_path.resolve()),
            "--env-var",
            f"base_url=http://{HOST}:{port}",
            "--env-var",
            f"admin_password={admin_password}",
            "--env-var",
            f"turnstile_site_key={TURNSTILE_SITE_KEY}",
            "--no-report-events",
            "--timeout-request",
            "20000",
            "--timeout-script",
            "15000",
            "--output",
            str(suite_output.resolve()),
        ]
        if mail is not None:
            cmd += ["--env-var", f"test_mail_url=http://{HOST}:{mail.bridge_port}"]
        else:
            cmd += ["--env-var", "test_mail_url="]

        print(f"\n==> [{backend_label}] Running Postman suite '{suite}': {collection_path.relative_to(ROOT)}", flush=True)
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        (suite_output / "console.txt").write_text(result.stdout, encoding="utf-8")
        if result.returncode != 0:
            print(result.stdout[-6000:], flush=True)
            if server_log.exists():
                print("--- Server log tail ---\n" + server_log.read_text(encoding="utf-8", errors="replace")[-3000:], flush=True)
            raise AssertionError(f"[{backend_label}/{suite}] Postman CLI exited with code {result.returncode}")

        summary = load_run_summary(suite_output)
        executed, skipped, assertions_total, assertions_failed, request_errors = extract_summary_stats(
            summary, collection_path, suite_output
        )
        # Also detect skipped requests from console table if summary omits skipped count.
        console_skipped = 0
        match = re.search(r"│\s*skipped\s*│\s*(\d+)\s*│", result.stdout)
        if match:
            console_skipped = int(match.group(1))
        effective_skipped = max(skipped, console_skipped)

        print(
            f"    [{backend_label}/{suite}] PASS | requests={executed} skipped={effective_skipped} "
            f"errors={request_errors} assertions={assertions_total} failed={assertions_failed} "
            f"upstream_calls={len(model.calls)}",
            flush=True,
        )
        if request_errors != 0:
            raise AssertionError(f"[{backend_label}/{suite}] Expected 0 request errors, got {request_errors}")
        if assertions_total == 0:
            raise AssertionError(f"[{backend_label}/{suite}] Expected >0 executed assertions, got 0")
        if assertions_failed != 0:
            raise AssertionError(f"[{backend_label}/{suite}] Expected 0 failed assertions, got {assertions_failed}")
        if not no_mail and effective_skipped != 0:
            raise AssertionError(f"[{backend_label}/{suite}] Expected 0 skipped requests in isolated mode, got {effective_skipped}")
        if expected_upstream_calls is not None and len(model.calls) != expected_upstream_calls:
            raise AssertionError(
                f"[{backend_label}/{suite}] Expected {expected_upstream_calls} mock model upstream calls, "
                f"got {len(model.calls)}: {[c[0] for c in model.calls]}"
            )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--postman", help="Path to Postman CLI executable (not Postman Desktop)")
    parser.add_argument("--binary", type=Path, help="Single server binary to test")
    parser.add_argument("--reactor", type=Path, help="Reactor backend server binary")
    parser.add_argument("--proactor", type=Path, help="Proactor backend server binary")
    parser.add_argument(
        "--suite",
        choices=["chat", "turnstile", "all"],
        default="all",
        help="Which Postman v3 suite to execute (default: all)",
    )
    parser.add_argument("--collection", type=Path, help="Override collection path (single-suite mode)")
    parser.add_argument(
        "--environment",
        type=Path,
        default=ROOT / "postman/environments/ci.environment.yaml",
        help="Postman v3 environment file path",
    )
    parser.add_argument("--no-mail", action="store_true", help="Omit test_mail_url to verify graceful email skip")
    parser.add_argument("--output", type=Path, help="Directory to keep Postman YAML run summaries")
    parser.add_argument(
        "--expected-upstream-calls",
        type=int,
        default=None,
        help="Assert exact number of mock LLM upstream calls (single-suite mode)",
    )
    args = parser.parse_args()

    try:
        postman_cli, cli_version = find_postman_cli(args.postman)
    except PostmanCliError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    print(f"Using Postman CLI {cli_version}: {postman_cli}", flush=True)

    targets: list[tuple[str, Path]] = []
    if args.reactor:
        targets.append(("reactor", args.reactor))
    if args.proactor:
        targets.append(("proactor", args.proactor))
    if args.binary:
        targets.append(("binary", args.binary))
    if not targets:
        targets.append(("default", ROOT / "build/server"))

    for label, binary in targets:
        if not binary.exists():
            print(f"ERROR: Server binary for {label} not found: {binary}", file=sys.stderr)
            return 2

    suites: list[tuple[str, Path]] = []
    if args.collection:
        suites.append((args.suite if args.suite != "all" else "custom", args.collection))
    else:
        if args.suite in ("chat", "all"):
            suites.append(("chat", ROOT / "postman/collections/chat"))
        if args.suite in ("turnstile", "all"):
            suites.append(("turnstile", ROOT / "postman/collections/chat-turnstile"))

    for suite_name, path in suites:
        if not path.exists():
            print(f"ERROR: Postman v3 collection for suite '{suite_name}' not found: {path}", file=sys.stderr)
            return 2

    with ExitStack() as outer:
        output_root = args.output
        if output_root is None:
            output_root = Path(outer.enter_context(tempfile.TemporaryDirectory(prefix="chat-postman-out-")))
        else:
            output_root.mkdir(parents=True, exist_ok=True)

        for label, binary in targets:
            for suite_name, collection_path in suites:
                if args.expected_upstream_calls is not None and len(suites) == 1:
                    expected = args.expected_upstream_calls
                elif args.collection is None:
                    expected = SUITE_EXPECTED_UPSTREAM_CALLS.get(suite_name)
                else:
                    expected = None
                run_suite(
                    postman_cli,
                    binary,
                    label,
                    suite_name,
                    collection_path,
                    args.environment,
                    output_root,
                    no_mail=args.no_mail,
                    expected_upstream_calls=expected,
                )
    return 0


if __name__ == "__main__":
    sys.exit(main())
