#!/usr/bin/env python3
"""Run the SSE idle-timeout regression against two locally built chat servers."""

from tests.support.http import IDLE_SECONDS, MODEL_TIMEOUT_SECONDS, chat_server, frames, model_config, require, server_tcp_socket, wait_for

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import subprocess
import sys
import threading
import time

from tests.support.databases import HOST, start_databases

UPSTREAM_IDLE_SECONDS = 1.6
CONNECT_TIMEOUT_SECONDS = 1.0
LEASE_SECONDS = 3
LONG_SECONDS = IDLE_SECONDS + 4
TOTAL_TIMEOUT_MESSAGE = "已达到单次调用总时限"
IDLE_TIMEOUT_MESSAGE = "流式响应空闲超时"
PRESSURE_CASES = ("backpressure", "slow-reader")
CASES = (
    "body", "heartbeat", "silent", "partial", *PRESSURE_CASES, "model-timeout",
    "upstream-first-byte", "upstream-idle-after-output", "upstream-heartbeat-lease", "model-connect-timeout",
)


class Pressure:
    def __init__(self):
        self.fill = threading.Event()
        self.blocked = threading.Event()
        self.stop = threading.Event()
        self.payload_bytes = 0
        self.last_pulse = None

    def send(self, delta):
        while not self.stop.is_set() and not self.fill.wait(0.1):
            pass
        # Each backslash occupies two bytes after the server JSON-encodes a delta.
        while not self.stop.wait(0.04) and not self.blocked.is_set():
            if self.payload_bytes >= 6 * 1024 * 1024:
                return
            delta("\\" * 8192)
            self.payload_bytes += 16384
        while not self.stop.wait(0.5):
            delta("x" * 1024)
            self.payload_bytes += 1024
            self.last_pulse = time.monotonic()


class ModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def handle(self):
        # Accept the TLS ClientHello on the same socket but leave its handshake stalled.
        if self.connection.recv(1, socket.MSG_PEEK) == b"\x16":
            self.server.stop_model.wait()
            return
        super().handle()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        case = request["messages"][-1]["content"]
        if self.path != "/v1/chat/completions" or not request["stream"]:
            self.send_error(400)
            return
        if case == "upstream-first-byte":
            self.server.stop_model.wait()
            return
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.respond(case)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def respond(self, case):
        def send(payload):
            self.wfile.write(f"data: {payload}\n\n".encode())
            self.wfile.flush()

        def delta(text):
            send(json.dumps({"choices": [{"delta": {"content": text}}]}))

        def heartbeat():
            self.wfile.write(b": upstream keep-alive\n\n")
            self.wfile.flush()

        def partial():
            delta("partial reply")
            send('{"choices":[{"delta":{"reasoning_content":"partial reasoning"}}]}')

        stop = self.server.stop_model
        if case == "body":
            for tick in range(17):
                if tick and stop.wait(4):
                    return
                delta(f"{tick},")
        elif case == "heartbeat":
            if stop.wait(LONG_SECONDS):
                return
            delta("delayed reply")
        elif case == "model-timeout":
            partial()
            send('{"choices":[{"delta":{},"finish_reason":"length"}]}')
            while not stop.wait(0.35):
                heartbeat()
            return
        elif case == "upstream-idle-after-output":
            heartbeat()
            if stop.wait(0.75):
                return
            partial()
            stop.wait()
            return
        elif case == "upstream-heartbeat-lease":
            for _ in range(14):
                heartbeat()
                if stop.wait(0.35):
                    return
            delta("delayed reply")
        elif case in PRESSURE_CASES:
            self.server.pressure[case].send(delta)
            return
        else:
            raise ValueError(f"unknown model scenario {case}")
        send('{"choices":[{"delta":{},"finish_reason":"stop"}]}')
        send("[DONE]")


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), ModelHandler) as server:
        server.stop_model = threading.Event()
        server.pressure = {case: Pressure() for case in PRESSURE_CASES}
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server
        finally:
            for pressure in server.pressure.values():
                pressure.stop.set()
            server.stop_model.set()
            server.shutdown()
            thread.join()


def timeout_models(port):
    short_idle = {"stream_idle_timeout_ms": round(UPSTREAM_IDLE_SECONDS * 1000)}
    return [
        model_config("long-timeout", port, IDLE_SECONDS + 25),
        {**model_config("steady-upstream", port, IDLE_SECONDS + 25), "stream_idle_timeout_ms": 6000},
        {**model_config("short-timeout", port, MODEL_TIMEOUT_SECONDS), **short_idle},
        {**model_config("short-upstream-idle", port, 8), **short_idle},
        {
            **model_config("stalled-tls", port, 8),
            "base_url": f"https://{HOST}:{port}/v1",
            "connect_timeout_ms": round(CONNECT_TIMEOUT_SECONDS * 1000),
            "stream_idle_timeout_ms": 250,
        },
    ]


