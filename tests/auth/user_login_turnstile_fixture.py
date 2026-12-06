"""Run native ordinary login tests with the real server and loopback Siteverify."""

import argparse
from collections import Counter
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import threading

from tests.support import gtest
from tests.support import credential, http, quota, registration
from tests.support.databases import start_databases


def control(request, siteverify, databases, prefix):
    action = request["action"]
    if action == "tokens":
        return dict(siteverify.tokens)
    if action == "wait_for_slow_requests":
        siteverify.login_waiting.wait(4)
        return {}
    if action == "release":
        siteverify.login_release.set()
        return {}
    if action in ("disable_hset", "enable_hset"):
        rule = "-hset" if action == "disable_hset" else "+hset"
        return databases.redis("ACL", "SETUSER", databases.redis_acl_credentials["username"], rule)
    if action == "redis":
        command, key, *arguments = request["command"]
        if command not in ("SET", "GET", "PTTL") or not key.startswith(prefix):
            raise ValueError("Redis command outside this test's isolated login keys")
        return databases.redis(command, key, *arguments)
    raise ValueError(f"unknown Siteverify fixture action {action}")


CASES = (
    ("RejectsMissingMalformedAndOversizedTokensBeforeSiteverify", {}),
    ("FailedSwitchesPreserveSessionAndSuccessfulLoginMovesTheGrant", {
        "uses": 1, "single_worker": True, "login_attempts": 20, "restricted_redis": True,
    }),
    ("SlowSiteverifyDoesNotDelayHistoryOrSessionRoutes", {"single_worker": True}),
    ("RateLimitPrecedesSiteverify", {"login_attempts": 1}),
    ("DisabledChallengeDoesNotCallSiteverify", {"enabled": False}),
    ("RetryAfterUsesTheLongestBlockingScope", {"enabled": False, "login_attempts": 1}),
)


def run_case(server, tests, databases, name, *, uses=2, enabled=True, single_worker=False,
             login_attempts=None, restricted_redis=False):
    with quota.model_server() as model, registration.fixture(
            ThreadingHTTPServer((http.HOST, 0), credential.ControlledSiteverify)) as siteverify:
        siteverify.tokens = Counter()
        siteverify.login_waiting = threading.Barrier(3)
        siteverify.login_release = threading.Event()
        config = credential.configuration(databases, model, enabled=enabled, uses=uses)
        prefix = config["auth"]["key_namespace"] + ":login:"
        siteverify.control = lambda request: control(request, siteverify, databases, prefix)
        if single_worker:
            config["server"]["business_threads"] = 1
            config["mysql"]["pool_size"] = 1
        if login_attempts is not None:
            config["auth"]["login_attempts"] = login_attempts
        if restricted_redis:
            config["redis"].update(databases.redis_acl_credentials)
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_port)}
        with http.server_process(server, config, env=env) as (port, process, _):
            registration.chat_ready(port, process)
            try:
                return gtest.run(
                    [tests, f"--gtest_filter=UserLoginTurnstile.{name}"],
                    env={**env, "CHAT_TEST_PORT": str(port), "CHAT_TEST_LOGIN_PREFIX": prefix,
                         "CHAT_TEST_USER_PASSWORD": registration.PASSWORD},
                    timeout=35,
                ).returncode
            finally:
                siteverify.login_release.set()
                if restricted_redis:
                    control({"action": "enable_hset"}, siteverify, databases, prefix)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack, redis_acl=True)
        failures = sum(run_case(args.server.resolve(), args.tests.resolve(), databases, name, **options) != 0
                       for name, options in CASES)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
