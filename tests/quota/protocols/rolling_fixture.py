"""Start isolated services for personal and site rolling-quota GoogleTests."""

import argparse
from collections import Counter
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import tempfile
import threading
import time
import uuid

from tests.support import gtest
from tests.support.http import HOST, chat_server, model_config
from tests.support.databases import start_databases
from tests.support.quota import Model


class FileGate:
    def __init__(self, path):
        self.path = path

    def set(self):
        self.path.touch()

    def wait(self, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.path.exists():
                return True
            time.sleep(0.01)
        return self.path.exists()


class CapturedCalls(Counter):
    def __init__(self, path):
        super().__init__()
        self.path = path
        self.lock = threading.Lock()

    def __setitem__(self, name, count):
        with self.lock, self.path.open("a", encoding="utf-8") as output:
            print(json.dumps(name), file=output)
            super().__setitem__(name, count)


PERSONAL_CASES = (
    ("Nonstream", {}),
    ("PersonalLimit", {"personal_token_quota": 18, "worker_threads": 2}),
    ("StreamUsage", {}),
    ("ErrorUsage", {}),
    ("DetailUsage", {}),
    ("QueuedLimit", {"personal_token_quota": 18, "worker_threads": 2}),
)
SITE_CASES = (
    ("SharedUsage", {}),
    ("SiteLimit", {"site_token_quota": 18, "worker_threads": 2}),
    ("RejectedContinuation", {"site_token_quota": 36, "worker_threads": 2}),
    ("SettlementRetry", {"site_token_quota": 18}),
    ("BoundedRecovery", {"site_token_quota": 18}),
    ("RollingExpiry", {"site_token_quota": 18}),
)


def model_server(stack, directory):
    upstream = stack.enter_context(ThreadingHTTPServer((HOST, 0), Model))
    calls = directory / "calls.jsonl"
    calls.touch()
    upstream.calls = CapturedCalls(calls)
    upstream.gates = {worker: FileGate(directory / f"{worker}.release")
                      for worker in ("worker-first", "worker-second")}
    upstream.started = {worker: FileGate(directory / f"{worker}.ready") for worker in upstream.gates}
    thread = threading.Thread(target=upstream.serve_forever, kwargs={"poll_interval": 0.05})
    thread.start()
    stack.callback(thread.join)
    stack.callback(upstream.shutdown)
    for gate in upstream.gates.values():
        stack.callback(gate.set)
    return upstream, calls


def run_case(binary, tests, databases, suite, name, options):
    with ExitStack() as stack:
        directory = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-quota-roll-")))
        upstream, calls = model_server(stack, directory)
        namespace = f"{databases.namespace}:quota:{uuid.uuid4().hex}"
        model = model_config("deepseek-flash", upstream.server_port, 10)
        model.update(provider="deepseek")
        config = {"server_options": options, "models": [model], "namespace": namespace}
        first = stack.enter_context(chat_server(binary, upstream, databases, **config))
        second = stack.enter_context(chat_server(binary, upstream, databases, **config)) if suite == "Site" else first
        redis = directory / "redis.json"
        redis.write_text(json.dumps({
            "port": databases.redis_port,
            "username": databases.redis_username,
            "password": databases.redis_password,
            "namespace": f"{namespace}:auth:token-quota",
        }), encoding="utf-8")
        env = {
            **os.environ,
            "CHAT_TEST_PORT": str(first.port),
            "CHAT_TEST_SECOND_PORT": str(second.port),
            "CHAT_TEST_QUOTA_CALLS": str(calls),
            "CHAT_TEST_QUOTA_REDIS": str(redis),
            "CHAT_TEST_QUOTA_GATES": str(directory),
            "CHAT_TEST_QUOTA_RUN": name,
        }
        return gtest.run(
            [tests, f"--gtest_filter={suite}RollingQuotaTest.{name}"], env=env, timeout=60).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("--scope", required=True, choices=("site", "personal"))
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    cases = SITE_CASES if args.scope == "site" else PERSONAL_CASES
    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = sum(run_case(args.server.resolve(), args.binary.resolve(), databases,
                                args.scope.title(), name, options) != 0 for name, options in cases)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
