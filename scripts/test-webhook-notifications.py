#!/usr/bin/env python3
"""End-to-end regression tests for build version tags and Feishu webhook notifications."""

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
import hashlib
import hmac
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


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
HOST = SUITE["HOST"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]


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


def base_config(database_ports):
    config = SUITE["server_config"](*database_ports, pool_size=2)
    config["server"]["io_threads"] = 1
    config["server"]["worker_threads"] = 1
    config["server"]["business_threads"] = 2
    config["server"]["business_queue_size"] = 16
    config["auth"]["secure_cookie"] = False
    return config


def check_version_flag(binary):
    output = subprocess.check_output([binary, "--version"], text=True, timeout=5).strip()
    require(bool(output), "--version output must be non-empty")
    require("\n" not in output, f"--version must be single-line, got {output!r}")
    return output


def check_config_validation(binary, database_ports):
    invalid_cases = [
        ("unknown top-level notification field", {"unknown_field": 1}, "notifications.unknown_field"),
        ("unknown channel name", {"channels": {"info": {"webhook_url": ""}}}, "notifications.channels.info"),
        ("unsupported channel type", {"channels": {"critical": {"type": "slack"}}}, "type must be feishu"),
        ("invalid webhook scheme", {"channels": {"critical": {"webhook_url": "ftp://127.0.0.1/hook"}}}, "http and https"),
        ("malformed webhook url", {"channels": {"warning": {"webhook_url": "not-a-url"}}}, "valid HTTP(S) URL"),
        ("webhook url with credentials", {"channels": {"summary": {"webhook_url": "https://user:pass@127.0.0.1/hook"}}}, "credentials"),
        ("webhook url with fragment", {"channels": {"critical": {"webhook_url": "https://127.0.0.1/hook#frag"}}}, "fragment"),
        ("timeout_ms too small", {"timeout_ms": 100}, "notifications.timeout_ms"),
        ("queue_size too small", {"queue_size": 4}, "notifications.queue_size"),
        ("summary_interval_seconds zero", {"summary_interval_seconds": 0}, "notifications.summary_interval_seconds"),
        ("summary_send_when_empty wrong type", {"summary_send_when_empty": "true"}, "notifications.summary_send_when_empty"),
    ]
    for label, notif_cfg, expected_err in invalid_cases:
        cfg = base_config(database_ports)
        cfg["notifications"] = notif_cfg
        with SUITE["server_process"](binary, cfg) as (_, process, log):
            code = process.wait(timeout=5)
            log.seek(0)
            output = log.read()
            require(code == 1, f"{label}: expected exit code 1, got {code}: {output}")
            require(expected_err in output, f"{label}: expected {expected_err!r} in output, got:\n{output}")


def check_disabled_by_default(binary, database_ports, feishu):
    for label, mode in (("omitted", "omit"), ("all-empty", "empty")):
        feishu.clear()
        cfg = base_config(database_ports)
        if mode == "omit":
            cfg.pop("notifications", None)
        else:
            cfg["notifications"] = {
                "instance": "",
                "summary_interval_seconds": 1,
                "summary_send_when_empty": True,
                "channels": {
                    "critical": {"type": "feishu", "webhook_url": "", "secret": "unused-secret"},
                    "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
                    "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
                },
            }
        with SUITE["server_process"](binary, cfg) as (port, process, _):
            wait_for_server(port, process)
            status, _, _ = http_request(port, "GET", "/api/test/error")
            require(status == 404, f"{label}: /api/test/error must be 404 when enable_test_routes is false, got {status}")
            time.sleep(0.3)
        require(len(feishu.requests()) == 0, f"{label}: expected zero webhook requests, got {feishu.requests()!r}")


