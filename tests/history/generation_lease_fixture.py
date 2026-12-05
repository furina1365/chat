"""Controllable loopback model, database and server for native generation lease tests."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import tempfile
import threading
import time
import uuid

from tests.support import gtest
from tests.support.databases import start_databases
from tests.support import http as support

HOST = support.HOST
LEASE_MS = 3000
MODEL_TIMEOUT_MS = 20000


class Scenario:
    def __init__(self, mode, delay=0.0, reply="ok", partial=None):
        self.mode = mode  # "silent", "heartbeat", "gate", "non-stream"
        self.delay = delay
        self.reply = reply
        self.partial = tuple(partial) if isinstance(partial, list) else partial
        self.started = threading.Event()
        self.release = threading.Event()
        self.released = threading.Event()
        self.released_at = None


class LeaseModelHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/fixture" and hasattr(self.server, "control"):
            try:
                response = self.server.control.execute(request)
                status = 200
            except Exception as error:
                response = {"error": str(error)}
                status = 500
            self.send_json(response, status)
            return
        key = request["messages"][-1]["content"]
        with self.server.lock:
            entry = self.server.scenarios[key]
            scenario = entry.pop(0) if isinstance(entry, list) else entry
        stream = request["stream"]
        try:
            if stream:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                if scenario.partial:
                    if isinstance(scenario.partial, tuple):
                        self._send_delta(scenario.partial[0])
                        if self.server.stopping.wait(0.35):
                            return
                        self._send_delta(scenario.partial[1])
                    else:
                        self._send_delta(scenario.partial)
            scenario.started.set()
            if scenario.mode == "silent":
                if self.server.stopping.wait(scenario.delay):
                    return
                self._finish(stream, scenario.reply)
            elif scenario.mode == "heartbeat":
                deadline = time.monotonic() + scenario.delay
                while time.monotonic() < deadline:
                    if self.server.stopping.wait(min(0.4, max(0.0, deadline - time.monotonic()))):
                        return
                    self.wfile.write(b": keep-alive\n\n")
                    self.wfile.flush()
                self._finish(stream, scenario.reply)
            elif scenario.mode == "non-stream":
                if self.server.stopping.wait(scenario.delay):
                    return
                self._finish(False, scenario.reply)
            elif scenario.mode == "gate":
                while not self.server.stopping.is_set():
                    if scenario.release.is_set():
                        self._finish(stream, scenario.reply)
                        return
                    if select.select([self.connection], [], [], 0.02)[0] and not self.connection.recv(1):
                        break
                else:
                    return
            else:
                raise ValueError(f"unknown scenario mode {scenario.mode}")
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        scenario.released_at = time.monotonic()
        scenario.released.set()

    def _send_delta(self, text):
        payload = json.dumps({"choices": [{"delta": {"content": text}}]})
        self.wfile.write(f"data: {payload}\n\n".encode())
        self.wfile.flush()

    def _finish(self, stream, text):
        if stream:
            self._send_delta(text)
            self.wfile.write(
                b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
                b'data: [DONE]\n\n'
            )
            self.wfile.flush()
        else:
            self.send_json({
                "choices": [{"message": {"content": text}, "finish_reason": "stop"}]
            })

    def send_json(self, response, status=200):
        body = json.dumps(response).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), LeaseModelHandler) as server:
        server.scenarios = {}
        server.lock = threading.Lock()
        server.stopping = threading.Event()
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.stopping.set()
            server.shutdown()
            thread.join()


def build_config(port, model_port, databases, namespace, *, server_options=None):
    config = support.server_config(databases, pool_size=4)
    config["server"].update(
        host=HOST, port=port, io_threads=2, worker_threads=4, business_threads=2,
        generation_lease_ms=LEASE_MS,
    )
    if server_options:
        config["server"].update(server_options)
    config["mysql"]["pool_size"] = 6
    config["auth"].update(
        secure_cookie=False,
        key_namespace=f"{namespace}:auth",
        session_namespace=f"{namespace}:session",
    )
    config["models"] = [
        {
            "provider": "local-test",
            "model": "lease-model",
            "api": "openai-completions",
            "base_url": f"http://{HOST}:{model_port}/v1",
            "api_key": "local-lease-regression",
            "timeout_ms": MODEL_TIMEOUT_MS,
            "max_response_bytes": 16 * 1024 * 1024,
        }
    ]
    return config


def server_env():
    env = os.environ.copy()
    excluded = env.get("no_proxy") or env.get("NO_PROXY")
    if excluded != "*":
        excluded = f"{HOST},{excluded}" if excluded else HOST
    env["no_proxy"] = env["NO_PROXY"] = excluded
    return env


class NativeFixture:
    def __init__(self, stack, binary, model, databases):
        self.stack = stack
        self.binary = binary
        self.model = model
        self.databases = databases
        self.scenarios = {}
        self.processes = {}

    def execute(self, request):
        action = request["action"]
        if action == "scenario":
            name = request["name"]
            scenarios = [Scenario(**spec) for spec in request["entries"]]
            self.scenarios[name] = scenarios
            with self.model.lock:
                self.model.scenarios[name] = list(scenarios)
            return {}
        if action in ("status", "release"):
            scenario = self.scenarios[request["name"]][request.get("attempt", 0)]
            if action == "release":
                scenario.release.set()
            return {"started": scenario.started.is_set(), "released": scenario.released.is_set(),
                    "released_at": scenario.released_at}
        if action == "start":
            namespace = request.get("namespace") or f"{self.databases.namespace}:native-lease:{uuid.uuid4().hex}"
            with socket.socket() as reservation:
                reservation.bind((HOST, 0))
                port = reservation.getsockname()[1]
            config = build_config(port, self.model.server_port, self.databases, namespace,
                                  server_options=request.get("server_options"))
            if request.get("default_lease"):
                config["server"].pop("generation_lease_ms")
            with ExitStack() as child:
                _, process, _ = child.enter_context(support.server_process(self.binary, config, env=server_env()))

                def ready():
                    support.require(process.poll() is None, f"server exited with code {process.returncode}")
                    try:
                        with socket.create_connection((HOST, port), timeout=0.5):
                            return True
                    except OSError:
                        return False

                support.wait_for("generation lease HTTP listener", 10, ready)
                cleanup = self.stack.enter_context(child.pop_all())
            name = uuid.uuid4().hex
            self.processes[name] = (process, cleanup)
            return {"server": name, "port": port, "namespace": namespace}
        if action in ("stop", "kill"):
            process, cleanup = self.processes.pop(request["server"])
            if action == "kill":
                process.kill()
                process.wait(timeout=5)
            cleanup.close()
            return {"exit_code": process.returncode}
        if action == "expire":
            conversation = int(request["conversation"])
            self.databases.mysql(f"UPDATE conversations SET generation_deadline=1 WHERE id={conversation};")
            return {}
        if action == "check_config":
            config = build_config(53499, self.model.server_port, self.databases,
                                  f"{self.databases.namespace}:lease-config:{uuid.uuid4().hex}",
                                  server_options={"generation_lease_ms": request["lease"]})
            with tempfile.TemporaryDirectory(prefix="chat-native-lease-config-") as directory:
                (Path(directory) / "config.json").write_text(json.dumps(config), encoding="utf-8")
                result = subprocess.run([self.binary], cwd=directory, env=server_env(),
                                        capture_output=True, text=True, timeout=5)
            return {"exit_code": result.returncode, "output": result.stdout + result.stderr}
        raise ValueError(f"unknown generation lease fixture action {action}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a native test executable is required")

    with ExitStack() as stack:
        databases = start_databases(stack)
        model = stack.enter_context(model_server())
        model.control = NativeFixture(stack, args.server.resolve(), model, databases)
        env = {**server_env(), "CHAT_LEASE_CONTROL_PORT": str(model.server_port)}
        return gtest.run(args.command, env=env, timeout=120).returncode


if __name__ == "__main__":
    raise SystemExit(main())
