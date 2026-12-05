#!/usr/bin/env python3
"""Exercise HTTP/1.1 Keep-Alive, pipelining, close boundaries, and idle timeout on both backends."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import runpy
import socket
import subprocess
import threading
import time
import uuid


ROOT = Path(__file__).resolve().parents[1]
SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
HOST = SUITE["HOST"]
IDLE_SECONDS = SUITE["IDLE_SECONDS"]
require = SUITE["require"]


class MockModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        stream = bool(request.get("stream", False))
        if stream:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.wfile.write(b'data: {"choices":[{"delta":{"content":"ok"}}]}\n\n')
            self.wfile.write(b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n')
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        else:
            body = b'{"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}]}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)


@contextmanager
def mock_model_server():
    with ThreadingHTTPServer((HOST, 0), MockModelHandler) as server:
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def read_exact(wire, count: int) -> bytes:
    chunks = []
    remaining = count
    while remaining > 0:
        part = wire.read(remaining)
        require(part, f"unexpected EOF with {remaining} bytes left")
        chunks.append(part)
        remaining -= len(part)
    return b"".join(chunks)


def read_http_response(wire):
    status_line = wire.readline(8193)
    require(status_line.endswith(b"\r\n") and status_line.startswith(b"HTTP/1.1 "),
            f"unexpected status line: {status_line!r}")
    status_code = int(status_line.split(b" ", 2)[1])
    headers = http.client.parse_headers(wire)
    if status_code == 204:
        return status_code, status_line, headers, b""
    if headers.get("Transfer-Encoding", "").lower() == "chunked":
        body = b"".join(SUITE["chunk_payloads"](wire))
        return status_code, status_line, headers, body
    length_header = headers.get("Content-Length")
    require(length_header is not None, f"missing Content-Length for status {status_code}: {headers}")
    body = read_exact(wire, int(length_header))
    return status_code, status_line, headers, body


def raw_get(host: str, port: int, path: str, extra_headers: dict[str, str] | None = None) -> bytes:
    lines = [f"GET {path} HTTP/1.1", f"Host: {host}:{port}"]
    for k, v in (extra_headers or {}).items():
        lines.append(f"{k}: {v}")
    return ("\r\n".join(lines) + "\r\n\r\n").encode("ascii")


def raw_post(host: str, port: int, path: str, body: bytes, extra_headers: dict[str, str] | None = None) -> bytes:
    lines = [
        f"POST {path} HTTP/1.1",
        f"Host: {host}:{port}",
        f"Content-Length: {len(body)}",
    ]
    for k, v in (extra_headers or {}).items():
        lines.append(f"{k}: {v}")
    return ("\r\n".join(lines) + "\r\n\r\n").encode("ascii") + body


def assert_eof(peer: socket.socket, wire, context: str) -> None:
    trailing = wire.read(1)
    require(trailing == b"", f"{context}: expected EOF after close, got {trailing!r}")
    peer.settimeout(2)
    require(peer.recv(1) == b"", f"{context}: underlying socket did not reach EOF")


def case_sequential_reuse(chat):
    conn = http.client.HTTPConnection(HOST, chat.port, timeout=5)
    try:
        conn.request("GET", "/api/hello")
        r1 = conn.getresponse()
        b1 = r1.read()
        require(r1.status == 200 and b1 == b"Hello from C++ HTTP server\n", f"unexpected /api/hello: {r1.status} {b1!r}")
        require(r1.getheader("Connection") is None, f"unexpected Connection header: {r1.getheader('Connection')!r}")
        local_port = conn.sock.getsockname()[1]

        conn.request("POST", "/api/echo", body=b"reuse-payload", headers={"Content-Length": "13"})
        r2 = conn.getresponse()
        b2 = r2.read()
        require(r2.status == 200 and b2 == b"reuse-payload", f"unexpected /api/echo: {r2.status} {b2!r}")
        require(r2.getheader("Connection") is None, "echo returned Connection header")
        require(conn.sock.getsockname()[1] == local_port, "HTTPConnection reopened socket for POST /api/echo")

        conn.request("GET", "/vendor/markdown.js")
        r3 = conn.getresponse()
        b3 = r3.read()
        expected_js = (ROOT / "frontend/vendor/markdown.js").read_bytes()
        require(r3.status == 200 and b3 == expected_js, f"static file mismatch: {r3.status}, len={len(b3)}")
        require(r3.getheader("Connection") is None, "static file returned Connection header")
        require(conn.sock.getsockname()[1] == local_port, "HTTPConnection reopened socket after large static file")

        headers = {"Cookie": chat.cookie, "X-Chat-Request": "1", "Content-Type": "application/json"}
        conn.request("GET", "/api/auth/me", headers={"Cookie": chat.cookie})
        r4 = conn.getresponse()
        me = json.loads(r4.read())
        require(r4.status == 200 and "user" in me, f"unexpected /api/auth/me: {r4.status} {me}")
        require(conn.sock.getsockname()[1] == local_port, "HTTPConnection reopened socket for /api/auth/me")

        conn.request("POST", "/api/conversations", body=json.dumps({"title": "keepalive"}), headers=headers)
        r5 = conn.getresponse()
        created = json.loads(r5.read())
        require(r5.status == 201 and created["conversation"]["title"] == "keepalive", f"unexpected create: {r5.status}")
        require(conn.sock.getsockname()[1] == local_port, "HTTPConnection reopened socket for async POST")

        conn.request("GET", "/api/hello")
        r6 = conn.getresponse()
        require(r6.status == 200 and r6.read() == b"Hello from C++ HTTP server\n", "final reused hello failed")
        require(conn.sock.getsockname()[1] == local_port, "HTTPConnection reopened socket on final check")
    finally:
        conn.close()
    return f"reused single TCP port across 6 mixed sync/async/large requests"


def case_byte_by_byte_and_boundaries(chat):
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            req1 = raw_get(HOST, chat.port, "/api/hello")
            for idx in range(len(req1)):
                peer.sendall(req1[idx : idx + 1])
            s1, _, h1, b1 = read_http_response(wire)
            require(s1 == 200 and b1 == b"Hello from C++ HTTP server\n" and h1.get("Connection") is None,
                    f"byte-by-byte failed: {s1} {h1}")

            max_body = b"A" * (256 * 1024)
            peer.sendall(raw_post(HOST, chat.port, "/api/echo", max_body))
            s2, _, h2, b2 = read_http_response(wire)
            require(s2 == 200 and b2 == max_body and h2.get("Connection") is None,
                    f"256 KiB boundary failed: {s2} len={len(b2)}")

            prefix = f"GET /api/hello HTTP/1.1\r\nHost: {HOST}:{chat.port}\r\nX-Pad: ".encode("ascii")
            pad_len = 16384 - len(prefix)
            require(pad_len > 0, "unexpected header prefix length")
            max_header_req = prefix + (b"h" * pad_len) + b"\r\n\r\n"
            require(len(max_header_req) == 16388, "header boundary size mismatch")
            peer.sendall(max_header_req)
            s3, _, h3, b3 = read_http_response(wire)
            require(s3 == 200 and b3 == b"Hello from C++ HTTP server\n" and h3.get("Connection") is None,
                    f"16 KiB header boundary failed: {s3} {h3}")

            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s4, _, _, b4 = read_http_response(wire)
            require(s4 == 200 and b4 == b"Hello from C++ HTTP server\n", "follow-up after boundaries failed")
    return "byte-by-byte + 256 KiB body + 16384 B header boundaries reused cleanly"


def case_pipeline_sync(chat):
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            batch = (
                raw_get(HOST, chat.port, "/api/hello")
                + raw_post(HOST, chat.port, "/api/echo", b"alpha")
                + raw_post(HOST, chat.port, "/api/echo", b"beta-gamma")
                + raw_get(HOST, chat.port, "/api/auth/config")
                + raw_get(HOST, chat.port, "/api/hello")
            )
            split = len(batch) // 2
            peer.sendall(batch[:split])
            time.sleep(0.02)
            peer.sendall(batch[split:])

            expected = [
                (200, b"Hello from C++ HTTP server\n"),
                (200, b"alpha"),
                (200, b"beta-gamma"),
                (200, None),
                (200, b"Hello from C++ HTTP server\n"),
            ]
            for idx, (exp_status, exp_body) in enumerate(expected):
                status, _, headers, body = read_http_response(wire)
                require(status == exp_status and headers.get("Connection") is None,
                        f"pipeline item {idx}: status={status} headers={headers}")
                if exp_body is not None:
                    require(body == exp_body, f"pipeline item {idx}: got {body!r}, expected {exp_body!r}")
                else:
                    require("registration_enabled" in json.loads(body), "auth config JSON invalid")

            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s_after, _, _, b_after = read_http_response(wire)
            require(s_after == 200 and b_after == b"Hello from C++ HTTP server\n", "post-pipeline request failed")
    return "5 pipelined sync requests + follow-up succeeded in FIFO order"


def case_pipeline_async_and_backpressure(chat):
    # 1. Async business request followed immediately by pipelined sync requests
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            payload = json.dumps({"title": "pipe-async"}).encode("utf-8")
            async_req = raw_post(
                HOST,
                chat.port,
                "/api/conversations",
                payload,
                {"Cookie": chat.cookie, "X-Chat-Request": "1", "Content-Type": "application/json"},
            )
            batch = (
                async_req
                + raw_get(HOST, chat.port, "/api/hello")
                + raw_post(HOST, chat.port, "/api/echo", b"after-async")
            )
            peer.sendall(batch)
            s1, _, _, b1 = read_http_response(wire)
            s2, _, _, b2 = read_http_response(wire)
            s3, _, _, b3 = read_http_response(wire)
            require(s1 == 201 and json.loads(b1)["conversation"]["title"] == "pipe-async", f"async item failed: {s1}")
            require(s2 == 200 and b2 == b"Hello from C++ HTTP server\n", f"pipelined hello failed: {s2} {b2!r}")
            require(s3 == 200 and b3 == b"after-async", f"pipelined echo failed: {s3} {b3!r}")

    # 2. Large response (> out_ 64 KiB) backpressure with pipelined trailing requests
    expected_js = (ROOT / "frontend/vendor/markdown.js").read_bytes()
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        peer.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        with peer.makefile("rb") as wire:
            batch = (
                raw_get(HOST, chat.port, "/vendor/markdown.js")
                + raw_get(HOST, chat.port, "/api/hello")
                + raw_post(HOST, chat.port, "/api/echo", b"after-big")
            )
            peer.sendall(batch)
            s1, _, _, b1 = read_http_response(wire)
            s2, _, _, b2 = read_http_response(wire)
            s3, _, _, b3 = read_http_response(wire)
            require(s1 == 200 and b1 == expected_js, f"large static pipeline mismatch: {s1} len={len(b1)}")
            require(s2 == 200 and b2 == b"Hello from C++ HTTP server\n", "hello after large static failed")
            require(s3 == 200 and b3 == b"after-big", "echo after large static failed")

    # 3. Large pipelined batch (> in_ 64 KiB) hitting read backpressure
    chunk_body = b"P" * 4096
    count = 20
    with socket.create_connection((HOST, chat.port), timeout=10) as peer:
        with peer.makefile("rb") as wire:
            batch = b"".join(raw_post(HOST, chat.port, "/api/echo", f"{i:02d}".encode() + chunk_body) for i in range(count))
            require(len(batch) > 80 * 1024, "batch must exceed 64 KiB input buffer")
            # Send from a thread so small socket buffers cannot deadlock with reading.
            sender = threading.Thread(target=peer.sendall, args=(batch,))
            sender.start()
            for i in range(count):
                s, _, _, b = read_http_response(wire)
                require(s == 200 and b == f"{i:02d}".encode() + chunk_body, f"large batch item {i} mismatch")
            sender.join(timeout=5)
            require(not sender.is_alive(), "sender thread stalled")
    return "async + 578 KiB out backpressure + 80 KiB in backpressure pipelines passed"


def case_connection_close_negotiation(chat):
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s1, _, h1, b1 = read_http_response(wire)
            require(s1 == 200 and b1 == b"Hello from C++ HTTP server\n" and h1.get("Connection") is None,
                    "first request should stay keep-alive")

            # Send Connection: close followed immediately by another pipelined request.
            # Server must respond only once with Connection: close and close before processing the trailing request.
            peer.sendall(
                raw_get(HOST, chat.port, "/api/hello", {"Connection": "close"})
                + raw_get(HOST, chat.port, "/api/hello")
            )
            s2, _, h2, b2 = read_http_response(wire)
            require(s2 == 200 and b2 == b"Hello from C++ HTTP server\n", f"second request failed: {s2}")
            require((h2.get("Connection") or "").lower() == "close",
                    f"expected Connection: close header, got {h2.get('Connection')!r}")
            assert_eof(peer, wire, "Connection: close with trailing pipeline")
    return "Connection: close honoured and trailing pipelined request ignored"


def case_half_close_cases(chat):
    # A. Clean idle FIN after completed request must close silently without 400
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s1, _, _, _ = read_http_response(wire)
            require(s1 == 200, "idle FIN setup request failed")
            peer.shutdown(socket.SHUT_WR)
            assert_eof(peer, wire, "idle clean FIN")

    # B. Clean 0-byte FIN immediately after connect must also close silently without 400
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        peer.shutdown(socket.SHUT_WR)
        require(peer.recv(1024) == b"", "zero-byte immediate FIN returned data")

    # C. Complete async request + immediate FIN must deliver response then EOF
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/auth/me", {"Cookie": chat.cookie}))
            peer.shutdown(socket.SHUT_WR)
            s1, _, h1, b1 = read_http_response(wire)
            require(s1 == 200 and "user" in json.loads(b1), f"async half-close failed: {s1}")
            require((h1.get("Connection") or "").lower() in ("", "close"),
                    f"unexpected Connection header on half-close: {h1.get('Connection')!r}")
            assert_eof(peer, wire, "async request + FIN")

    # D. Two pipelined complete requests + immediate FIN must deliver both then EOF
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(
                raw_get(HOST, chat.port, "/api/hello")
                + raw_post(HOST, chat.port, "/api/echo", b"second-before-fin")
            )
            peer.shutdown(socket.SHUT_WR)
            s1, _, _, b1 = read_http_response(wire)
            s2, _, h2, b2 = read_http_response(wire)
            require(s1 == 200 and b1 == b"Hello from C++ HTTP server\n", "first pipelined+FIN failed")
            require(s2 == 200 and b2 == b"second-before-fin", "second pipelined+FIN failed")
            require((h2.get("Connection") or "").lower() in ("", "close"),
                    f"unexpected Connection header on pipelined+FIN: {h2.get('Connection')!r}")
            assert_eof(peer, wire, "pipelined + FIN")

    # E. Partial second request + FIN must return 400 with Connection: close then EOF
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s1, _, _, _ = read_http_response(wire)
            require(s1 == 200, "partial FIN setup failed")
            peer.sendall(b"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nabc")
            peer.shutdown(socket.SHUT_WR)
            s2, _, h2, b2 = read_http_response(wire)
            require(s2 == 400 and "error" in json.loads(b2), f"expected 400 on partial body FIN, got {s2} {b2!r}")
            require((h2.get("Connection") or "").lower() == "close", "400 must include Connection: close")
            assert_eof(peer, wire, "partial body FIN")
    return "idle FIN, zero-byte FIN, async FIN, pipelined+FIN, and partial-body FIN verified"


def case_parser_error_closes(chat):
    bad_requests = [
        ("http1.0", b"GET /api/hello HTTP/1.0\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n", 400),
        ("transfer-encoding", b"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400),
        ("missing-cl", b"POST /api/echo HTTP/1.1\r\nHost: localhost\r\n\r\n", 411),
        ("too-large-body", b"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 262145\r\n\r\n", 413),
        ("too-large-header", (
            f"GET /api/hello HTTP/1.1\r\nHost: {HOST}:{chat.port}\r\nX-Pad: ".encode("ascii")
            + (b"x" * (16385 - len(f"GET /api/hello HTTP/1.1\r\nHost: {HOST}:{chat.port}\r\nX-Pad: ")))
            + b"\r\n\r\n"
        ), 431),
    ]
    for label, raw_bad, expected_status in bad_requests:
        with socket.create_connection((HOST, chat.port), timeout=5) as peer:
            with peer.makefile("rb") as wire:
                peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
                s1, _, _, _ = read_http_response(wire)
                require(s1 == 200, f"{label}: setup hello failed")
                peer.sendall(raw_bad)
                s2, _, h2, b2 = read_http_response(wire)
                require(s2 == expected_status and "error" in json.loads(b2),
                        f"{label}: expected {expected_status}, got {s2} {b2!r}")
                require((h2.get("Connection") or "").lower() == "close",
                        f"{label}: expected Connection: close, got {h2.get('Connection')!r}")
                assert_eof(peer, wire, label)
    return "all 5 parser/framing errors forced Connection: close after reused request"


def case_app_error_and_204_reuse(chat):
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            origin = f"http://{HOST}:{chat.port}"
            peer.sendall(
                f"OPTIONS /api/conversations HTTP/1.1\r\nHost: {HOST}:{chat.port}\r\nOrigin: {origin}\r\n\r\n".encode("ascii")
            )
            s1, _, h1, _ = read_http_response(wire)
            require(s1 == 204 and h1.get("Content-Length") is None and h1.get("Connection") is None,
                    f"204 preflight failed: {s1} headers={dict(h1)}")

            peer.sendall(raw_post(HOST, chat.port, "/api/conversations", b"{}", {"Content-Type": "application/json"}))
            s2, _, h2, b2 = read_http_response(wire)
            require(s2 == 403 and json.loads(b2)["code"] == "csrf_rejected" and h2.get("Connection") is None,
                    f"403 CSRF failed: {s2} {b2!r}")

            peer.sendall(raw_get(HOST, chat.port, "/api/auth/me"))
            s3, _, h3, b3 = read_http_response(wire)
            require(s3 == 401 and json.loads(b3)["code"] == "unauthenticated" and h3.get("Connection") is None,
                    f"401 failed: {s3} {b3!r}")

            peer.sendall(raw_get(HOST, chat.port, "/api/test/error"))
            s4, _, h4, b4 = read_http_response(wire)
            require(s4 == 500 and json.loads(b4)["code"] == "internal" and h4.get("Connection") is None,
                    f"500 failed: {s4} {b4!r}")

            peer.sendall(raw_get(HOST, chat.port, "/does-not-exist"))
            s5, _, h5, _ = read_http_response(wire)
            require(s5 == 404 and h5.get("Connection") is None, f"404 failed: {s5}")

            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s6, _, h6, b6 = read_http_response(wire)
            require(s6 == 200 and b6 == b"Hello from C++ HTTP server\n" and h6.get("Connection") is None,
                    "connection did not stay alive across 204/403/401/500/404")
    return "204 (without Content-Length) and 403/401/500/404 kept connection alive"


def case_sse_closes_connection(chat):
    created, _ = chat.api("/api/conversations", 201, {"title": "sse-close"})
    conv_id = created["conversation"]["id"]
    with socket.create_connection((HOST, chat.port), timeout=5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s1, _, h1, _ = read_http_response(wire)
            require(s1 == 200 and h1.get("Connection") is None, "pre-SSE hello should stay keep-alive")

            payload = json.dumps({
                "conversation_id": conv_id,
                "request_id": uuid.uuid4().hex,
                "provider": "local-test",
                "model": "long-timeout",
                "stream": True,
                "content": "hi",
            }).encode("utf-8")
            peer.sendall(raw_post(
                HOST,
                chat.port,
                "/api/chat",
                payload,
                {"Cookie": chat.cookie, "X-Chat-Request": "1", "Content-Type": "application/json"},
            ))
            status_line = wire.readline(8193)
            headers = http.client.parse_headers(wire)
            require(status_line.startswith(b"HTTP/1.1 200 "), f"SSE failed: {status_line!r}")
            require((headers.get("Connection") or "").lower() == "close",
                    f"SSE must return Connection: close, got {headers.get('Connection')!r}")
            events = [frame["event"] for _, frame in SUITE["frames"](wire, time.monotonic()) if "event" in frame]
            require(events == ["meta", "delta", "done"], f"unexpected SSE events: {events}")
            assert_eof(peer, wire, "SSE completion")
    return "reused connection switched to SSE, emitted Connection: close, and closed on done"


def case_idle_timeout(chat):
    with socket.create_connection((HOST, chat.port), timeout=IDLE_SECONDS + 5) as peer:
        with peer.makefile("rb") as wire:
            peer.sendall(raw_get(HOST, chat.port, "/api/hello"))
            s1, _, h1, b1 = read_http_response(wire)
            require(s1 == 200 and b1 == b"Hello from C++ HTTP server\n" and h1.get("Connection") is None,
                    "idle-timeout setup failed")
            started = time.monotonic()
            require(peer.recv(1) == b"", "idle keep-alive socket returned unexpected data instead of EOF")
            elapsed = time.monotonic() - started
            require(IDLE_SECONDS - 0.5 <= elapsed <= IDLE_SECONDS + 3,
                    f"idle keep-alive closed at {elapsed:.2f}s, expected ~{IDLE_SECONDS}s")
    return f"idle keep-alive socket closed after {elapsed:.2f}s"


CASES = {
    "sequential-reuse": case_sequential_reuse,
    "byte-by-byte-and-boundaries": case_byte_by_byte_and_boundaries,
    "pipeline-sync": case_pipeline_sync,
    "pipeline-async-and-backpressure": case_pipeline_async_and_backpressure,
    "connection-close-negotiation": case_connection_close_negotiation,
    "half-close-cases": case_half_close_cases,
    "parser-error-closes": case_parser_error_closes,
    "app-error-and-204-reuse": case_app_error_and_204_reuse,
    "sse-closes-connection": case_sse_closes_connection,
    "idle-timeout": case_idle_timeout,
}


def run_backend(name: str, binary: Path, databases, cases: tuple[str, ...]) -> int:
    failures = 0
    with mock_model_server() as model, SUITE["chat_server"](
        binary,
        model,
        databases,
        server_options={"enable_test_routes": True},
        serve_frontend=True,
    ) as chat:
        for case in cases:
            try:
                result = CASES[case](chat)
                print(f"PASS {name}/{case}: {result}", flush=True)
            except Exception as error:
                failures += 1
                print(f"FAIL {name}/{case}: {error}", flush=True)
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path, required=True)
    parser.add_argument("--proactor", type=Path, required=True)
    parser.add_argument("--case", action="append", choices=CASES, help="run only this case (repeatable)")
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ("reactor", "proactor")}
    for name, binary in backends.items():
        try:
            result = subprocess.run([binary, "--network-backend"], capture_output=True, text=True, check=True, timeout=5)
        except (OSError, subprocess.SubprocessError):
            parser.error(f"cannot query the network backend of {binary}")
        if result.stdout.strip() != name:
            parser.error(f"--{name} expects a {name} binary, got {result.stdout.strip()!r}")
    cases = tuple(dict.fromkeys(args.case)) if args.case else tuple(CASES)
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as pool:
        databases = SUITE["start_databases"](stack)
        futures = [pool.submit(run_backend, name, binary, databases, cases) for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f"{2 * len(cases) - failures} passed, {failures} failed")
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
