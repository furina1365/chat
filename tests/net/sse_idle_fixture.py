"""Control the loopback model and process for the native SSE idle regression."""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import threading
import time

from tests.support import gtest
from tests.support.databases import HOST, start_databases
from tests.support.http import IDLE_SECONDS, MODEL_TIMEOUT_SECONDS, chat_server, model_config, server_tcp_socket

UPSTREAM_IDLE_SECONDS = 1.6
CONNECT_TIMEOUT_SECONDS = 1.0
LEASE_SECONDS = 3
LONG_SECONDS = IDLE_SECONDS + 4
PRESSURE_CASES = ("backpressure", "slow-reader")
NATIVE_CASES = {
    "body": "BodyRemainsActiveAcrossIdleTimeout",
    "heartbeat": "DownstreamHeartbeatKeepsSilentStreamOpen",
    "silent": "IdleConnectionClosesAfterOneMinute",
    "partial": "PartialRequestResetsIdleTimer",
    "backpressure": "BlockedReceiverTimesOut",
    "slow-reader": "ReadingOneByteDoesNotClearBackpressure",
    "model-timeout": "UpstreamHeartbeatsDoNotResetTotalDeadline",
    "upstream-first-byte": "NoFirstByteTriggersUpstreamIdleDeadline",
    "upstream-idle-after-output": "UpstreamIdleTimeoutPreservesPartialOutput",
    "upstream-heartbeat-lease": "UpstreamHeartbeatsPreserveGenerationLease",
    "model-connect-timeout": "StalledTlsTriggersConnectionDeadline",
}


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
        if self.path == "/fixture":
            result = self.server.control(request)
            payload = json.dumps(result).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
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


def control(request, chat, model):
    pressure = model.pressure[request["case"]]
    action = request["action"]
    if action == "fill":
        pressure.fill.set()
    elif action == "blocked":
        pressure.blocked.set()
    elif action == "stop":
        pressure.stop.set()
    elif action != "snapshot":
        raise ValueError(f"unknown pressure action {action}")
    alive = chat.process.poll() is None
    peer_port = request.get("peer_port")
    tcp_socket = server_tcp_socket(chat.process.pid, chat.port, peer_port) if alive and peer_port else None
    last_pulse = pressure.last_pulse
    return {
        "alive": alive,
        "socket": tcp_socket,
        "payload_bytes": pressure.payload_bytes,
        "pulse_age": time.monotonic() - last_pulse if last_pulse is not None else None,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--case", action="append", choices=NATIVE_CASES)
    args = parser.parse_args()
    cases = tuple(dict.fromkeys(args.case)) if args.case else tuple(NATIVE_CASES)
    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(model_server())
        chat = stack.enter_context(chat_server(
            args.server.resolve(), model, databases,
            server_options={"generation_lease_ms": LEASE_SECONDS * 1000, "worker_threads": 9},
            models=timeout_models(model.server_port),
        ))
        model.control = lambda request: control(request, chat, model)
        env = {
            **os.environ,
            "CHAT_TEST_PORT": str(chat.port),
            "CHAT_TEST_COOKIE": chat.cookie,
            "CHAT_TEST_CONTROL_PORT": str(model.server_port),
        }
        failures = 0
        with ThreadPoolExecutor(max_workers=len(cases)) as pool:
            trials = [
                pool.submit(gtest.run,
                            [args.binary.resolve(), f"--gtest_filter=SseIdle.{NATIVE_CASES[case]}"],
                            env=env, capture_output=True, text=True, timeout=100)
                for case in cases
            ]
            for trial in as_completed(trials):
                result = trial.result()
                print(result.stdout, end="", flush=True)
                if result.stderr:
                    print(result.stderr, end="", flush=True)
                failures += result.returncode != 0
        return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
