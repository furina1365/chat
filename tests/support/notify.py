import base64
from contextlib import contextmanager
import hashlib
import hmac
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import re
import socket
import subprocess
import threading
import time
from tests.support import http as SUITE
HOST = SUITE.HOST
require = SUITE.require
wait_for = SUITE.wait_for


def pick_unused_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def verify_feishu_signature(payload, secret):
    timestamp = payload.get("timestamp")
    sign = payload.get("sign")
    require(isinstance(timestamp, str) and timestamp.isdigit(), f"invalid Feishu timestamp: {timestamp!r}")
    require(isinstance(sign, str) and len(sign) > 0, f"missing Feishu sign: {sign!r}")
    now = int(time.time())
    require(abs(now - int(timestamp)) <= 300, f"Feishu timestamp drift too large: {timestamp} vs {now}")
    expected = base64.b64encode(
        hmac.new(f"{timestamp}\n{secret}".encode("utf-8"), b"", hashlib.sha256).digest()
    ).decode("utf-8")
    require(hmac.compare_digest(sign, expected), f"Feishu HMAC-SHA256 mismatch: got {sign!r}, expected {expected!r}")


def extract_card_markdown(payload):
    require(payload.get("msg_type") == "interactive", f"expected interactive card, got {payload!r}")
    card = payload.get("card")
    require(isinstance(card, dict), f"missing card object: {payload!r}")
    elements = card.get("elements")
    require(isinstance(elements, list) and elements, f"missing card elements: {card!r}")
    chunks = []
    for element in elements:
        if isinstance(element, dict) and element.get("tag") == "markdown":
            chunks.append(element.get("content", ""))
    return "\n".join(chunks)


def assert_relative_code_location(markdown):
    match = re.search(r"`(backend/[A-Za-z0-9_./-]+:[1-9][0-9]*)`\s*\(`([A-Za-z_][A-Za-z0-9_:()]+)`\)", markdown)
    require(match is not None, f"missing normalized relative code location in card markdown:\n{markdown}")
    return match.group(1), match.group(2)


class MockFeishuHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b""
        content_type = self.headers.get("Content-Type", "")
        try:
            payload = json.loads(raw.decode("utf-8"))
        except Exception as exc:
            payload = {"_parse_error": str(exc), "_raw": raw.decode("utf-8", errors="replace")}

        record = {
            "path": self.path,
            "content_type": content_type,
            "payload": payload,
            "received_at": time.monotonic(),
        }
        behavior = self.server.get_behavior(self.path)
        delay = behavior.get("delay", 0.0)
        if delay > 0:
            self.server.stop_event.wait(delay)

        with self.server.lock:
            self.server.requests.append(record)

        status = behavior.get("status", 200)
        body = behavior.get("body", {"code": 0, "msg": "success"})
        encoded = json.dumps(body).encode("utf-8")
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(encoded)))
            self.end_headers()
            self.wfile.write(encoded)
        except (BrokenPipeError, ConnectionResetError):
            pass


class MockFeishuServer:
    def __init__(self):
        self._httpd = ThreadingHTTPServer((HOST, 0), MockFeishuHandler)
        self._httpd.lock = threading.Lock()
        self._httpd.requests = []
        self._httpd.behaviors = {}
        self._httpd.stop_event = threading.Event()
        self._httpd.get_behavior = self._get_behavior
        self.port = self._httpd.server_address[1]
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)

    def _get_behavior(self, path):
        with self._httpd.lock:
            return dict(self._httpd.behaviors.get(path, {}))

    def set_behavior(self, path, *, status=200, body=None, delay=0.0):
        with self._httpd.lock:
            self._httpd.behaviors[path] = {
                "status": status,
                "body": {"code": 0, "msg": "success"} if body is None else body,
                "delay": delay,
            }

    def clear(self):
        with self._httpd.lock:
            self._httpd.requests.clear()
            self._httpd.behaviors.clear()

    def url(self, path):
        return f"http://{HOST}:{self.port}{path}"

    def requests(self, path=None):
        with self._httpd.lock:
            if path is None:
                return list(self._httpd.requests)
            return [entry for entry in self._httpd.requests if entry["path"] == path]

    def start(self):
        self._thread.start()

    def close(self):
        self._httpd.stop_event.set()
        self._httpd.shutdown()
        self._thread.join(timeout=5)
        self._httpd.server_close()


@contextmanager
def mock_feishu():
    server = MockFeishuServer()
    server.start()
    try:
        yield server
    finally:
        server.close()


def http_request(port, method, path, body=None, headers=None, timeout=5):
    conn = http.client.HTTPConnection(HOST, port, timeout=timeout)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        resp = conn.getresponse()
        return resp.status, resp.getheader("Content-Type", ""), resp.read()
    finally:
        conn.close()


def wait_for_server(port, process):
    def probe():
        require(process.poll() is None, f"server exited unexpectedly with code {process.returncode}")
        try:
            status, _, _ = http_request(port, "GET", "/api/auth/config")
            return status == 200
        except OSError:
            return False

    wait_for(f"HTTP server on {HOST}:{port}", 15, probe)


def check_version_flag(binary):
    output = subprocess.check_output([binary, "--version"], text=True, timeout=5).strip()
    require(bool(output), "--version output must be non-empty")
    require("\n" not in output, f"--version must be single-line, got {output!r}")
    return output
