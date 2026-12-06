from http.server import BaseHTTPRequestHandler
import json
from urllib.parse import parse_qs
import uuid
from tests.support import registration as REGISTRATION
from tests.support import http as SSE
from tests.support import quota as QUOTA
HOST = SSE.HOST


class Siteverify(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
        if self.path != "/turnstile/v0/siteverify" or form.get("secret") != [REGISTRATION.SECRET]:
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
            "hostname": "nested." + REGISTRATION.HOSTNAME if token == "login-wrong-host" else REGISTRATION.HOSTNAME,
            "action": action if action in ("register", "login", "admin_login") else "chat_credential",
        }
        self.send_response(503 if token in ("unavailable", "login-unavailable") else 200)
        self.end_headers()
        self.wfile.write(json.dumps(data).encode())


class ControlledSiteverify(Siteverify):
    """Expose test-only observations and actions beside the loopback Siteverify endpoint."""

    def do_POST(self):
        if self.path != "/fixture":
            super().do_POST()
            return
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        try:
            result = self.server.control(request)
            status = 200
        except Exception as error:
            result = {"error": str(error)}
            status = 500
        encoded = json.dumps(result).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)


def configuration(databases, model, *, enabled=True, ttl=30, uses=2):
    config = REGISTRATION.enabled_config(databases)
    config["auth"]["turnstile"].update(enabled=enabled, chat={
        "credential_ttl_seconds": ttl, "credential_max_generations": uses,
    })
    config["server"].update(business_threads=4, worker_threads=2)
    config["models"] = [SSE.model_config("deepseek-flash", model.server_port, 10)]
    config["models"][0]["provider"] = "deepseek"
    return config


def sign_in(client, *, username=None):
    password = REGISTRATION.PASSWORD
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


def question(client, content):
    return QUOTA.question(client, content)