def check_startup_failed_and_sanitization(binary, database_ports, feishu, version_text):
    feishu.clear()
    secret = "super-secret-feishu-signing-key"
    hook_url = feishu.url("/hook/startup-critical")
    cfg = base_config(database_ports)
    cfg["mysql"]["port"] = pick_unused_port()
    cfg["mysql"]["connect_timeout_seconds"] = 1
    cfg["notifications"] = {
        "instance": "test-instance-startup",
        "timeout_ms": 3000,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": hook_url, "secret": secret},
            "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/unused-warning"), "secret": ""},
            "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
        },
    }
    with SUITE["server_process"](binary, cfg) as (_, process, log):
        code = process.wait(timeout=15)
        log.seek(0)
        stderr_output = log.read()
    require(code == 1, f"startup failure expected exit code 1, got {code}:\n{stderr_output}")

    crit_reqs = feishu.requests("/hook/startup-critical")
    require(len(crit_reqs) == 1, f"expected 1 startup_failed critical notification, got {len(crit_reqs)}: {crit_reqs!r}")
    require(len(feishu.requests("/hook/unused-warning")) == 0, "startup_failed must not post to warning channel")

    payload = crit_reqs[0]["payload"]
    verify_feishu_signature(payload, secret)
    header = payload["card"]["header"]
    require(header.get("template") == "red", f"expected red header for critical, got {header!r}")
    title_text = header.get("title", {}).get("content", "")
    require("[CRITICAL]" in title_text and "startup_failed" in title_text, f"unexpected title: {title_text!r}")

    md = extract_card_markdown(payload)
    require(version_text in md, f"card missing build version {version_text!r}:\n{md}")
    require("test-instance-startup" in md, f"card missing instance name:\n{md}")
    require("core / startup_failed" in md, f"card missing component/event:\n{md}")
    loc_file, _ = assert_relative_code_location(md)
    require(
        loc_file.startswith("backend/db/src/MySql.cc:") or loc_file.startswith("backend/db/src/Redis.cc:"),
        f"expected originating DB source location in startup_failed card, got {loc_file}:\n{md}",
    )
    require("db_code=" in md, f"expected db_code metadata in startup_failed card:\n{md}")
    raw_card = json.dumps(payload, ensure_ascii=False)
    require(SUITE["DB_PASSWORD"] not in raw_card, "DB password leaked into startup_failed card")
    require(secret not in raw_card, "webhook secret leaked into startup_failed card")
    require(hook_url not in raw_card, "webhook URL leaked into startup_failed card")

    # Verify delivery failure logs are sanitized and never leak webhook_url or secret.
    feishu.clear()
    bad_hook_path = "/hook/secret-token-path-do-not-log"
    bad_hook_url = feishu.url(bad_hook_path)
    feishu.set_behavior(bad_hook_path, status=200, body={"code": 19021, "msg": "sign match fail"})
    cfg["notifications"]["channels"]["critical"] = {
        "type": "feishu",
        "webhook_url": bad_hook_url,
        "secret": secret,
    }
    with SUITE["server_process"](binary, cfg) as (_, process, log):
        code = process.wait(timeout=15)
        log.seek(0)
        stderr_output = log.read()
    require(code == 1, f"expected exit code 1, got {code}")
    require(len(feishu.requests(bad_hook_path)) == 1, "expected 1 delivery attempt to failing hook")
    require(bad_hook_path not in stderr_output, f"webhook URL path leaked to stderr:\n{stderr_output}")
    require(secret not in stderr_output, f"webhook secret leaked to stderr:\n{stderr_output}")
    require("19021" in stderr_output or "delivery failed" in stderr_output, f"expected sanitized failure log in stderr:\n{stderr_output}")


def trigger_503_busy(port):
    """Saturate business_threads=1 / business_queue_size=1 with scrypt register requests."""
    headers = {"Content-Type": "application/json", "X-Chat-Request": "1"}

    def one(idx):
        body = json.dumps({
            "username": f"busyuser_{idx}_{int(time.time() * 1000)}",
            "password": "NeverLeakThisPassword123!",
        }).encode("utf-8")
        try:
            status, _, raw = http_request(port, "POST", "/api/auth/register", body=body, headers=headers, timeout=15)
            return status, raw.decode("utf-8", errors="replace")
        except OSError as exc:
            return 0, str(exc)

    with ThreadPoolExecutor(max_workers=12) as pool:
        results = list(pool.map(one, range(12)))
    busy_hits = [r for r in results if r[0] == 503 and '"busy"' in r[1]]
    require(len(busy_hits) >= 1, f"expected at least one 503 busy response, got {results!r}")
    return len(busy_hits)


