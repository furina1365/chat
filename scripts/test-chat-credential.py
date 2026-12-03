#!/usr/bin/env python3
"""Exercise short-lived generation credentials through the real HTTP API."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from hashlib import sha256
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import runpy
import socket
from socketserver import StreamRequestHandler, ThreadingTCPServer
import struct
import subprocess
import threading
import time
from urllib.parse import parse_qs
import uuid


HERE = Path(__file__).parent
REGISTRATION = runpy.run_path(str(HERE / "test-register-turnstile.py"))
ADMIN = runpy.run_path(str(HERE / "test-admin-turnstile.py"))
QUOTA = runpy.run_path(str(HERE / "test-personal-token-quota.py"))
SSE = REGISTRATION["sse"]
HOST = SSE.HOST


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        if self.path != "/turnstile/v0/siteverify" or form.get("secret") != [REGISTRATION["SECRET"]]:
            self.send_error(400)
            return
        token, = form.get("response", [])
        self.server.tokens[token] += 1
        if token.startswith("slow"):
            self.server.started.set()
            self.server.release.wait(5)
        if token.startswith(("login-slow-", "register-slow-")):
            self.server.login_waiting.wait(4)
            self.server.login_release.wait(5)
        if token.startswith("duplicate"):
            self.server.duplicate.wait(5)
        action = token.split("-", 1)[0]
        data = {
            "success": token not in ("invalid", "login-invalid"),
            "hostname": "nested." + REGISTRATION["HOSTNAME"] if token == "login-wrong-host" else REGISTRATION["HOSTNAME"],
            "action": action if action in ("register", "login", "admin_login") else "chat_credential",
        }
        self.send_response(503 if token in ("unavailable", "login-unavailable") else 200)
        self.end_headers()
        self.wfile.write(json.dumps(data).encode())


class RedisAdmissionGate(StreamRequestHandler):
    def handle(self):
        with socket.create_connection((HOST, self.server.redis_port)) as upstream:
            def relay_replies():
                try:
                    while reply := upstream.recv(65536):
                        self.request.sendall(reply)
                except OSError:
                    pass

            relay = threading.Thread(target=relay_replies, daemon=True)
            relay.start()
            try:
                while header := self.rfile.readline():
                    arguments = []
                    wire = [header]
                    for _ in range(int(header[1:])):
                        size = self.rfile.readline()
                        argument = self.rfile.read(int(size[1:]) + 2)
                        arguments.append(argument[:-2])
                        wire.extend((size, argument))
                    if (arguments[0] == b"EVAL" and len(arguments) > 7 and b":chat-admission:" in arguments[5]
                            and arguments[-2] == b"1" and not self.server.blocked.is_set()):
                        self.server.blocked.set()
                        self.server.release.wait(5)
                        self.request.sendall(b"-ERR injected admission failure\r\n")
                    else:
                        upstream.sendall(b"".join(wire))
            except OSError:
                pass
            finally:
                upstream.shutdown(socket.SHUT_RDWR)
                relay.join()


def configuration(databases, model, *, enabled=True, ttl=30, uses=2):
    config = REGISTRATION["enabled_config"](databases)
    config["auth"]["turnstile"].update(enabled=enabled, chat={
        "credential_ttl_seconds": ttl, "credential_max_generations": uses,
    })
    config["server"].update(business_threads=4, worker_threads=2)
    config["models"] = [SSE.model_config("deepseek-flash", model.server_port, 10)]
    config["models"][0]["provider"] = "deepseek"
    return config


def sign_in(client, *, username=None):
    password = REGISTRATION["PASSWORD"]
    if username is None:
        username = "chat_proof_" + uuid.uuid4().hex[:16]
        client.api("/api/auth/register", 201, {
            "username": username, "password": password, "turnstile_token": "register-" + uuid.uuid4().hex,
        })
    _, cookie = client.api("/api/auth/login", 200, {
        "identifier": username, "password": password, "turnstile_token": "login-" + uuid.uuid4().hex,
    })
    client.cookie = cookie.split(";", 1)[0]
    return username


def issue(client, token=None, status=200, code=None):
    data, _ = client.api("/api/auth/chat-credential", status, {
        "turnstile_token": token or uuid.uuid4().hex,
    })
    if code:
        assert data["code"] == code, data
    return data


def question(client, content):
    return QUOTA["question"](client, content)


def assert_chat_rejected(client, body, status=403, code="chat_credential_required"):
    data, _ = client.api("/api/chat", status, body)
    assert data["code"] == code, data


def first_admission(binary, databases, env, model, siteverify):
    config = configuration(databases, model)
    config["auth"]["turnstile"].pop("chat")
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        public, _ = client.api("/api/auth/config", 200)
        assert public["turnstile"] == {"enabled": True, "site_key": REGISTRATION["SITE_KEY"]}, public
        issue(client, "without-login", 401, "unauthenticated")
        assert not siteverify.tokens["without-login"]
        sign_in(client)
        request = question(client, "first-admission")
        tab = SSE.Chat(port, process)
        tab.cookie = client.cookie
        reply, _ = tab.api("/api/chat", 200, request)
        replay, _ = client.api("/api/chat", 200, request)
        assert reply == replay and model.calls["first-admission"] == 1, (reply, replay, model.calls)
        assert sum(siteverify.tokens.values()) == 2, siteverify.tokens
        credential = issue(client)
        assert 1790 <= credential["expires_in"] <= 1800 and credential["max_generations"] == 10, credential


def pre_upgrade_session(binary, databases, env, model, siteverify):
    config = configuration(databases, model, enabled=False)
    config["auth"]["admin_password_hash"] = ADMIN["configuration"](databases)["auth"]["admin_password_hash"]
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        sign_in(client)
        session, _ = client.api("/api/auth/me", 200)
        admin_cookie = ADMIN["admin_login"](client)
        original = question(client, "pre-upgrade-generation")
        reply, _ = client.api("/api/chat", 200, original)

    # Seed a credential that was stored separately from the ordinary session before the upgrade.
    legacy_token = "a" * 64
    legacy_digest = sha256(legacy_token.encode()).hexdigest()
    legacy_key = f'{config["auth"]["key_namespace"]}:chat-credential:{legacy_digest}'
    assert databases.redis("SET", legacy_key, session["session_id"] + ":5", "EX", "600") == "OK"
    config["auth"]["turnstile"]["enabled"] = True
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        tab = REGISTRATION["chat_ready"](port, process)
        tab.cookie = f"{client.cookie}; {admin_cookie}"
        assert tab.api("/api/auth/me", 200)[0] == session
        tab.api("/api/admin/me", 200)
        tab.api("/api/conversation?id=" + original["conversation_id"], 200)
        replay, _ = tab.api("/api/chat", 200, original)
        assert replay == reply and model.calls["pre-upgrade-generation"] == 1, (replay, model.calls)

        request = question(tab, "post-upgrade-generation")
        assert_chat_rejected(tab, {**request, "chat_credential": legacy_token}, 400, "invalid_request")
        assert_chat_rejected(tab, request)
        view, _ = tab.api("/api/conversation?id=" + request["conversation_id"], 200)
        assert view["conversation"]["active_message_id"] is None and not view["messages"], view
        assert not siteverify.tokens and not model.calls["post-upgrade-generation"], (siteverify.tokens, model.calls)
        issue(tab)
        tab.api("/api/chat", 200, request)
        assert model.calls["post-upgrade-generation"] == 1, model.calls
        tab.api("/api/admin/logout", 200, {})
        ADMIN["admin_login"](tab, 403, code="turnstile_failed")
        assert ADMIN["admin_login"](tab, token="admin_login-after-upgrade") != admin_cookie
        assert tab.api("/api/auth/me", 200)[0] == session


def public_config(binary, databases, env, model, siteverify):
    admin_hash = ADMIN["configuration"](databases)["auth"]["admin_password_hash"]
    for enabled in (False, True):
        config = configuration(databases, model, enabled=enabled, uses=1)
        config["auth"]["admin_password_hash"] = admin_hash
        body = REGISTRATION["registration"]()
        login = {"identifier": body["username"], "password": body["password"]}
        before = siteverify.tokens.copy()
        with SSE.server_process(binary, config, env=env) as (port, process, _):
            client = REGISTRATION["chat_ready"](port, process)
            public, _ = client.api("/api/auth/config", 200)
            assert public == {"registration_enabled": True,
                              "turnstile": {"enabled": enabled, "site_key": REGISTRATION["SITE_KEY"]}}, public
            if enabled:
                REGISTRATION["assert_registration_error"](client, body, 403, "turnstile_failed")
                body["turnstile_token"] = "register-global-switch"
            REGISTRATION["assert_signed_in"](client, body, "not_requested")
            client.api("/api/chat", 200, question(client, f"registration-switch-{enabled}"))

            if enabled:
                result, _ = client.api("/api/auth/login", 403, login)
                assert result["code"] == "turnstile_failed", result
                ADMIN["admin_login"](client, 403, code="turnstile_failed")
                login["turnstile_token"] = "login-global-switch"
            _, cookie = client.api("/api/auth/login", 200, login)
            client.cookie = cookie.split(";", 1)[0]
            admin_cookie = ADMIN["admin_login"](client, token="admin_login-global-switch" if enabled else None)
            client.cookie += "; " + admin_cookie
            client.api("/api/admin/me", 200)
            client.api("/api/chat", 200, question(client, f"first-login-switch-{enabled}"))
            request = question(client, f"second-login-switch-{enabled}")
            if enabled:
                assert_chat_rejected(client, request)
                result, _ = client.api("/api/auth/chat-credential", 403, {})
                assert result["code"] == "turnstile_failed", result
                credential = issue(client, "chat-global-switch")
                assert credential == {"expires_in": 30, "max_generations": 1}, credential
            else:
                issue(client, status=403, code="chat_credential_disabled")
            client.api("/api/chat", 200, request)
            expected = Counter({f"{action}-global-switch": 1 for action in ("register", "login", "admin_login", "chat")})
            assert siteverify.tokens - before == (expected if enabled else Counter()), siteverify.tokens

        config["auth"]["registration_enabled"] = False
        with SSE.server_process(binary, config, env=env) as (port, process, _):
            client = REGISTRATION["chat_ready"](port, process)
            public, _ = client.api("/api/auth/config", 200)
            assert not public["registration_enabled"] and public["turnstile"]["enabled"] == enabled, public
            REGISTRATION["assert_registration_error"](client, REGISTRATION["registration"](), 403, "registration_closed")


def invalid_config(binary, databases, env, model, _):
    for field in ("credential_ttl_seconds", "credential_max_generations"):
        for value in (0, -1, 1.5, "1"):
            config = configuration(databases, model)
            config["auth"]["turnstile"]["chat"][field] = value
            with SSE.server_process(binary, config, env=env) as (_, process, log):
                assert process.wait(timeout=5) == 1
                log.seek(0)
                assert f"auth.turnstile.chat.{field}" in log.read()
    for field, value in (("site_key", ""), ("secret_key", ""), ("expected_hostnames", []), ("timeout_ms", 0)):
        config = configuration(databases, model)
        config["auth"]["turnstile"][field] = value
        with SSE.server_process(binary, config, env=env) as (_, process, log):
            assert process.wait(timeout=5) == 1
            log.seek(0)
            assert f"auth.turnstile.{field}" in log.read()


def legacy_config_error(binary, databases, env, model, _):
    for old_setting in (False, True):
        config = configuration(databases, model)
        config["auth"]["turnstile"]["chat"]["enabled"] = old_setting
        with SSE.server_process(binary, config, env=env) as (_, process, log):
            assert process.wait(timeout=5) == 1
            log.seek(0)
            assert "Remove auth.turnstile.chat.enabled and set auth.turnstile.enabled" in log.read()


def post(client, path, request):
    connection = HTTPConnection(HOST, client.port, timeout=6)
    try:
        connection.request("POST", path, json.dumps(request), {
            "Content-Type": "application/json", "X-Chat-Request": "1", "Cookie": client.cookie,
        })
        response = connection.getresponse()
        return response.status, json.loads(response.read())
    finally:
        connection.close()


def signing_and_sessions(binary, databases, env, model, siteverify):
    config = configuration(databases, model, uses=2)
    with SSE.server_process(binary, config, env=env) as (port, process, log):
        client = REGISTRATION["chat_ready"](port, process)
        username = sign_in(client)
        for body in ({}, {"turnstile_token": 1}, {"turnstile_token": "x" * 2049}):
            result, _ = client.api("/api/auth/chat-credential", 403, body)
            assert result["code"] == "turnstile_failed", result
        issue(client, "register-wrong-action", 403, "turnstile_failed")
        issue(client, "invalid", 403, "turnstile_failed")
        issue(client, "unavailable", 503, "turnstile_unavailable")
        token = "duplicate-" + uuid.uuid4().hex
        with ThreadPoolExecutor(2) as callers:
            replies = list(callers.map(lambda _: post(client, "/api/auth/chat-credential", {"turnstile_token": token}), range(2)))
        assert sorted(status for status, _ in replies) == [200, 403], replies
        other = SSE.Chat(port, process)
        sign_in(other, username=username)
        other.api("/api/chat", 200, question(other, "other-session-first"))
        other.api("/api/chat", 200, question(other, "other-session-second"))
        request = question(other, "bound-to-session")
        assert_chat_rejected(other, request)
        assert model.calls["bound-to-session"] == 0, model.calls
        client.api("/api/chat", 200, request)

        another_tab = SSE.Chat(port, process)
        another_tab.cookie = client.cookie
        with ThreadPoolExecutor(2) as callers:
            renewals = list(callers.map(issue, (client, another_tab)))
        assert all(set(renewal) == {"expires_in", "max_generations"} for renewal in renewals), renewals
        another_tab.api("/api/chat", 200, question(another_tab, "last-shared-generation"))
        assert_chat_rejected(client, question(client, "shared-exhaustion"))
        issue(client)
        issue(other)

        with ThreadPoolExecutor(1) as caller:
            waiting = caller.submit(issue, client, "slow-independent")
            try:
                assert siteverify.started.wait(3)
                other.api("/api/auth/me", 200)
                client.api("/api/conversations", 200)
                request = question(client, "credential-while-siteverify-busy")
                client.api("/api/chat", 200, request)
                assert not waiting.done(), "generation waited for Siteverify"
            finally:
                siteverify.release.set()
            waiting.result(timeout=5)

        siteverify.started.clear()
        siteverify.release.clear()
        with ThreadPoolExecutor(1) as caller:
            waiting = caller.submit(issue, client, "slow-revocation", 401, "unauthenticated")
            try:
                assert siteverify.started.wait(3)
                client.api("/api/auth/logout", 200, {})
            finally:
                siteverify.release.set()
            waiting.result(timeout=5)
        revoked = question(other, "revoked")
        assert_chat_rejected(client, revoked, 401, "unauthenticated")
        other.api("/api/chat", 200, revoked)
        assert model.calls["revoked"] == 1, model.calls
        replacement = SSE.Chat(port, process)
        sign_in(replacement, username=username)
        device, _ = other.api("/api/auth/me", 200)
        replacement.api("/api/auth/sessions/revoke", 200, {"session_id": device["session_id"]})
        assert_chat_rejected(other, revoked, 401, "unauthenticated")
        replacement.api("/api/chat", 200, question(replacement, "new-session-after-revocation"))
        log.seek(0)
        assert REGISTRATION["SECRET"] not in log.read()


def fixed_expiry(binary, databases, env, model, _):
    config = configuration(databases, model, ttl=3, uses=4)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        sign_in(client)
        issue(client)
        issued_at = time.monotonic()
        original = question(client, "capped")
        reply, _ = client.api("/api/chat", 200, original)
        active = {**question(client, "worker-first"), "stream": True}
        with QUOTA["stream"](client, active) as events:
            try:
                assert [next(events)[0] for _ in range(2)] == ["meta", "delta"]
                time.sleep(max(issued_at + 1.5 - time.monotonic(), 0))
                renewed = issue(client)
                assert renewed["expires_in"] <= 2, renewed
                time.sleep(max(issued_at + 3.2 - time.monotonic(), 0))
                expired = question(client, "after-expiry")
                assert_chat_rejected(client, expired)
                replay, _ = client.api("/api/chat", 200, original)
                assert replay == reply and model.calls["capped"] == 1, (replay, model.calls)
                client.api("/api/chat/stop", 200, {"conversation_id": active["conversation_id"], "request_id": active["request_id"]})
                assert list(events) == [("error", {"code": "generation_failed", "error": "生成已停止。"})]
            finally:
                model.gates["worker-first"].set()

        regenerate = {key: value for key, value in original.items() if key != "content"}
        regenerate.update(request_id=uuid.uuid4().hex, regenerate_message_id=reply["user_message_id"])
        continuation = {"conversation_id": original["conversation_id"], "request_id": uuid.uuid4().hex,
                        "stream": False, "continue_message_id": reply["assistant_message_id"],
                        "continue_from": original["request_id"]}
        assert_chat_rejected(client, continuation)
        assert_chat_rejected(client, regenerate)
        assert not model.calls["after-expiry"] and not model.calls["continued-capped"], model.calls
        issue(client)
        client.api("/api/chat", 200, expired)
        client.api("/api/chat", 200, continuation)
        client.api("/api/chat", 200, regenerate)
        assert model.calls["after-expiry"] == 1 and model.calls["continued-capped"] == 1 and model.calls["capped"] == 2, model.calls


def simultaneous_admissions(binary, databases, env, model, _):
    config = configuration(databases, model, uses=1)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        sign_in(client)
        with ThreadPoolExecutor(2) as callers:
            list(callers.map(issue, (client, client)))
        requests = [question(client, f"concurrent-{i}") for i in range(6)]
        ready = threading.Barrier(len(requests))

        def send(request):
            ready.wait(5)
            return post(client, "/api/chat", request)

        with ThreadPoolExecutor(len(requests)) as callers:
            replies = list(callers.map(send, requests))
        assert sorted(status for status, _ in replies) == [200] + [403] * 5, replies
        assert all(status == 200 or value["code"] == "chat_credential_required" for status, value in replies), replies
        assert sum(model.calls.values()) == 1, model.calls

        issue(client)
        body = {**question(client, "worker-first"), "stream": True}
        with QUOTA["stream"](client, body) as events:
            try:
                assert model.started["worker-first"].wait(3)
                assert_chat_rejected(client, body, 409, "chat_request_in_progress")
                assert model.calls["worker-first"] == 1, model.calls
            finally:
                model.gates["worker-first"].set()
            assert list(events)[-1][0] == "done"
        issue(client)
        client.api("/api/chat", 200, {**body, "stream": False})
        client.api("/api/chat", 200, question(client, "retained-renewal-balance"))
        assert_chat_rejected(client, question(client, "renewal-exhausted"))


def queue_and_history(binary, databases, env, model, _):
    config = configuration(databases, model, uses=4)
    config["server"].update(worker_threads=1, model_queue_size=1)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        username = sign_in(client)
        issue(client)
        original = question(client, "capped")
        reply, _ = client.api("/api/chat", 200, original)
        history_path = "/api/conversation?id=" + original["conversation_id"]
        before, _ = client.api(history_path, 200)
        regenerate = {k: v for k, v in original.items() if k != "content"}
        regenerate.update(request_id=uuid.uuid4().hex, regenerate_message_id=reply["user_message_id"])
        continuation = {"conversation_id": original["conversation_id"], "request_id": uuid.uuid4().hex,
                        "stream": False, "continue_message_id": reply["assistant_message_id"],
                        "continue_from": original["request_id"]}
        blocked = {**question(client, "queue-full"), "stream": True}
        assert_chat_rejected(client, {**blocked, "content": " "}, 400, "invalid_request")
        assert_chat_rejected(client, {**regenerate, "regenerate_message_id": reply["assistant_message_id"]}, 400, "invalid_request")
        fill = SSE.Chat(port, process)
        sign_in(fill, username=username)
        issue(fill)
        running = {**question(fill, "worker-first"), "stream": True}
        queued = {**question(fill, "worker-queued"), "stream": True}
        with QUOTA["stream"](fill, running) as active:
            assert model.started["worker-first"].wait(3)
            with QUOTA["stream"](fill, queued) as waiting:
                try:
                    for request in (blocked, regenerate, continuation):
                        assert_chat_rejected(client, request, 503, "unavailable")
                    after, _ = client.api(history_path, 200)
                    assert before == after, (before, after)
                    view, _ = client.api("/api/conversation?id=" + blocked["conversation_id"], 200)
                    assert view["conversation"]["active_message_id"] is None and not view["messages"], view
                finally:
                    model.gates["worker-first"].set()
                assert list(active)[-1][0] == "done"
                assert list(waiting)[-1][0] == "done"
        continued, _ = client.api("/api/chat", 200, continuation)
        assert continued["assistant_message_id"] == reply["assistant_message_id"] and continued["reply"] == "answeranswer", continued
        regenerated, _ = client.api("/api/chat", 200, regenerate)
        assert regenerated["user_message_id"] == reply["user_message_id"] and regenerated["assistant_message_id"] != reply["assistant_message_id"], regenerated
        with QUOTA["stream"](client, blocked) as events:
            assert list(events)[-1][0] == "done"
        assert_chat_rejected(client, question(client, "exhausted"))
        assert model.calls["queue-full"] == 1 and model.calls["continued-capped"] == 1 and not model.calls["exhausted"], model.calls


def quota_retry(binary, databases, env, model, _):
    config = configuration(databases, model, uses=1)
    config["server"].update(worker_threads=1, site_token_quota=36)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION["chat_ready"](port, process)
        sign_in(client)
        issue(client)
        original = question(client, "capped")
        reply, _ = client.api("/api/chat", 200, original)
        history_path = "/api/conversation?id=" + original["conversation_id"]
        before, _ = client.api(history_path, 200)
        issue(client)
        running = {**question(client, "worker-first"), "stream": True}
        continuation = {"conversation_id": original["conversation_id"], "request_id": uuid.uuid4().hex,
                        "stream": True, "continue_message_id": reply["assistant_message_id"],
                        "continue_from": original["request_id"]}
        with QUOTA["stream"](client, running) as active:
            assert model.started["worker-first"].wait(3)
            issue(client)
            with QUOTA["stream"](client, continuation) as waiting:
                model.gates["worker-first"].set()
                assert list(active)[-1][0] == "done"
                event, error = list(waiting)[-1]
                assert event == "error" and error["code"] == "site_token_quota_exceeded", error
        after, _ = client.api(history_path, 200)
        assert before == after and not model.calls["continued-capped"], (before, after, model.calls)
        assert_chat_rejected(client, continuation, 429, "site_token_quota_exceeded")
        issue(client)
        held = question(client, "held-by-quota")
        assert_chat_rejected(client, held, 429, "site_token_quota_exceeded")
        assert not model.calls["held-by-quota"], model.calls
        scope = f'{config["auth"]["key_namespace"]}:token-quota:site'
        databases.redis("DEL", f"{scope}:times", f"{scope}:records")
        user, _ = client.api("/api/auth/me", 200)
        receipt = (f'{config["auth"]["key_namespace"]}:chat-admission:{user["user"]["id"]}:'
                   f'{continuation["conversation_id"]}:{continuation["request_id"]}')
        assert databases.redis("DEL", receipt) == "1"
        changed = {**original, "request_id": continuation["request_id"]}
        assert_chat_rejected(client, changed, 409, "conflict")
        continued, _ = client.api("/api/chat", 200, {**continuation, "stream": False})
        assert continued["assistant_message_id"] == reply["assistant_message_id"] and continued["reply"] == "answeranswer", continued
        client.api("/api/chat", 200, held)
        assert model.calls["continued-capped"] == 1 and model.calls["held-by-quota"] == 1, model.calls


def disconnected_during_admission(binary, databases, env, model, _):
    with REGISTRATION["fixture"](ThreadingTCPServer((HOST, 0), RedisAdmissionGate)) as redis:
        redis.redis_port = databases.redis_port
        redis.blocked = threading.Event()
        redis.release = threading.Event()
        config = configuration(databases, model, uses=1)
        config["redis"]["port"] = redis.server_address[1]
        config["server"]["generation_lease_ms"] = 1000
        with SSE.server_process(binary, config, env=env) as (port, process, _):
            client = REGISTRATION["chat_ready"](port, process)
            sign_in(client)
            issue(client)
            request = question(client, "interrupted-admission")
            history_path = "/api/conversation?id=" + request["conversation_id"]
            connection = HTTPConnection(HOST, port, timeout=5)
            try:
                connection.request("POST", "/api/chat", json.dumps(request), {
                    "Content-Type": "application/json", "X-Chat-Request": "1", "Cookie": client.cookie,
                })
                assert redis.blocked.wait(3), "Redis did not receive admission"
                connection.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                connection.close()
                time.sleep(1.5)
                history, _ = client.api(history_path, 200)
                assert history["conversation"]["active_message_id"] is not None, history
                assert_chat_rejected(client, request, 409, "chat_request_in_progress")
            finally:
                connection.close()
                redis.release.set()
            SSE.wait_for("provisional history rollback", 3, lambda: not client.api(history_path, 200)[0]["messages"])
            assert not model.calls["interrupted-admission"], model.calls
            client.api("/api/chat", 200, request)
            assert model.calls["interrupted-admission"] == 1, model.calls


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    scenarios = (legacy_config_error, first_admission, pre_upgrade_session, public_config, invalid_config,
                 signing_and_sessions, fixed_expiry, simultaneous_admissions, queue_and_history,
                 quota_retry, disconnected_during_admission)
    parser.add_argument("--case", action="append", choices=[scenario.__name__ for scenario in scenarios])
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    with ExitStack() as stack:
        databases = SSE.start_databases(stack)
        for name, binary in binaries:
            assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
            for scenario in scenarios:
                if args.case and scenario.__name__ not in args.case:
                    continue
                with QUOTA["model_server"]() as model, REGISTRATION["fixture"](ThreadingHTTPServer((HOST, 0), Siteverify)) as siteverify:
                    siteverify.tokens = Counter()
                    siteverify.started = threading.Event()
                    siteverify.release = threading.Event()
                    siteverify.duplicate = threading.Barrier(2)
                    env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(siteverify.server_address[1])}
                    scenario(binary, databases, env, model, siteverify)
                print(f"PASS {name}/{scenario.__name__}", flush=True)


if __name__ == "__main__":
    main()