def completed_stream(chat, case):
    model = "steady-upstream" if case == "body" else "long-timeout"
    with chat.stream(case, model=model) as (_, _, response, started):
        observed = list(frames(response, started))
    events = [frame["event"] for _, frame in observed if "event" in frame]
    expected_delta_count = 17 if case == "body" else 1
    require(events == ["meta", *(["delta"] * expected_delta_count), "done"],
            f"expected meta, {expected_delta_count} deltas and done, got {events}")
    deltas = [(elapsed, json.loads(frame["data"])["text"]) for elapsed, frame in observed
              if frame.get("event") == "delta"]
    finished = observed[-1][0]
    require(finished > IDLE_SECONDS, f"done arrived at {finished:.2f}s")
    if case == "body":
        require([part for _, part in deltas] == [f"{i}," for i in range(17)], "body deltas missing or out of order")
        require(deltas[0][0] < 5 and deltas[-1][0] > IDLE_SECONDS, "body did not span idle threshold")
        return f"17 deltas, done at {finished:.2f}s"
    pings = [elapsed for elapsed, frame in observed if frame.get("comment") == "ping"]
    require(len(deltas) == 1 and deltas[0][1] == "delayed reply" and deltas[0][0] > IDLE_SECONDS,
            f"expected one delayed delta, observed {deltas}")
    require(any(elapsed < IDLE_SECONDS for elapsed in pings) and
            any(IDLE_SECONDS < elapsed < deltas[0][0] for elapsed in pings),
            f"pings did not span idle threshold ({len(pings)} observed)")
    return f"{len(pings)} pings, done at {finished:.2f}s"


def idle_connection(chat, case):
    with socket.create_connection((HOST, chat.port), timeout=IDLE_SECONDS + 4) as peer:
        started = time.monotonic()
        if case == "partial":
            peer.sendall(b"POST /api/chat HTTP/1.1\r\nHost: localhost\r\nContent-Length: 32\r\n\r\n{")
            time.sleep(4)
            started = time.monotonic()
            peer.sendall(b'"content"')
        require(peer.recv(1) == b"", "idle connection returned data instead of EOF")
        elapsed = time.monotonic() - started
        require(IDLE_SECONDS - 0.5 <= elapsed <= IDLE_SECONDS + 3,
                f"EOF {elapsed:.2f}s after last activity, expected about {IDLE_SECONDS}s")
    return f"EOF {elapsed:.2f}s after last activity"


def model_timeout(chat):
    with chat.stream("model-timeout", model="short-timeout") as (conversation, _, response, started):
        observed = [(elapsed, frame["event"], json.loads(frame["data"]))
                    for elapsed, frame in frames(response, started) if "event" in frame]
    require([event for _, event, _ in observed] == ["meta", "delta", "reasoning_delta", "error"],
            f"expected meta, delta, reasoning_delta, error; got {observed}")
    error_at, _, error = observed[-1]
    elapsed = error_at - observed[0][0]
    require(MODEL_TIMEOUT_SECONDS - 0.25 <= elapsed < MODEL_TIMEOUT_SECONDS + 0.8 and
            error["code"] == "upstream_timeout" and TOTAL_TIMEOUT_MESSAGE in error["error"],
            f"expected total timeout at about {MODEL_TIMEOUT_SECONDS}s, got {error} at {elapsed:.2f}s")
    require(observed[1][2]["text"] == "partial reply", "missing streamed partial reply")
    require(observed[2][2]["text"] == "partial reasoning", "missing streamed partial reasoning")
    reply = check_timeout_history(chat, conversation, observed)
    require(reply["finish_reason"] == "length", f"known finish reason was lost: {reply}")
    return f"total timeout at {elapsed:.2f}s despite upstream heartbeats, partial reply, reasoning and finish reason saved"


def upstream_first_byte(chat):
    with chat.stream("upstream-first-byte", model="short-upstream-idle") as (_, _, response, started):
        observed = list(frames(response, started))
    events = [(elapsed, frame["event"], json.loads(frame["data"]))
              for elapsed, frame in observed if "event" in frame]
    require([event for _, event, _ in events] == ["meta", "error"], str(events))
    error_at, _, error = events[-1]
    started_at = events[0][0]
    elapsed = error_at - started_at
    require(error["code"] == "upstream_idle_timeout" and IDLE_TIMEOUT_MESSAGE in error["error"] and
            UPSTREAM_IDLE_SECONDS - 0.2 <= elapsed < UPSTREAM_IDLE_SECONDS + 0.8,
            f"expected idle error at about {UPSTREAM_IDLE_SECONDS}s, got {error} at {elapsed:.2f}s")
    require(any(started_at < received_at < error_at and frame.get("comment") == "ping"
                for received_at, frame in observed),
            "no browser-facing heartbeat before upstream idle timeout")
    return f"no upstream headers or body, downstream heartbeat, idle error at {elapsed:.2f}s"


