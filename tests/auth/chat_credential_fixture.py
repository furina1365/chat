"""Fixture controls for native generation credential tests against the real server."""

import argparse
from collections import Counter
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
from socketserver import StreamRequestHandler, ThreadingTCPServer
import tempfile
import threading

from tests.support import gtest
from tests.support import admin, credential, http, quota, registration
from tests.support.databases import HOST, read_redis_reply_wire, start_databases


class RedisAdmissionGate(StreamRequestHandler):
    def handle(self):
        with socket.create_connection((HOST, self.server.redis_port)) as upstream, upstream.makefile("rb") as replies:
            try:
                while header := self.rfile.readline():
                    arguments = []
                    wire = [header]
                    for _ in range(int(header[1:])):
                        size = self.rfile.readline()
                        argument = self.rfile.read(int(size[1:]) + 2)
                        arguments.append(argument[:-2])
                        wire.extend((size, argument))
                    admission = arguments[0] == b"EVAL" and len(arguments) > 7 and b":chat-admission:" in arguments[5]
                    held = False
                    drop_reply = False
                    if admission:
                        with self.server.lock:
                            if arguments[-2] == b"1":
                                self.server.debit_attempts += 1
                                drop_reply = self.server.debit_attempts <= self.server.drop_debit_replies
                            else:
                                self.server.check_attempts += 1
                                drop_reply = self.server.check_attempts == self.server.drop_on_check
                            held = arguments[-2] == self.server.gated_flag and not self.server.blocked.is_set()
                            if held:
                                self.server.blocked.set()
                    if held and not drop_reply:
                        self.server.release.wait(5)
                        if self.server.gated_flag == b"1":
                            self.request.sendall(b"-ERR injected admission failure\r\n")
                            continue
                    upstream.sendall(b"".join(wire))
                    reply = read_redis_reply_wire(replies)
                    if drop_reply:
                        with self.server.lock:
                            self.server.forwarded_before_disconnect = reply == b":1\r\n"
                        return
                    if not reply:
                        return
                    self.request.sendall(reply)
            except OSError:
                pass


class Fixture:
    def __init__(self, stack, server, databases, model, siteverify, native_config=None):
        self.server = server
        self.databases = databases
        self.model = model
        self.siteverify = siteverify
        self.dependencies = stack.enter_context(ExitStack())
        self.process = stack.enter_context(ExitStack())
        self.redis = None
        self.stack = stack
        self.config = None
        self.log = None
        self.native_config = native_config

    def start(self, options):
        self.process.close()
        gate = options.get("redis_gate")
        if gate:
            # Bind the Redis proxy before configuration selects the HTTP port.
            self.redis = self.dependencies.enter_context(registration.fixture(
                ThreadingTCPServer((HOST, 0), RedisAdmissionGate)))
            self.redis.redis_port = self.databases.redis_port
            self.redis.blocked = threading.Event()
            self.redis.release = threading.Event()
            self.redis.gated_flag = {"check": b"0", True: b"1"}.get(gate)
            self.redis.drop_debit_replies = {"drop_after_debit": 1, "drop_after_both_debits": 2}.get(gate, 0)
            self.redis.drop_on_check = 1 if gate == "drop_after_check" else None
            self.redis.check_attempts = 0
            self.redis.debit_attempts = 0
            self.redis.forwarded_before_disconnect = False
            self.redis.lock = threading.Lock()
            self.stack.callback(self.redis.release.set)
        config = credential.configuration(
            self.databases, self.model,
            enabled=options.get("enabled", True), ttl=options.get("ttl", 30), uses=options.get("uses", 2),
        )
        if options.get("admin"):
            config["auth"]["admin_password_hash"] = admin.configuration(self.databases)["auth"]["admin_password_hash"]
        turnstile = config["auth"]["turnstile"]
        if options.get("default_grant"):
            turnstile.pop("chat")
        if "legacy" in options:
            turnstile["chat"]["enabled"] = options["legacy"]
        if "invalid_config" in options:
            section, field, value = options["invalid_config"]
            target = turnstile["chat"] if section == "chat" else turnstile
            target[field] = value
        config["server"].update(options.get("server", {}))
        if gate:
            config["redis"]["port"] = self.redis.server_address[1]
        self.config = config
        return self.launch(expect_error="invalid_config" in options or "legacy" in options)

    def launch(self, *, expect_error=False):
        if self.native_config is not None:
            self.native_config.write_text(json.dumps(self.config), encoding="utf-8")
        env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(self.siteverify.server_port)}
        port, child, self.log = self.process.enter_context(http.server_process(self.server, self.config, env=env))
        if expect_error:
            result = child.wait(timeout=5)
            self.log.seek(0)
            return {"status": result, "output": self.log.read()}
        try:
            registration.chat_ready(port, child)
        except Exception as error:
            self.log.seek(0)
            raise RuntimeError(f"{error}\n{self.log.read()}") from error
        return port

    def restart(self, options):
        self.process.close()
        if "enabled" in options:
            self.config["auth"]["turnstile"]["enabled"] = options["enabled"]
        if "registration_enabled" in options:
            self.config["auth"]["registration_enabled"] = options["registration_enabled"]
        return self.launch()

    def control(self, request):
        action = request["action"]
        if action == "start":
            return self.start(request.get("options", {}))
        if action == "restart":
            return self.restart(request["options"])
        if action == "tokens":
            return dict(self.siteverify.tokens)
        if action == "calls":
            return dict(self.model.calls)
        if action == "wait_siteverify":
            return self.siteverify.started.wait(3)
        if action == "release_siteverify":
            self.siteverify.release.set()
            return {}
        if action == "reset_siteverify":
            self.siteverify.release.clear()
            self.siteverify.started.clear()
            return {}
        if action == "wait_model":
            return self.model.started[request["name"]].wait(3)
        if action == "release_model":
            self.model.gates[request["name"]].set()
            return {}
        if action == "wait_redis":
            return self.redis.blocked.wait(3)
        if action == "release_redis":
            self.redis.release.set()
            return {}
        if action == "debit_attempts":
            with self.redis.lock:
                return self.redis.debit_attempts
        if action == "check_attempts":
            with self.redis.lock:
                return self.redis.check_attempts
        if action == "drop_second_check":
            with self.redis.lock:
                self.redis.drop_on_check = self.redis.check_attempts + 2
            return {}
        if action == "forwarded_before_disconnect":
            with self.redis.lock:
                return self.redis.forwarded_before_disconnect
        if action == "redacted_log":
            self.log.seek(0)
            return registration.SECRET not in self.log.read()

        namespace = self.config["auth"]["key_namespace"]
        if action == "seed_legacy_grant":
            key = namespace + ":chat-credential:" + request["digest"]
            return self.databases.redis("SET", key, request["session"] + ":5", "EX", "600")
        if action == "clear_site_quota":
            scope = namespace + ":token-quota:site"
            return self.databases.redis("DEL", scope + ":times", scope + ":records")
        if action == "clear_admission_receipt":
            receipt = ":".join((namespace, "chat-admission", request["user"],
                                request["conversation"], request["request_id"]))
            return self.databases.redis("DEL", receipt)
        raise ValueError(f"unknown credential fixture action {action}")


