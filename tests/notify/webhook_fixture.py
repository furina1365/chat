"""Start real servers and capture their Feishu requests for native tests."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import time

from tests.support.databases import start_databases
from tests.support import gtest
from tests.support import http
from tests.support.notify import mock_feishu, wait_for_server
from tests.support.registration import fixture


class WebhookControl(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != "/fixture":
            self.send_error(404)
            return
        try:
            command = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            result = self.server.control.execute(command)
        except (ValueError, KeyError, RuntimeError, AssertionError, subprocess.TimeoutExpired) as error:
            result = {"fixture_error": str(error)}
            status = 500
        else:
            status = 200
        payload = json.dumps(result).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


class NativeFixture:
    def __init__(self, server, databases, feishu):
        self.server = server
        self.databases = databases
        self.feishu = feishu
        self.running = ExitStack()
        self.child = None

    def configuration(self, command):
        config = http.server_config(self.databases, pool_size=2)
        config["server"].update(io_threads=1, worker_threads=1, business_threads=2, business_queue_size=16)
        config["server"].update(command.get("server", {}))
        config["auth"]["secure_cookie"] = False
        notifications = command["notifications"]
        if notifications is None:
            config.pop("notifications", None)
        else:
            config["notifications"] = notifications
        return config

    def close(self):
        self.running.close()
        self.child = None

    def execute(self, command):
        action = command["action"]
        if action in ("backend", "version"):
            flag = "--network-backend" if action == "backend" else "--version"
            result = subprocess.run([self.server, flag], capture_output=True, text=True, timeout=5)
            return {"exit_code": result.returncode, "stdout": result.stdout.strip()}
        if action == "requests":
            return self.feishu.requests(command.get("path"))
        if action == "clear":
            self.feishu.clear()
            return {}
        if action == "behavior":
            self.feishu.set_behavior(command["path"], **command["behavior"])
            return {}
        if action == "exit":
            with ExitStack() as stack:
                config = self.configuration(command)
                if command.get("database_unavailable"):
                    unavailable = stack.enter_context(socket.socket())
                    unavailable.bind((http.HOST, 0))
                    config["mysql"].update(port=unavailable.getsockname()[1], connect_timeout_seconds=1)
                _, child, log = stack.enter_context(http.server_process(self.server, config))
                exit_code = child.wait(timeout=15)
                log.seek(0)
                return {"exit_code": exit_code, "stderr": log.read()}
        if action == "start":
            self.close()
            config = self.configuration(command)
            port, self.child, _ = self.running.enter_context(http.server_process(self.server, config))
            wait_for_server(port, self.child)
            return {"port": port}
        if action == "stop":
            elapsed = 0
            if self.child is not None and self.child.poll() is None:
                start = time.monotonic()
                self.child.terminate()
                self.child.wait(timeout=4)
                elapsed = time.monotonic() - start
            self.close()
            return {"elapsed_seconds": elapsed}
        raise ValueError(f"unknown webhook fixture command {action}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--backend", choices=("reactor", "proactor"), required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack)
        feishu = stack.enter_context(mock_feishu())
        control = stack.enter_context(fixture(ThreadingHTTPServer((http.HOST, 0), WebhookControl)))
        control.control = NativeFixture(args.server.resolve(), databases, feishu)
        stack.callback(control.control.close)
        env = {
            **os.environ,
            "CHAT_TEST_NOTIFY_CONTROL_PORT": str(control.server_port),
            "CHAT_TEST_NOTIFY_FEISHU_PORT": str(feishu.port),
            "CHAT_TEST_NOTIFY_MYSQL_PASSWORD": databases.mysql_password,
            "CHAT_TEST_NOTIFY_BACKEND": args.backend,
        }
        return gtest.run([args.tests.resolve()], env=env, timeout=90).returncode


if __name__ == "__main__":
    raise SystemExit(main())