def check_timeout_history(chat, conversation, events):
    assistant_id = events[0][2]["assistant_message_id"]
    view, _ = chat.api(f"/api/conversation?id={conversation}", 200)
    reply = next(item for item in view["messages"] if item["id"] == assistant_id)
    require(view["conversation"]["active_message_id"] is None and reply["state"] == "failed" and
            reply["content"] == "partial reply" and reply["reasoning"] == "partial reasoning" and
            reply["error"] == events[-1][2]["error"],
            f"expected saved partial reply, reasoning and error with released generation slot, got {view}")
    return reply


def upstream_idle_after_output(chat):
    with chat.stream("upstream-idle-after-output", model="short-upstream-idle") as (conversation, _, response, started):
        events = [(elapsed, frame["event"], json.loads(frame["data"]))
                  for elapsed, frame in frames(response, started) if "event" in frame]
    require([event for _, event, _ in events] == ["meta", "delta", "reasoning_delta", "error"], str(events))
    elapsed, _, error = events[-1]
    silence = elapsed - events[-2][0]
    require(error["code"] == "upstream_idle_timeout" and IDLE_TIMEOUT_MESSAGE in error["error"] and
            UPSTREAM_IDLE_SECONDS - 0.2 <= silence < UPSTREAM_IDLE_SECONDS + 0.8,
            f"expected idle timeout after the last bytes, got {error} after {silence:.2f}s")
    check_timeout_history(chat, conversation, events)
    return f"idle timeout {silence:.2f}s after the last output; partial reply and reasoning saved"


def upstream_heartbeat_lease(chat):
    with chat.stream("upstream-heartbeat-lease", model="short-upstream-idle") as (conversation, _, response, started):
        events = []
        checked = False
        for elapsed, frame in frames(response, started):
            if "event" in frame:
                events.append((elapsed, frame["event"], json.loads(frame["data"])))
            elif events and not checked and elapsed - events[0][0] > LEASE_SECONDS and frame.get("comment") == "ping":
                view, _ = chat.api(f"/api/conversation?id={conversation}", 200)
                require(view["conversation"]["active_message_id"] == events[0][2]["assistant_message_id"],
                        f"generation lease expired before the first output: {view}")
                checked = True
    require(checked and [event for _, event, _ in events] == ["meta", "delta", "done"], str(events))
    first_output_at, _, delta = events[1]
    elapsed = first_output_at - events[0][0]
    require(elapsed > LEASE_SECONDS and delta["text"] == "delayed reply", str(events))
    view, _ = chat.api(f"/api/conversation?id={conversation}", 200)
    assistant_id = events[0][2]["assistant_message_id"]
    reply = next(item for item in view["messages"] if item["id"] == assistant_id)
    require(view["conversation"]["active_message_id"] is None and reply["state"] == "completed" and
            reply["content"] == delta["text"], f"expected the saved final reply, got {view}")
    return f"only upstream heartbeats for {elapsed:.2f}s across a {LEASE_SECONDS}s lease, then saved reply and done"


def model_connect_timeout(chat):
    with chat.stream("model-connect-timeout", model="stalled-tls") as (_, _, response, started):
        events = [(elapsed, frame["event"], json.loads(frame["data"]))
                  for elapsed, frame in frames(response, started) if "event" in frame]
    require([event for _, event, _ in events] == ["meta", "error"], str(events))
    error_at, _, error = events[-1]
    elapsed = error_at - events[0][0]
    require(error["code"] == "upstream_connect_timeout" and
            CONNECT_TIMEOUT_SECONDS - 0.2 <= elapsed < CONNECT_TIMEOUT_SECONDS + 0.8,
            f"expected TLS handshake to reach the connection deadline, got {error} at {elapsed:.2f}s")
    return f"stalled TLS timed out at {elapsed:.2f}s with a separate connection deadline"