def check_live_routing_cooldown_and_summary(binary, database_ports, feishu, version_text):
    feishu.clear()
    sec_crit = "secret-critical-channel"
    sec_warn = "secret-warning-channel"
    sec_sum = "secret-summary-channel"
    cfg = base_config(database_ports)
    cfg["server"]["enable_test_routes"] = True
    cfg["server"]["business_threads"] = 1
    cfg["server"]["business_queue_size"] = 1
    cfg["notifications"] = {
        "instance": "test-instance-live",
        "timeout_ms": 3000,
        "queue_size": 64,
        "critical_cooldown_seconds": 1,
        "warning_cooldown_seconds": 60,
        "summary_interval_seconds": 2,
        "summary_send_when_empty": False,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/critical"), "secret": sec_crit},
            "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/warning"), "secret": sec_warn},
            "summary": {"type": "feishu", "webhook_url": feishu.url("/hook/summary"), "secret": sec_sum},
        },
    }

    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)

        # 1. Trigger unhandled 500 with query string secret and test cooldown suppression.
        status, _, raw = http_request(port, "GET", "/api/test/error?token=SECRET_QUERY_TOKEN")
        require(status == 500 and b'"internal"' in raw, f"expected 500 internal, got {status} {raw!r}")
        wait_for("first critical notification", 5, lambda: len(feishu.requests("/hook/critical")) >= 1)

        # Rapidly fire 3 more identical 500s inside the 1-second cooldown window.
        for _ in range(3):
            st, _, _ = http_request(port, "GET", "/api/test/error?token=SECRET_QUERY_TOKEN")
            require(st == 500, f"expected 500, got {st}")
        time.sleep(0.25)
        require(len(feishu.requests("/hook/critical")) == 1,
                f"cooldown should suppress duplicates, got {len(feishu.requests('/hook/critical'))}")

        # Wait past the 1s cooldown window and fire once more to verify suppressed count = 3.
        time.sleep(1.0)
        st, _, _ = http_request(port, "GET", "/api/test/error?token=SECRET_QUERY_TOKEN")
        require(st == 500, f"expected 500 after cooldown, got {st}")
        wait_for("second critical notification after cooldown", 5, lambda: len(feishu.requests("/hook/critical")) >= 2)

        crit_reqs = feishu.requests("/hook/critical")
        require(len(crit_reqs) == 2, f"expected 2 critical notifications, got {len(crit_reqs)}")
        for req in crit_reqs:
            verify_feishu_signature(req["payload"], sec_crit)
            require(req["payload"]["card"]["header"]["template"] == "red", "critical card must use red header")
            raw_json = json.dumps(req["payload"], ensure_ascii=False)
            require("SECRET_QUERY_TOKEN" not in raw_json, "query string leaked into notification payload")
            require(sec_crit not in raw_json, "critical secret leaked into notification payload")

        md1 = extract_card_markdown(crit_reqs[0]["payload"])
        require(version_text in md1, f"critical card missing version {version_text!r}:\n{md1}")
        require("test-instance-live" in md1, f"critical card missing instance:\n{md1}")
        require("http / unhandled_internal_error" in md1, f"critical card missing event:\n{md1}")
        require("route=GET /api/test/error" in md1, f"critical card missing sanitized route:\n{md1}")
        require("http_status=500" in md1, f"critical card missing http_status=500:\n{md1}")
        assert_relative_code_location(md1)

        md2 = extract_card_markdown(crit_reqs[1]["payload"])
        require("已折叠 3 次" in md2, f"expected suppressed count 3 in post-cooldown card:\n{md2}")

        # 2. Trigger real 503 busy (worker_queue_full) on warning channel.
        trigger_503_busy(port)
        wait_for("warning worker_queue_full notification", 5, lambda: len(feishu.requests("/hook/warning")) >= 1)
        warn_reqs = feishu.requests("/hook/warning")
        require(len(warn_reqs) == 1, f"expected 1 warning notification (deduplicated), got {len(warn_reqs)}")
        verify_feishu_signature(warn_reqs[0]["payload"], sec_warn)
        warn_header = warn_reqs[0]["payload"]["card"]["header"]
        require(warn_header["template"] == "orange", f"warning card must use orange header: {warn_header!r}")
        require("[WARNING]" in warn_header["title"]["content"] and "worker_queue_full" in warn_header["title"]["content"],
                f"unexpected warning title: {warn_header!r}")
        warn_md = extract_card_markdown(warn_reqs[0]["payload"])
        require(version_text in warn_md, f"warning card missing version:\n{warn_md}")
        require("http / worker_queue_full" in warn_md, f"warning card missing event:\n{warn_md}")
        require("route=POST /api/auth/register" in warn_md, f"warning card missing route:\n{warn_md}")
        require("http_status=503" in warn_md, f"warning card missing http_status=503:\n{warn_md}")
        loc_file, _ = assert_relative_code_location(warn_md)
        require("backend/core/src/Api.cc:" in loc_file, f"expected Api.cc location, got {loc_file}")
        require("NeverLeakThisPassword123!" not in json.dumps(warn_reqs[0]["payload"], ensure_ascii=False),
                "user password leaked into warning card")

        # 3. Verify summary channel receives periodic summary with both events.
        def summary_has_both():
            for req in feishu.requests("/hook/summary"):
                md = extract_card_markdown(req["payload"])
                if "unhandled_internal_error" in md or "worker_queue_full" in md:
                    return req
            return None

        sum_req = wait_for("periodic summary notification", 6, summary_has_both)
        verify_feishu_signature(sum_req["payload"], sec_sum)
        sum_md = extract_card_markdown(sum_req["payload"])
        require(version_text in sum_md, f"summary card missing version:\n{sum_md}")
        require("test-instance-live" in sum_md, f"summary card missing instance:\n{sum_md}")


