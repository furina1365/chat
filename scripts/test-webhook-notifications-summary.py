#!/usr/bin/env python3
"""End-to-end regression tests for periodic summary cards, self-metrics, slow webhooks, and fast SIGTERM (#83)."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import runpy
import socket
import subprocess
import threading
import time
import uuid


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
WEBHOOK_SUITE = runpy.run_path(str(Path(__file__).with_name("test-webhook-notifications.py")))
HOST = SUITE["HOST"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]
mock_feishu = WEBHOOK_SUITE["mock_feishu"]
http_request = WEBHOOK_SUITE["http_request"]
wait_for_server = WEBHOOK_SUITE["wait_for_server"]
check_version_flag = WEBHOOK_SUITE["check_version_flag"]
verify_feishu_signature = WEBHOOK_SUITE["verify_feishu_signature"]
extract_card_markdown = WEBHOOK_SUITE["extract_card_markdown"]
assert_relative_code_location = WEBHOOK_SUITE["assert_relative_code_location"]

PROMPT_CANARY = "SUMMARY_PROMPT_DO_NOT_LEAK_9f1a"
REPLY_CANARY = "SUMMARY_REPLY_DO_NOT_LEAK_4c7b"
PASSWORD_CANARY = "SummarySecretPass!98765"
API_KEY_CANARY = "sk-summary-secret-key-do-not-leak"
QUERY_CANARY = "SUMMARY_QUERY_SECRET_8821"

UTC_WINDOW_RE = re.compile(
    r"\*\*统计窗口 \(UTC\)\*\*: \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z ~ \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z"
)
OVERVIEW_RE = re.compile(
    r"\*\*总览\*\*: Critical (\d+) 次、Warning (\d+) 次"
    r"（实际推送 (\d+) 条、冷却折叠 (\d+) 次、队列满丢弃 (\d+) 次、Webhook 投递失败 (\d+) 次）"
)
TOP_LINE_RE = re.compile(
    r"^(\d+)\.\s+\[(CRITICAL|WARNING)\]\s+([a-z0-9_]+)\s+×(\d+)\s+\|\s+"
    r"`(backend/[A-Za-z0-9_./-]+:[1-9][0-9]*)`\s*\(`([A-Za-z_][A-Za-z0-9_:()]+)`\)"
    r"(?:\s+\|\s+`([^`]+)`)?$"
)


class MockModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b""
        payload = json.loads(raw.decode("utf-8"))
        model = payload.get("model", "")
        stream = bool(payload.get("stream", False))
        messages = payload.get("messages", [])
        prompt = messages[-1].get("content", "") if messages else ""

        if "fail-502" in prompt:
            body = json.dumps({"error": {"message": f"upstream error for {model}"}}).encode("utf-8")
            self.send_response(502)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if stream:
            chunk = json.dumps({
                "id": "chatcmpl-summary",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {"content": REPLY_CANARY}, "finish_reason": None}],
            })
            done_chunk = json.dumps({
                "id": "chatcmpl-summary",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
            })
            wire = f"data: {chunk}\n\ndata: {done_chunk}\n\ndata: [DONE]\n\n".encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(wire)))
            self.end_headers()
            self.wfile.write(wire)
            return

        body = json.dumps({
            "id": "chatcmpl-summary",
            "object": "chat.completion",
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": REPLY_CANARY},
                "finish_reason": "stop",
            }],
            "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
        }).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


@contextmanager
def mock_model_server():
    httpd = ThreadingHTTPServer((HOST, 0), MockModelHandler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    try:
        yield httpd.server_address[1]
    finally:
        httpd.shutdown()
        thread.join(timeout=5)
        httpd.server_close()


class ChatClient:
    def __init__(self, port):
        self.port = port
        self.cookie = ""

    def api(self, path, expected_status, body=None, timeout=10):
        headers = {}
        raw_body = None
        if body is not None:
            headers["Content-Type"] = "application/json"
            headers["X-Chat-Request"] = "1"
            raw_body = json.dumps(body).encode("utf-8")
        if self.cookie:
            headers["Cookie"] = self.cookie
        conn = http.client.HTTPConnection(HOST, self.port, timeout=timeout)
        try:
            conn.request("POST" if body is not None else "GET", path, body=raw_body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            set_cookies = resp.headers.get_all("Set-Cookie") or []
            if set_cookies:
                pairs = [c.split(";", 1)[0].strip() for c in set_cookies if "=" in c]
                if pairs:
                    self.cookie = "; ".join(pairs)
            require(
                resp.status == expected_status,
                f"{path}: expected HTTP {expected_status}, got {resp.status}: {data!r}",
            )
            return json.loads(data.decode("utf-8")) if data else {}, resp.status
        finally:
            conn.close()

    def register_and_login(self):
        username = f"sumuser_{uuid.uuid4().hex[:10]}"
        self.api("/api/auth/register", 201, {"username": username, "password": PASSWORD_CANARY})
        require(bool(self.cookie), "registration did not issue session cookie")
        return username

    def create_conversation(self, title):
        res, _ = self.api("/api/conversations", 201, {"title": title})
        return res["conversation"]["id"]

    @contextmanager
    def stream_chat(self, payload, timeout=10):
        body = json.dumps(payload).encode("utf-8")
        raw = (
            f"POST /api/chat HTTP/1.1\r\nHost: {HOST}:{self.port}\r\n"
            f"Cookie: {self.cookie}\r\nX-Chat-Request: 1\r\nContent-Type: application/json\r\n"
            f"Content-Length: {len(body)}\r\n\r\n"
        ).encode("utf-8") + body
        with socket.create_connection((HOST, self.port), timeout=timeout) as peer:
            peer.settimeout(timeout)
            started = time.monotonic()
            peer.sendall(raw)
            with peer.makefile("rb") as wire:
                status = wire.readline(8193)
                headers = http.client.parse_headers(wire)
                require(
                    status.startswith(b"HTTP/1.1 200 ")
                    and headers.get("Content-Type", "").startswith("text/event-stream"),
                    f"expected SSE 200 response, got {status!r} {headers!r}",
                )
                yield peer, wire, started


def build_config(database_ports, model_port, notifications, *, model_names=("m01",), enable_test_routes=True,
                 worker_threads=2, business_threads=4):
    cfg = SUITE["server_config"](*database_ports, pool_size=4)
    cfg["server"]["io_threads"] = 1
    cfg["server"]["worker_threads"] = worker_threads
    cfg["server"]["business_threads"] = business_threads
    cfg["server"]["business_queue_size"] = 64
    cfg["server"]["model_queue_size"] = 16
    cfg["server"]["enable_test_routes"] = enable_test_routes
    cfg["auth"]["secure_cookie"] = False
    cfg["models"] = [
        {
            "provider": "mock",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "model": name,
            "api_key": API_KEY_CANARY,
            "timeout_ms": 5000,
            "connect_timeout_ms": 2000,
        }
        for name in model_names
    ]
    cfg["notifications"] = notifications
    return cfg


def parse_summary_card(payload):
    md = extract_card_markdown(payload)
    header = payload["card"]["header"]
    title = header.get("title", {}).get("content", "")
    require("[SUMMARY]" in title, f"unexpected summary title: {title!r}")
    require(UTC_WINDOW_RE.search(md) is not None, f"missing UTC window in summary:\n{md}")

    m = OVERVIEW_RE.search(md)
    require(m is not None, f"missing overview metrics line in summary:\n{md}")
    metrics = {
        "critical": int(m.group(1)),
        "warning": int(m.group(2)),
        "sent": int(m.group(3)),
        "suppressed": int(m.group(4)),
        "dropped": int(m.group(5)),
        "delivery_failed": int(m.group(6)),
    }

    top_entries = []
    for line in md.splitlines():
        tm = TOP_LINE_RE.match(line.strip())
        if tm:
            top_entries.append({
                "rank": int(tm.group(1)),
                "severity": tm.group(2),
                "event_code": tm.group(3),
                "count": int(tm.group(4)),
                "file_line": tm.group(5),
                "function": tm.group(6),
                "extra": tm.group(7) or "",
            })

    overflow_match = re.search(r"其余 (\d+) 项合计 (\d+) 次。", md)
    overflow = (int(overflow_match.group(1)), int(overflow_match.group(2))) if overflow_match else None

    return {
        "template": header.get("template", ""),
        "title": title,
        "markdown": md,
        "metrics": metrics,
        "top_entries": top_entries,
        "overflow": overflow,
    }


def assert_privacy(requests, extra_secrets=()):
    forbidden = [PROMPT_CANARY, REPLY_CANARY, PASSWORD_CANARY, API_KEY_CANARY, QUERY_CANARY, *extra_secrets]
    for req in requests:
        raw = json.dumps(req["payload"], ensure_ascii=False)
        for token in forbidden:
            if token:
                require(token not in raw, f"sensitive value {token!r} leaked into notification:\n{raw}")


def check_summary_only_top10_and_overflow(binary, database_ports, model_port, feishu, version_text):
    feishu.clear()
    secret = "summary-only-signing-secret"
    model_names = [f"m{i:02d}" for i in range(1, 13)]  # 12 distinct models -> +1 critical = 13 fingerprints
    cfg = build_config(
        database_ports,
        model_port,
        {
            "instance": "summary-only-instance",
            "timeout_ms": 3000,
            "queue_size": 128,
            "critical_cooldown_seconds": 60,
            "warning_cooldown_seconds": 60,
            "summary_interval_seconds": 3,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": "", "secret": ""},
                "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/summary-only"), "secret": secret},
            },
        },
        model_names=model_names,
        worker_threads=4,
    )

    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        client = ChatClient(port)
        client.register_and_login()
        conv = client.create_conversation("summary-only")

        # Trigger 13 distinct fingerprints inside a single 3s window:
        # - mock/m01: 4 warnings
        # - mock/m02: 3 warnings
        # - GET /api/test/error: 2 criticals
        # - mock/m03..mock/m12: 1 warning each (10 distinct keys)
        # Total: 2 critical, 17 warning -> Top 10 + 3 overflow items (3 events).
        for _ in range(4):
            client.api("/api/chat", 502, {
                "conversation_id": conv,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": "m01",
                "stream": False,
                "content": f"fail-502:{PROMPT_CANARY}",
            })
        for _ in range(3):
            client.api("/api/chat", 502, {
                "conversation_id": conv,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": "m02",
                "stream": False,
                "content": f"fail-502:{PROMPT_CANARY}",
            })
        for _ in range(2):
            st, _, _ = http_request(port, "GET", f"/api/test/error?token={QUERY_CANARY}")
            require(st == 500, f"expected 500, got {st}")
        for name in model_names[2:]:
            client.api("/api/chat", 502, {
                "conversation_id": conv,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": name,
                "stream": False,
                "content": f"fail-502:{PROMPT_CANARY}",
            })

        wait_for("summary-only periodic card", 8, lambda: len(feishu.requests("/hook/summary-only")) >= 1)
        all_reqs = feishu.requests()
        sum_reqs = feishu.requests("/hook/summary-only")
        require(len(all_reqs) == len(sum_reqs), f"summary-only mode sent unexpected real-time alerts: {all_reqs!r}")

        req = sum_reqs[0]
        verify_feishu_signature(req["payload"], secret)
        parsed = parse_summary_card(req["payload"])
        require(parsed["template"] == "red", f"expected red header when critical > 0, got {parsed['template']!r}")
        require(version_text in parsed["markdown"], f"missing version {version_text!r}:\n{parsed['markdown']}")
        require("summary-only-instance" in parsed["markdown"], f"missing instance:\n{parsed['markdown']}")

        m = parsed["metrics"]
        require(
            (m["critical"], m["warning"], m["sent"], m["suppressed"], m["dropped"], m["delivery_failed"])
            == (2, 17, 0, 0, 0, 0),
            f"unexpected summary-only metrics: {m!r}\n{parsed['markdown']}",
        )

        top = parsed["top_entries"]
        require(len(top) == 10, f"expected exactly 10 top entries, got {len(top)}:\n{parsed['markdown']}")
        require([e["rank"] for e in top] == list(range(1, 11)), f"unexpected ranks: {top!r}")
        counts = [e["count"] for e in top]
        require(counts == sorted(counts, reverse=True), f"top entries not sorted descending: {top!r}")

        require(
            top[0]["severity"] == "WARNING"
            and top[0]["event_code"] == "upstream_model_failed"
            and top[0]["count"] == 4
            and top[0]["extra"] == "mock/m01",
            f"unexpected #1 entry: {top[0]!r}",
        )
        require(
            top[1]["severity"] == "WARNING"
            and top[1]["event_code"] == "upstream_model_failed"
            and top[1]["count"] == 3
            and top[1]["extra"] == "mock/m02",
            f"unexpected #2 entry: {top[1]!r}",
        )
        require(
            top[2]["severity"] == "CRITICAL"
            and top[2]["event_code"] == "unhandled_internal_error"
            and top[2]["count"] == 2
            and top[2]["extra"] == "GET /api/test/error",
            f"unexpected #3 entry: {top[2]!r}",
        )
        require(all(e["count"] == 1 for e in top[3:]), f"expected remaining top entries count=1: {top[3:]!r}")
        require(parsed["overflow"] == (3, 3), f"expected overflow (3, 3), got {parsed['overflow']!r}:\n{parsed['markdown']}")
        assert_privacy(all_reqs, extra_secrets=(secret,))


def check_empty_window_and_header_colors(binary, database_ports, model_port, feishu, version_text):
    # 1. summary_send_when_empty = False: silent across >1.5x interval, then orange on warning-only, then silent again.
    feishu.clear()
    secret_off = "summary-empty-off-secret"
    cfg_off = build_config(
        database_ports,
        model_port,
        {
            "instance": "summary-empty-off",
            "timeout_ms": 3000,
            "summary_interval_seconds": 1,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": "", "secret": ""},
                "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/sum-off"), "secret": secret_off},
            },
        },
        model_names=("m01",),
    )

    with SUITE["server_process"](binary, cfg_off) as (port, process, _):
        wait_for_server(port, process)
        time.sleep(1.7)
        require(
            len(feishu.requests("/hook/sum-off")) == 0,
            f"summary_send_when_empty=false must stay silent on empty window: {feishu.requests('/hook/sum-off')!r}",
        )

        # Trigger a single warning -> next summary card must be orange.
        client = ChatClient(port)
        client.register_and_login()
        conv = client.create_conversation("warn-only")
        client.api("/api/chat", 502, {
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "mock",
            "model": "m01",
            "stream": False,
            "content": f"fail-502:{PROMPT_CANARY}",
        })
        wait_for("orange warning-only summary", 5, lambda: len(feishu.requests("/hook/sum-off")) >= 1)
        req = feishu.requests("/hook/sum-off")[0]
        verify_feishu_signature(req["payload"], secret_off)
        parsed = parse_summary_card(req["payload"])
        require(parsed["template"] == "orange", f"expected orange header for warning-only summary, got {parsed['template']!r}")
        require(
            (parsed["metrics"]["critical"], parsed["metrics"]["warning"], parsed["metrics"]["sent"]) == (0, 1, 0),
            f"unexpected warning-only metrics: {parsed['metrics']!r}",
        )

        # Next empty window must again stay silent.
        count_before = len(feishu.requests("/hook/sum-off"))
        time.sleep(1.6)
        require(
            len(feishu.requests("/hook/sum-off")) == count_before,
            f"subsequent empty window should not send summary: {feishu.requests('/hook/sum-off')!r}",
        )

    # 2. summary_send_when_empty = True: green inspection card with valid signature on 0-event window.
    feishu.clear()
    secret_on = "summary-empty-on-secret"
    cfg_on = build_config(
        database_ports,
        model_port,
        {
            "instance": "summary-empty-on",
            "timeout_ms": 3000,
            "summary_interval_seconds": 1,
            "summary_send_when_empty": True,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": "", "secret": ""},
                "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/sum-on"), "secret": secret_on},
            },
        },
        model_names=("m01",),
    )

    with SUITE["server_process"](binary, cfg_on) as (port, process, _):
        wait_for_server(port, process)
        wait_for("green empty inspection summary", 5, lambda: len(feishu.requests("/hook/sum-on")) >= 1)
        req = feishu.requests("/hook/sum-on")[0]
        verify_feishu_signature(req["payload"], secret_on)
        parsed = parse_summary_card(req["payload"])
        require(parsed["template"] == "green", f"expected green header on empty window, got {parsed['template']!r}")
        require(version_text in parsed["markdown"], f"missing version {version_text!r}:\n{parsed['markdown']}")
        require("summary-empty-on" in parsed["markdown"], f"missing instance:\n{parsed['markdown']}")
        require("本周期内未发生影响用户体验的服务异常。" in parsed["markdown"], f"missing empty-window notice:\n{parsed['markdown']}")
        require(
            parsed["metrics"] == {
                "critical": 0, "warning": 0, "sent": 0, "suppressed": 0, "dropped": 0, "delivery_failed": 0
            },
            f"expected all-zero metrics on empty window: {parsed['metrics']!r}",
        )
        assert_privacy(feishu.requests(), extra_secrets=(secret_on,))


def check_summary_self_metrics_and_queue_drops(binary, database_ports, model_port, feishu):
    # Part A: sent, suppressed, delivery_failed (HTTP 500 + Feishu code 19021).
    feishu.clear()
    secret_sum = "self-metrics-summary-secret"
    feishu.set_behavior("/hook/m-crit", status=200, body={"code": 0, "msg": "ok"})
    feishu.set_behavior("/hook/m-warn", status=500, body={"error": "simulated 500"})
    feishu.set_behavior("/hook/m-sum", status=200, body={"code": 0, "msg": "ok"})

    cfg_metrics = build_config(
        database_ports,
        model_port,
        {
            "instance": "summary-metrics-instance",
            "timeout_ms": 3000,
            "queue_size": 64,
            "critical_cooldown_seconds": 60,
            "warning_cooldown_seconds": 60,
            "summary_interval_seconds": 3,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/m-crit"), "secret": ""},
                "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/m-warn"), "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/m-sum"), "secret": secret_sum},
            },
        },
        model_names=("m01", "m02"),
    )

    with SUITE["server_process"](binary, cfg_metrics) as (port, process, _):
        wait_for_server(port, process)
        client = ChatClient(port)
        client.register_and_login()
        conv = client.create_conversation("self-metrics")

        # 4x Critical -> 1 sent, 3 suppressed
        for _ in range(4):
            st, _, _ = http_request(port, "GET", "/api/test/error")
            require(st == 500, f"expected 500, got {st}")

        # 2x Warning on m01 -> 1 HTTP 500 delivery failure + 1 suppressed
        for _ in range(2):
            client.api("/api/chat", 502, {
                "conversation_id": conv,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": "m01",
                "stream": False,
                "content": f"fail-502:{PROMPT_CANARY}",
            })
        wait_for("first warning failure delivery", 5, lambda: len(feishu.requests("/hook/m-warn")) >= 1)

        # Switch warning hook to HTTP 200 with Feishu API error code 19021 -> 1 more delivery failure
        feishu.set_behavior("/hook/m-warn", status=200, body={"code": 19021, "msg": "sign match fail"})
        client.api("/api/chat", 502, {
            "conversation_id": conv,
            "request_id": uuid.uuid4().hex,
            "provider": "mock",
            "model": "m02",
            "stream": False,
            "content": f"fail-502:{PROMPT_CANARY}",
        })

        wait_for("self-metrics summary card", 8, lambda: len(feishu.requests("/hook/m-sum")) >= 1)
        req = feishu.requests("/hook/m-sum")[0]
        verify_feishu_signature(req["payload"], secret_sum)
        parsed = parse_summary_card(req["payload"])
        require(
            parsed["metrics"] == {
                "critical": 4,
                "warning": 3,
                "sent": 1,
                "suppressed": 4,
                "dropped": 0,
                "delivery_failed": 2,
            },
            f"unexpected self-metrics summary: {parsed['metrics']!r}\n{parsed['markdown']}",
        )

    # Part B: dropped count with small queue_size=16 + slow webhook + burst.
    feishu.clear()
    secret_drop = "drop-summary-secret"
    feishu.set_behavior("/hook/drop-crit", status=200, body={"code": 0, "msg": "ok"}, delay=0.35)
    feishu.set_behavior("/hook/drop-sum", status=200, body={"code": 0, "msg": "ok"})

    cfg_drop = build_config(
        database_ports,
        model_port,
        {
            "instance": "summary-drop-instance",
            "timeout_ms": 3000,
            "queue_size": 16,
            "critical_cooldown_seconds": 0,
            "warning_cooldown_seconds": 0,
            "summary_interval_seconds": 2,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/drop-crit"), "secret": ""},
                "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/drop-sum"), "secret": secret_drop},
            },
        },
        model_names=("m01",),
        business_threads=8,
    )

    with SUITE["server_process"](binary, cfg_drop) as (port, process, _):
        wait_for_server(port, process)

        def fire_500(_):
            st, _, _ = http_request(port, "GET", "/api/test/error", timeout=5)
            return st

        with ThreadPoolExecutor(max_workers=16) as pool:
            statuses = list(pool.map(fire_500, range(32)))
        require(all(s == 500 for s in statuses), f"expected all 32 requests to return 500, got {statuses!r}")

        def got_dropped_summary():
            for req in feishu.requests("/hook/drop-sum"):
                parsed = parse_summary_card(req["payload"])
                if parsed["metrics"]["dropped"] > 0:
                    return req, parsed
            return None

        req, parsed = wait_for("summary card reporting dropped events", 8, got_dropped_summary)
        verify_feishu_signature(req["payload"], secret_drop)
        require(
            parsed["metrics"]["dropped"] >= 10,
            f"expected >= 10 dropped notifications for burst=32 & queue_size=16, got {parsed['metrics']!r}\n{parsed['markdown']}",
        )
        require(
            parsed["metrics"]["critical"] >= 1,
            f"expected processed critical events alongside drops: {parsed['metrics']!r}",
        )
        assert_privacy(feishu.requests(), extra_secrets=(secret_drop,))


def check_hung_webhook_non_blocking_and_fast_sigterm(binary, database_ports, model_port, feishu):
    feishu.clear()
    feishu.set_behavior("/hook/hang", status=200, body={"code": 0, "msg": "ok"}, delay=10.0)

    cfg = build_config(
        database_ports,
        model_port,
        {
            "instance": "hung-webhook-instance",
            "timeout_ms": 5000,
            "queue_size": 64,
            "critical_cooldown_seconds": 0,
            "warning_cooldown_seconds": 0,
            "summary_interval_seconds": 60,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/hang"), "secret": ""},
                "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/hang"), "secret": ""},
                "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/hang"), "secret": ""},
            },
        },
        model_names=("m01",),
        worker_threads=4,
        business_threads=4,
    )

    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        client = ChatClient(port)
        username = client.register_and_login()
        conv_json_1 = client.create_conversation("nonblock-json-1")
        conv_json_2 = client.create_conversation("nonblock-json-2")
        conv_sse = client.create_conversation("nonblock-sse")

        # Put the notification worker into a 10s hung webhook call (timeout_ms=5000).
        for _ in range(3):
            t0 = time.monotonic()
            st, _, _ = http_request(port, "GET", "/api/test/error", timeout=5)
            elapsed = time.monotonic() - t0
            require(st == 500, f"expected 500, got {st}")
            require(elapsed < 1.5, f"hung webhook blocked /api/test/error response: {elapsed:.2f}s")
        time.sleep(0.25)

        def call_auth_me():
            t0 = time.monotonic()
            data, _ = client.api("/api/auth/me", 200, timeout=5)
            dt = time.monotonic() - t0
            require(data["user"]["username"] == username, f"unexpected /api/auth/me payload: {data!r}")
            return "auth_me", dt

        def call_chat_json(conv_id):
            t0 = time.monotonic()
            data, _ = client.api("/api/chat", 200, {
                "conversation_id": conv_id,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": "m01",
                "stream": False,
                "content": f"hello:{PROMPT_CANARY}",
            }, timeout=5)
            dt = time.monotonic() - t0
            require(data.get("reply") == REPLY_CANARY, f"unexpected JSON chat reply: {data!r}")
            return "chat_json", dt

        def call_chat_sse():
            t0 = time.monotonic()
            with client.stream_chat({
                "conversation_id": conv_sse,
                "request_id": uuid.uuid4().hex,
                "provider": "mock",
                "model": "m01",
                "stream": True,
                "content": f"hello-sse:{PROMPT_CANARY}",
            }, timeout=5) as (_, wire, started):
                events = [(f["event"], json.loads(f["data"])) for _, f in SUITE["frames"](wire, started) if "event" in f]
            dt = time.monotonic() - t0
            names = [e for e, _ in events]
            require(names == ["meta", "delta", "done"], f"unexpected SSE events: {events!r}")
            require(events[1][1]["text"] == REPLY_CANARY, f"unexpected SSE delta: {events!r}")
            return "chat_sse", dt

        # Run concurrent /api/auth/me and /api/chat while webhook is actively hung.
        with ThreadPoolExecutor(max_workers=6) as pool:
            futures = [
                pool.submit(call_auth_me),
                pool.submit(call_auth_me),
                pool.submit(call_auth_me),
                pool.submit(call_chat_json, conv_json_1),
                pool.submit(call_chat_json, conv_json_2),
                pool.submit(call_chat_sse),
            ]
            timings = [f.result() for f in futures]

        for label, dt in timings:
            require(dt < 1.5, f"{label} latency exceeded 1.5s while webhook hung: {dt:.2f}s")

        # Ensure an in-flight hung webhook is active right before SIGTERM.
        st, _, _ = http_request(port, "GET", "/api/test/error", timeout=5)
        require(st == 500, f"expected 500, got {st}")
        time.sleep(0.2)

        t_stop = time.monotonic()
        process.terminate()
        exit_code = process.wait(timeout=4)
        stop_elapsed = time.monotonic() - t_stop
        require(exit_code == 0, f"expected clean exit code 0 on SIGTERM, got {exit_code}")
        require(stop_elapsed < 2.0, f"SIGTERM shutdown took too long with hung webhook: {stop_elapsed:.2f}s")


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
        database_ports = SUITE["start_databases"](stack)
        model_port = stack.enter_context(mock_model_server())
        feishu = stack.enter_context(mock_feishu())
        for backend, binary in servers.items():
            version_text = check_version_flag(binary)
            check_summary_only_top10_and_overflow(binary, database_ports, model_port, feishu, version_text)
            print(f"PASS {backend}/summary-only mode + Top-10 ordering + overflow", flush=True)
            check_empty_window_and_header_colors(binary, database_ports, model_port, feishu, version_text)
            print(f"PASS {backend}/summary_send_when_empty toggle + orange/green headers", flush=True)
            check_summary_self_metrics_and_queue_drops(binary, database_ports, model_port, feishu)
            print(f"PASS {backend}/summary self-metrics (sent/suppressed/delivery_failed/dropped)", flush=True)
            check_hung_webhook_non_blocking_and_fast_sigterm(binary, database_ports, model_port, feishu)
            print(f"PASS {backend}/hung webhook non-blocking + fast SIGTERM", flush=True)


if __name__ == "__main__":
    main()