def backpressure(chat, case, pressure):
    try:
        with chat.stream(case, receive_buffer=4096) as (_, peer, response, started):
            for _, frame in frames(response, started):
                if frame.get("event") == "meta":
                    break
            else:
                raise AssertionError("backpressure stream ended before meta")
            client_port = peer.getsockname()[1]
            pid = chat.process.pid
            pressure.fill.set()

            def blocked_socket():
                state = server_tcp_socket(pid, chat.port, client_port)
                # Allow room for the client's 8 KiB receive buffer and SSE framing.
                if state and state[0] and state[2] and pressure.payload_bytes - state[1] >= 128 * 1024:
                    return state
                return None

            inode, pending, _ = wait_for("zero window with unwritten SSE data", 15, blocked_socket)
            blocked = time.monotonic()
            pressure.blocked.set()
            queued_at_block = pressure.payload_bytes
            last_read = blocked
            reads = 0
            if case == "slow-reader":
                peer.setblocking(False)

            def released():
                nonlocal reads, last_read
                require(chat.process.poll() is None, "server exited while the socket was blocked")
                state = server_tcp_socket(pid, chat.port, client_port)
                if not state or state[0] != inode:
                    return time.monotonic()
                require(state[1] == pending and state[2], f"TCP write queue moved after the receive window closed: {state}")
                now = time.monotonic()
                if case == "slow-reader" and now - last_read >= 1:
                    # The HTTP response parser is no longer in use. Consume a byte from the
                    # kernel receive buffer without opening a usable TCP receive window.
                    require(peer.recv(1) != b"", "slow reader encountered unexpected EOF")
                    last_read = now
                    reads += 1
                return None

            finished = wait_for("release of the blocked socket", IDLE_SECONDS + 3, released)
            elapsed = finished - blocked
            require(elapsed >= IDLE_SECONDS - 2,
                    f"blocked socket released early, {elapsed:.2f}s after observing zero window")
            require(pressure.payload_bytes - queued_at_block >= 50 * 1024 and
                    pressure.last_pulse is not None and finished - pressure.last_pulse < 2,
                    "mock model stopped enqueueing more data before the idle deadline")
            if case == "slow-reader":
                require(reads >= 45, f"slow reader consumed only {reads} bytes")
            return f"zero window, {pending} pending bytes, read {reads} more bytes, released after {elapsed:.2f}s"
    finally:
        pressure.stop.set()


def run_backend(name, binary, databases, cases):
    with model_server() as model, chat_server(
        binary, model, databases,
        server_options={"generation_lease_ms": LEASE_SECONDS * 1000, "worker_threads": 9},
        models=timeout_models(model.server_port),
    ) as chat:
        checks = {
            "body": lambda: completed_stream(chat, "body"),
            "heartbeat": lambda: completed_stream(chat, "heartbeat"),
            "silent": lambda: idle_connection(chat, "silent"),
            "partial": lambda: idle_connection(chat, "partial"),
            "backpressure": lambda: backpressure(chat, "backpressure", model.pressure["backpressure"]),
            "slow-reader": lambda: backpressure(chat, "slow-reader", model.pressure["slow-reader"]),
            "model-timeout": lambda: model_timeout(chat),
            "upstream-first-byte": lambda: upstream_first_byte(chat),
            "upstream-idle-after-output": lambda: upstream_idle_after_output(chat),
            "upstream-heartbeat-lease": lambda: upstream_heartbeat_lease(chat),
            "model-connect-timeout": lambda: model_connect_timeout(chat),
        }
        failures = 0
        with ThreadPoolExecutor(max_workers=len(cases)) as pool:
            tasks = {pool.submit(checks[case]): case for case in cases}
            for future in as_completed(tasks):
                case = tasks[future]
                try:
                    print(f"PASS {name}/{case}: {future.result()}", flush=True)
                except Exception as error:
                    failures += 1
                    print(f"FAIL {name}/{case}: {type(error).__name__}: {error}", flush=True)
        return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for backend in ("reactor", "proactor"):
        parser.add_argument(f"--{backend}", type=Path, help=f"path to the {backend} server")
    parser.add_argument("--case", action="append", choices=CASES, help="run only this case (repeatable)")
    args = parser.parse_args()
    if sys.platform != "linux":
        parser.error("requires Linux for the Proactor backend and TCP queue inspection")
    servers = {name: getattr(args, name).resolve() for name in ("reactor", "proactor") if getattr(args, name)}
    if not servers:
        parser.error("provide at least one of --reactor and --proactor")
    for name, binary in servers.items():
        if not binary.is_file():
            parser.error(f"{name} server does not exist: {binary}")
        try:
            reported = subprocess.run([binary, "--network-backend"], check=True,
                                      capture_output=True, text=True, timeout=5).stdout.strip()
        except (OSError, subprocess.SubprocessError):
            parser.error(f"cannot query the network backend of {binary}; rebuild server from this checkout")
        if reported != name:
            parser.error(f"--{name} expects a {name} server, but {binary} reports {reported!r}")
    cases = tuple(dict.fromkeys(args.case)) if args.case else CASES
    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = 0
        with ThreadPoolExecutor(max_workers=len(servers)) as pool:
            runs = {pool.submit(run_backend, name, binary, databases, cases): name
                    for name, binary in servers.items()}
            for future in as_completed(runs):
                try:
                    failures += future.result()
                except Exception as error:
                    print(f"FAIL {runs[future]} setup: {error}", flush=True)
                    failures += len(cases)
    print(f"{len(servers) * len(cases) - failures} passed, {failures} failed", flush=True)
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
