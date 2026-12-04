"""Run native account-switch tests against isolated server, Siteverify and Redis."""

import argparse
from collections import Counter
from contextlib import ExitStack
import hashlib
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import socket
from socketserver import StreamRequestHandler, ThreadingTCPServer
import threading
import uuid

from tests.support import gtest
from tests.support import credential, http, quota, registration
from tests.support.databases import start_databases

ADMIN_PASSWORD = "isolated account switch admin password"


def redis_reply(stream):
    header = stream.readline()
    if header.startswith(b"$"):
        size = int(header[1:])
        return header + (stream.read(size + 2) if size >= 0 else b"")
    if header.startswith(b"*"):
        return header + b"".join(redis_reply(stream) for _ in range(int(header[1:])))
    return header


class RedisSessionOutcomeGate(StreamRequestHandler):
    def handle(self):
        with socket.create_connection((http.HOST, self.server.redis_port)) as upstream, upstream.makefile("rb") as replies:
            try:
                while header := self.rfile.readline():
                    wire = [header]
                    arguments = []
                    for _ in range(int(header[1:])):
                        size = self.rfile.readline()
                        argument = self.rfile.read(int(size[1:]) + 2)
                        arguments.append(argument[:-2])
                        wire.extend((size, argument))
                    fault = None
                    if arguments[0] == b"EVAL" and b"local previous_expiry=" in arguments[1]:
                        with self.server.lock:
                            if self.server.faults:
                                fault = self.server.faults.pop(0)
                    if fault == "reject-retry":
                        self.request.sendall(b"-ERR injected unavailable retry\r\n")
                        continue
                    upstream.sendall(b"".join(wire))
                    reply = redis_reply(replies)
                    if fault == "drop-after-write":
                        with self.server.lock:
                            self.server.first_expiry = int(reply[1:]) if reply.startswith(b":") else 0
                        return
                    if fault == "confirm-retry":
                        with self.server.lock:
                            expiry = self.server.first_expiry
                            self.server.retry_confirmed = expiry > 0 and reply == f":{expiry}\r\n".encode()
                    if not reply:
                        return
                    self.request.sendall(reply)
            except OSError:
                pass


def configure_admin(config):
    salt = uuid.uuid4().hex
    digest = hashlib.scrypt(ADMIN_PASSWORD.encode(), salt=salt.encode(), n=32768, r=8, p=3,
                            maxmem=64 * 1024 * 1024, dklen=32).hex()
    config["auth"]["admin_password_hash"] = f"scrypt$32768$8$3${salt}${digest}"


def control(request, siteverify, redis):
    action = request["action"]
    if action == "wait_for_slow_request":
        siteverify.login_waiting.wait(4)
        return {}
    if action == "release":
        siteverify.login_release.set()
        return {}
    if action in ("arm_unknown_outcome", "arm_confirmed_retry", "outcome") and redis is not None:
        with redis.lock:
            if action != "outcome":
                redis.first_expiry = 0
                redis.retry_confirmed = False
                retry = "confirm-retry" if action == "arm_confirmed_retry" else "reject-retry"
                redis.faults = ["drop-after-write", retry]
            return {"write_applied": redis.first_expiry > 0, "retry_confirmed": redis.retry_confirmed,
                    "faults": list(redis.faults)}
    raise ValueError(f"unknown account-switch fixture action {action}")


def run_case(server, tests, databases, name, *, idle_seconds=None, redis_outcomes=False):
    with ExitStack() as stack:
        model = stack.enter_context(quota.model_server())
        siteverify = stack.enter_context(registration.fixture(
            ThreadingHTTPServer((http.HOST, 0), credential.ControlledSiteverify)))
        siteverify.tokens = Counter()
        siteverify.login_waiting = threading.Barrier(2)
        siteverify.login_release = threading.Event()
        stack.callback(siteverify.login_release.set)
        config = credential.configuration(databases, model)
        configure_admin(config)
        if idle_seconds is not None:
            config["auth"]["session_idle_seconds"] = idle_seconds
        redis = None
        if redis_outcomes:
            redis = stack.enter_context(registration.fixture(
                ThreadingTCPServer((http.HOST, 0), RedisSessionOutcomeGate)))
            redis.redis_port = databases.redis_port
            redis.lock = threading.Lock()
            redis.faults = []
            redis.first_expiry = 0
            redis.retry_confirmed = False
            config["redis"]["port"] = redis.server_address[1]
        siteverify.control = lambda request: control(request, siteverify, redis)
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
        port, child, _ = stack.enter_context(http.server_process(server, config, env=env))
        registration.chat_ready(port, child)
        return gtest.run(
            [tests, f"--gtest_filter=AccountSwitch.{name}"],
            env={**env, "CHAT_TEST_PORT": str(port), "CHAT_TEST_USER_PASSWORD": registration.PASSWORD,
                 "CHAT_TEST_ADMIN_PASSWORD": ADMIN_PASSWORD},
            timeout=35,
        ).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    cases = (
        ("SwitchOnlyInvalidatesTheReplacedOrdinarySession", {}),
        ("RenewalCookieKeepsSessionUntilIdleExpiry", {"idle_seconds": 3}),
        ("ConcurrentLateLoginCannotReplaceTheWinningSession", {}),
        ("ConcurrentLateRegistrationCannotReplaceTheWinningSession", {}),
        ("DroppedRedisReplyRetriesTheAppliedSwitch", {"redis_outcomes": True}),
        ("UnknownRedisOutcomeRequiresExplicitRecovery", {"redis_outcomes": True}),
    )
    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = sum(run_case(args.server.resolve(), args.tests.resolve(), databases, name, **options) != 0
                       for name, options in cases)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