CASES = {
    "legacy_config_error": "RejectsObsoleteIndependentTurnstileSwitch",
    "first_admission": "DefaultGrantIsSharedAcrossTabsAndReplayIsFree",
    "pre_upgrade_session": "UpgradeRetainsSessionsAndHistoryButRequiresANewGrant",
    "public_config": "GlobalSwitchControlsAllChallengesIndependentlyOfRegistration",
    "invalid_config": "StartupIdentifiesMalformedCredentialSettings",
    "signing_and_sessions": "GrantSigningRenewalAndRevocationAreSessionBound",
    "fixed_expiry": "RenewalDoesNotExtendFixedExpiryOrInterruptAdmittedStream",
    "simultaneous_admissions": "SimultaneousAdmissionsConsumeTheGrantExactlyOnce",
    "debit_retry": "DroppedDebitReplyConsumesOnlyOneGeneration",
    "precheck_retry": "LostCredentialPrecheckReplyAllowsAnExplicitRetryWithoutDebiting",
    "debit_recovery": "RecoversTheSameRequestAfterBothDebitRepliesAreLost",
    "queue_and_history": "FullWorkerQueueLeavesCreditsAndHistoryUnchanged",
    "quota_retry": "SiteQuotaMayReleaseAQueuedContinuationForRetry",
    "disconnected_before_debit": "DisconnectBeforeDebitLeavesTheGrantAndTheConversationAvailable",
    "stop_before_debit": "StoppingBeforeWorkerAuthorizationRollsBackTheNewTurnWithoutDebiting",
    "disconnected_during_admission": "DisconnectDuringAdmissionRollsBackTheProvisionalHistory",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    parser.add_argument("--case", action="append", choices=CASES)
    args = parser.parse_args()
    actual = gtest.list_tests([args.tests.resolve(), "--gtest_filter=ChatCredential.*"], env=os.environ)
    registered = {f"ChatCredential.{name}" for name in CASES.values()}
    if actual != registered:
        raise RuntimeError(f"Credential fixture registration mismatch: {', '.join(sorted(actual ^ registered))}")
    cases = tuple(dict.fromkeys(args.case)) if args.case else tuple(CASES)
    with ExitStack() as stack:
        databases = start_databases(stack)
        failures = 0
        for case in cases:
            with ExitStack() as trial:
                model = trial.enter_context(quota.model_server())
                siteverify = trial.enter_context(registration.fixture(
                    ThreadingHTTPServer((HOST, 0), credential.ControlledSiteverify)))
                siteverify.tokens = Counter()
                siteverify.started = threading.Event()
                siteverify.release = threading.Event()
                siteverify.duplicate = threading.Barrier(2)
                trial.callback(siteverify.release.set)
                env = {**os.environ, "CHAT_TEST_CREDENTIAL_FIXTURE_PORT": str(siteverify.server_port),
                       "CHAT_TEST_USER_PASSWORD": registration.PASSWORD, "CHAT_TEST_ADMIN_PASSWORD": admin.PASSWORD,
                       "CHAT_TEST_SITE_KEY": registration.SITE_KEY}
                native_config = None
                if case in {"stop_before_debit", "public_config"}:
                    native_config = Path(trial.enter_context(tempfile.TemporaryDirectory())) / "config.json"
                    env["CHAT_TEST_CREDENTIAL_CONFIG"] = str(native_config)
                fixture = Fixture(trial, args.server.resolve(), databases, model, siteverify, native_config)
                siteverify.control = fixture.control
                result = gtest.run(
                    [args.tests.resolve(), f"--gtest_filter=ChatCredential.{CASES[case]}"],
                    env=env, timeout=50,
                )
                failures += result.returncode != 0
        return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