def check_shared_webhook_channel(binary, database_ports, feishu):
    feishu.clear()
    secret = "shared-bot-secret"
    shared_url = feishu.url("/hook/shared")
    cfg = base_config(database_ports)
    cfg["server"]["enable_test_routes"] = True
    cfg["server"]["business_threads"] = 1
    cfg["server"]["business_queue_size"] = 1
    cfg["notifications"] = {
        "instance": "shared-bot-instance",
        "timeout_ms": 3000,
        "critical_cooldown_seconds": 60,
        "warning_cooldown_seconds": 60,
        "summary_interval_seconds": 1,
        "summary_send_when_empty": False,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": shared_url, "secret": secret},
            "warning": {"type": "feishu", "webhook_url": shared_url, "secret": secret},
            "summary": {"type": "feishu", "webhook_url": shared_url, "secret": secret},
        },
    }

    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        status, _, _ = http_request(port, "GET", "/api/test/error")
        require(status == 500, f"expected 500, got {status}")
        trigger_503_busy(port)

        def got_all_three():
            titles = [r["payload"]["card"]["header"]["title"]["content"] for r in feishu.requests("/hook/shared")]
            return (
                any("[CRITICAL]" in t for t in titles)
                and any("[WARNING]" in t for t in titles)
                and any("[SUMMARY]" in t for t in titles)
            )

        wait_for("shared channel critical+warning+summary", 6, got_all_three)
        for req in feishu.requests("/hook/shared"):
            verify_feishu_signature(req["payload"], secret)


def check_fast_shutdown_with_slow_webhook(binary, database_ports, feishu):
    feishu.clear()
    feishu.set_behavior("/hook/slow", status=200, body={"code": 0}, delay=8.0)
    cfg = base_config(database_ports)
    cfg["server"]["enable_test_routes"] = True
    cfg["notifications"] = {
        "instance": "slow-hook-instance",
        "timeout_ms": 10000,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/slow"), "secret": ""},
            "warning": {"type": "feishu", "webhook_url": "", "secret": ""},
            "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
        },
    }
    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        start_req = time.monotonic()
        status, _, _ = http_request(port, "GET", "/api/test/error")
        elapsed_req = time.monotonic() - start_req
        require(status == 500, f"expected 500, got {status}")
        require(elapsed_req < 2.0, f"slow webhook blocked HTTP response: {elapsed_req:.2f}s")

        # Give worker thread a moment to enter curl_easy_perform on the 8s delayed hook.
        time.sleep(0.3)
        start_stop = time.monotonic()
        process.terminate()
        process.wait(timeout=4)
        elapsed_stop = time.monotonic() - start_stop
        require(elapsed_stop < 2.5, f"SIGTERM shutdown blocked on in-flight webhook: {elapsed_stop:.2f}s")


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
        feishu = stack.enter_context(mock_feishu())
        for backend, binary in servers.items():
            version_text = check_version_flag(binary)
            print(f"PASS {backend}/version ({version_text})", flush=True)
            check_config_validation(binary, database_ports)
            print(f"PASS {backend}/config validation", flush=True)
            check_disabled_by_default(binary, database_ports, feishu)
            print(f"PASS {backend}/disabled by default", flush=True)
            check_startup_failed_and_sanitization(binary, database_ports, feishu, version_text)
            print(f"PASS {backend}/startup_failed + signing + sanitized error log", flush=True)
            check_live_routing_cooldown_and_summary(binary, database_ports, feishu, version_text)
            print(f"PASS {backend}/500 + 503 busy + 3-channel routing + cooldown + summary", flush=True)
            check_shared_webhook_channel(binary, database_ports, feishu)
            print(f"PASS {backend}/shared single-URL routing", flush=True)
            check_fast_shutdown_with_slow_webhook(binary, database_ports, feishu)
            print(f"PASS {backend}/non-blocking slow webhook + fast SIGTERM", flush=True)


if __name__ == "__main__":
    main()
