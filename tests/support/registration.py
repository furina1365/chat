from contextlib import contextmanager
import threading
import uuid
from tests.support import http as sse


PASSWORD = "isolated registration regression password"


SITE_KEY = "fixture-site-key"


SECRET = "fixture-secret-key"


HOSTNAME = "chat.example.test"


@contextmanager
def fixture(server):
    with server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def server_config(databases):
    config = sse.server_config(databases, pool_size=4)
    config["server"].update(io_threads=2, business_threads=1)
    config["auth"]["key_namespace"] += ":turnstile-test:" + uuid.uuid4().hex
    return config


def chat_ready(port, process):
    client = sse.Chat(port, process)

    def probe():
        if process.poll() is not None:
            raise AssertionError(f"server exited at startup with status {process.returncode}")
        try:
            client.api("/api/auth/config", 200)
            return True
        except OSError:
            return False

    sse.wait_for("chat server", 10, probe)
    return client


def registration():
    return {"username": "turnstile_" + uuid.uuid4().hex[:14], "password": PASSWORD}


def enabled_config(databases):
    config = server_config(databases)
    config["auth"]["turnstile"] = {
        "enabled": True,
        "site_key": SITE_KEY,
        "secret_key": SECRET,
        "expected_hostnames": [HOSTNAME],
        "timeout_ms": 2500,
    }
    return config


def assert_signed_in(client, body, email_delivery):
    data, cookie = client.api("/api/auth/register", 201, body)
    assert data["user"]["username"] == body["username"] and data["user"]["email"] is None, data
    assert data["email_delivery"] == email_delivery, data
    assert cookie and all(flag in cookie for flag in ("HttpOnly", "SameSite=Lax", "Path=/")), cookie
    client.cookie = cookie.split(";", 1)[0]
    session, _ = client.api("/api/auth/me", 200)
    assert session == {"user": data["user"], "session_id": data["session_id"]}, session


def login_body(username):
    return {"identifier": username, "password": PASSWORD, "turnstile_token": "login-" + uuid.uuid4().hex}


def assert_registration_error(client, body, status, code):
    data, _ = client.api("/api/auth/register", status, body)
    assert data["code"] == code, data


def assert_rejected(client, body, status, code):
    assert_registration_error(client, body, status, code)
    client.api("/api/auth/login", 401, login_body(body["username"]))
