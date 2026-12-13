"""The loopback model and Node fetch driver used by the native disconnect regression."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import select
import subprocess
import threading
import time

from tests.support import gtest
from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server, require, server_tcp_socket

PARTIAL = b'data: {"choices":[{"delta":{"content":"partial"}}]}\n\n'
FETCH_SCRIPT = Path(__file__).with_name("abort_fetch.mjs")
NATIVE_CASES = {
    "first-token-rst": "ResetBeforeFirstOutputReleasesUpstream",
    "half-close-then-rst": "ResetAfterFinReleasesNonstreamUpstream",
    "half-close-partial-pipeline": "FinAfterAPartialPipelinePreservesTheFirstReply",
    "legal-half-close": "FinStillAllowsReadingTheCompleteReply",
    "first-token-fin": "DisconnectBeforeFirstOutputReleasesUpstream",
    "first-token-abort": "AbortFetchBeforeFirstOutputReleasesUpstream",
    "partial-rst": "ResetAfterPartialReplyPreservesHistory",
    "partial-fin": "DisconnectAfterPartialReplyPreservesHistory",
    "abort-fetch": "AbortFetchAfterPartialReplyPreservesHistory",
    "queue-cancel": "DisconnectWhileQueuedFreesQueueSlot",
    "queue-rst": "ResetWhileQueuedFreesQueueSlot",
    "queue-abort": "AbortFetchWhileQueuedNeverCallsModel",
    "queue-order": "FullQueueRejectsANewRequestBeforeRunningQueuedWork",
    "worker-release": "CancelledRunningRequestLetsQueuedWorkStart",
}


class Call:
    def __init__(self, partial):
        self.partial = partial
        self.started = threading.Event()
        self.complete = threading.Event()
        self.released = threading.Event()
        self.started_at = None
        self.released_at = None


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/fixture":
            try:
                response = self.server.control.execute(request)
                status = 200
            except Exception as error:
                response = {"error": str(error)}
                status = 500
            body = json.dumps(response).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        case = request["messages"][-1]["content"]
        call = self.server.calls[case]
        require(not call.started.is_set(), f"unexpected duplicate upstream call for {case}")
        stream = request["stream"]
        if stream:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            if call.partial:
                self.wfile.write(PARTIAL)
        call.started_at = time.monotonic()
        call.started.set()
        try:
            while not self.server.stopping.is_set():
                if call.complete.is_set():
                    self.reply(stream)
                    return
                if select.select([self.connection], [], [], 0.02)[0] and not self.connection.recv(1):
                    break
            else:
                return
        except (BrokenPipeError, ConnectionResetError):
            pass
        call.released_at = time.monotonic()
        call.released.set()

    def reply(self, stream):
        if stream:
            self.wfile.write(b'data: {"choices":[{"delta":{"content":"reply"},"finish_reason":"stop"}]}\n\n'
                             b'data: [DONE]\n\n')
        else:
            body = b'{"choices":[{"message":{"content":"reply"},"finish_reason":"stop"}]}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as server:
        server.calls = {}
        server.stopping = threading.Event()
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server
        finally:
            server.stopping.set()
            server.shutdown()
            thread.join()


class Control:
    def __init__(self, stack, chat, model):
        self.stack = stack
        self.chat = chat
        self.model = model
        self.fetch = None

    def execute(self, request):
        action = request["action"]
        if action == "socket":
            return self.accepted_socket(request["peer_port"])
        if action == "owns_fd":
            return self.owns_fd(int(request["fd"]), int(request["inode"]))
        if action == "start_fetch":
            return self.start_fetch(request)
        if action in {"abort_fetch", "finish_fetch"}:
            return self.finish_fetch(action)

        name = request["name"]
        if action == "add":
            self.model.calls[name] = Call(request["partial"])
            return {}
        call = self.model.calls[name]
        if action == "complete":
            call.complete.set()
        elif action != "status":
            raise ValueError(f"unknown disconnect action {action}")
        return {"started_at": call.started_at, "released_at": call.released_at}

    def accepted_socket(self, peer_port):
        pid = self.chat.process.pid
        connection = server_tcp_socket(pid, self.chat.port, peer_port)
        if not connection or not connection[0]:
            return None
        inode = connection[0]
        for descriptor in Path(f"/proc/{pid}/fd").iterdir():
            if self.owns_fd(int(descriptor.name), inode):
                return {"fd": int(descriptor.name), "inode": inode}
        return None

    def owns_fd(self, fd, inode):
        try:
            proc_fd = Path(f"/proc/{self.chat.process.pid}/fd/{fd}")
            return proc_fd.readlink() == Path(f"socket:[{inode}]")
        except FileNotFoundError:
            return False

    def prepare_fetch(self):
        # Start Node outside the native control request and its SSE deadline.
        self.fetch = self.stack.enter_context(subprocess.Popen(
            ["node", str(FETCH_SCRIPT)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
        ))
        self.stack.callback(self.kill_if_running, self.fetch)
        self.fetch_message("started", timeout=10)

    def fetch_message(self, expected, *, timeout, call=None):
        process = self.fetch
        readable, _, _ = select.select([process.stdout], [], [], timeout)
        fields = process.stdout.readline().split() if readable else []
        if expected == "started" and fields == ["started"]:
            return
        if expected == "ready" and len(fields) == 2 and fields[0] == "ready" and fields[1].isdigit():
            return int(fields[1])
        reason = "invalid response" if fields else "unexpected EOF" if readable else "timeout"
        model_state = f", model_started={call.started.is_set()}" if call else ""
        self.kill_if_running(process)
        _, stderr = process.communicate(timeout=1)
        raise RuntimeError(f"Node fetch {expected}: {reason} (exit {process.returncode}{model_state}): {stderr.strip()}")

    def start_fetch(self, request):
        command = {"url": f"http://{HOST}:{self.chat.port}/api/chat", "cookie": self.chat.cookie,
                   "body": request["body"], "marker": request["marker"]}
        self.fetch.stdin.write(json.dumps(command) + "\n")
        self.fetch.stdin.flush()
        return self.fetch_message("ready", timeout=3, call=self.model.calls[request["name"]])

    def finish_fetch(self, action):
        process = self.fetch
        if action == "abort_fetch":
            started = time.monotonic()
            process.stdin.write("abort\n")
            process.stdin.flush()
            return started
        _, stderr = process.communicate(timeout=3)
        return {"status": process.returncode, "stderr": stderr}

    @staticmethod
    def kill_if_running(process):
        if process.poll() is None:
            process.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--case", action="append", choices=NATIVE_CASES)
    args = parser.parse_args()
    cases = tuple(dict.fromkeys(args.case)) if args.case else tuple(NATIVE_CASES)
    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = 0
        for case in cases:
            with ExitStack() as trial:
                model = trial.enter_context(model_server())
                chat = trial.enter_context(chat_server(
                    args.server.resolve(), model, databases,
                    server_options={"worker_threads": 1, "model_queue_size": 1},
                ))
                model.control = Control(trial, chat, model)
                if case in {"first-token-abort", "abort-fetch", "queue-abort"}:
                    model.control.prepare_fetch()
                env = {
                    **os.environ,
                    "CHAT_TEST_PORT": str(chat.port),
                    "CHAT_TEST_COOKIE": chat.cookie,
                    "CHAT_TEST_CONTROL_PORT": str(model.server_port),
                }
                result = gtest.run([args.binary.resolve(), f"--gtest_filter=Disconnect.{NATIVE_CASES[case]}"],
                                        env=env, timeout=30)
                failures += result.returncode != 0
        return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
