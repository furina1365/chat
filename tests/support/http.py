from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time
import uuid
from tests.support.databases import HOST, MYSQL_USER, start_databases as start_databases


ROOT = Path(__file__).resolve().parents[2]


IDLE_SECONDS = 60


MODEL_TIMEOUT_SECONDS = 3


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def wait_for(description, seconds, probe):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = probe()
        if result:
            return result
        time.sleep(0.1)
    raise AssertionError(f"timed out waiting for {description}")


def server_config(databases, *, pool_size):
    with socket.socket() as reservation:
        reservation.bind((HOST, 0))
        port = reservation.getsockname()[1]
    config = json.loads((ROOT / "config.json.example").read_text())
    config["server"]["port"] = port
    config["mysql"].update(
        host=HOST, port=databases.mysql_port, database=databases.database,
        username=MYSQL_USER, password=databases.mysql_password, pool_size=pool_size,
    )
    config["redis"].update(
        host=HOST, port=databases.redis_port, pool_size=pool_size,
        username=databases.redis_username, password=databases.redis_password,
    )
    config["auth"].update(key_namespace=f"{databases.namespace}:auth",
                          session_namespace=f"{databases.namespace}:session")
    config["email"]["key_namespace"] = f"{databases.namespace}:email"
    return config


@contextmanager
def server_process(binary, config, *, env=None, serve_frontend=False):
    with tempfile.TemporaryDirectory(prefix="chat-test-") as directory, tempfile.TemporaryFile(mode="w+t") as log:
        root = Path(directory)
        (root / "config.json").write_text(json.dumps(config))
        if serve_frontend:
            (root / "frontend").symlink_to(ROOT / "frontend", target_is_directory=True)
        process = subprocess.Popen([binary], cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            yield config["server"]["port"], process, log
        except Exception as error:
            log.seek(0)
            raise RuntimeError(f"{error}\n{log.read()}") from error
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


class Chat:
    def __init__(self, port, process):
        self.port = port
        self.process = process
        self.cookie = ""

    def api(self, path, expected, body=None):
        headers = {"X-Chat-Request": "1", "Cookie": self.cookie}
        method = "GET" if body is None else "POST"
        payload = None
        if body is not None:
            headers["Content-Type"] = "application/json"
            payload = json.dumps(body)
        client = http.client.HTTPConnection(HOST, self.port, timeout=5)
        try:
            client.request(method, path, payload, headers)
            response = client.getresponse()
            data = response.read()
            require(response.status == expected, f"{method} {path}: HTTP {response.status}: {data[:500]!r}")
            return json.loads(data), response.getheader("Set-Cookie")
        finally:
            client.close()

    def login(self):
        username = "sse_" + uuid.uuid4().hex[:16]
        password = "isolated SSE regression password"
        self.api("/api/auth/register", 201, {"username": username, "password": password})
        _, cookie = self.api("/api/auth/login", 200, {"identifier": username, "password": password})
        require(cookie, "login returned no session cookie")
        self.cookie = cookie.split(";", 1)[0]

    @contextmanager
    def stream(self, case, receive_buffer=None, *, model="long-timeout"):
        data, _ = self.api("/api/conversations", 201, {"title": case})
        conversation = data["conversation"]["id"]
        body = json.dumps({
            "conversation_id": conversation,
            "request_id": uuid.uuid4().hex,
            "provider": "local-test",
            "model": model,
            "stream": True,
            "content": case,
        }).encode()
        request = (
            f"POST /api/chat HTTP/1.1\r\nHost: {HOST}:{self.port}\r\n"
            f"Cookie: {self.cookie}\r\nX-Chat-Request: 1\r\nContent-Type: application/json\r\n"
            f"Content-Length: {len(body)}\r\n\r\n"
        ).encode() + body
        with socket.socket() as peer:
            if receive_buffer is not None:
                peer.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, receive_buffer)
            peer.settimeout(10)
            peer.connect((HOST, self.port))
            started = time.monotonic()
            peer.sendall(request)
            with peer.makefile("rb") as wire:
                status = wire.readline(8193)
                headers = http.client.parse_headers(wire)
                require(status.startswith(b"HTTP/1.1 200 ") and
                        headers.get("Transfer-Encoding", "").lower() == "chunked" and
                        headers.get("Content-Type", "").startswith("text/event-stream"),
                        f"{case}: expected HTTP 200 with chunked SSE, got {status!r} {headers}")
                yield conversation, peer, wire, started


def model_config(name, port, timeout):
    return {
        "provider": "local-test", "model": name, "api": "openai-completions",
        "base_url": f"http://{HOST}:{port}/v1",
        "api_key": "local-sse-regression", "timeout_ms": timeout * 1000,
        "max_response_bytes": 16 * 1024 * 1024,
    }


@contextmanager
def chat_server(binary, model, databases, *, server_options=None, model_options=None, models=None,
                namespace=None, serve_frontend=False):
    config = server_config(databases, pool_size=4)
    config["server"].update(host=HOST, io_threads=2, worker_threads=6, business_threads=2)
    if server_options:
        config["server"].update(server_options)
    namespace = namespace or f"{databases.namespace}:sse:{uuid.uuid4().hex}"
    config["auth"].update(secure_cookie=False, key_namespace=f"{namespace}:auth",
                          session_namespace=f"{namespace}:session")
    config["models"] = models if models is not None else [
        {**model_config(name, model.server_port, timeout), **(model_options or {})}
        for name, timeout in [("long-timeout", IDLE_SECONDS + 25), ("short-timeout", MODEL_TIMEOUT_SECONDS)]
    ]
    env = os.environ.copy()
    # libcurl prefers the lowercase variable when both are set.
    excluded = env.get("no_proxy") or env.get("NO_PROXY")
    if excluded != "*":
        excluded = f"{HOST},{excluded}" if excluded else HOST
    env["no_proxy"] = env["NO_PROXY"] = excluded

    with server_process(binary, config, env=env, serve_frontend=serve_frontend) as (port, process, _):
        def ready():
            require(process.poll() is None, f"server exited with code {process.returncode}")
            try:
                with socket.create_connection((HOST, port), timeout=0.5):
                    return True
            except OSError:
                return False

        wait_for("chat HTTP listener", 15, ready)
        chat = Chat(port, process)
        chat.login()
        yield chat


def chunk_payloads(wire):
    while True:
        line = wire.readline(8193)
        size = line[:-2].split(b";", 1)[0]
        require(line.endswith(b"\r\n") and re.fullmatch(rb"[0-9a-fA-F]+", size),
                "missing or malformed HTTP chunk size line")
        remaining = int(size, 16)
        if not remaining:
            # The zero chunk may carry trailers, but always ends with a blank CRLF line.
            while True:
                trailer = wire.readline(8193)
                if trailer == b"\r\n":
                    return
                require(trailer.endswith(b"\r\n") and b":" in trailer,
                        "incomplete or malformed final HTTP chunk")
        while remaining:
            payload = wire.read1(min(remaining, 4096))
            require(payload, "truncated HTTP chunk payload")
            remaining -= len(payload)
            yield payload
        require(wire.read(2) == b"\r\n", "missing HTTP chunk payload delimiter")


def frames(wire, started):
    fields = {}
    pending = b""
    for data in chunk_payloads(wire):
        require(time.monotonic() - started < IDLE_SECONDS + 15, "SSE did not finish within the test window")
        pending += data
        while b"\n" in pending:
            raw, pending = pending.split(b"\n", 1)
            line = raw.decode().rstrip("\r")
            if not line and fields:
                yield time.monotonic() - started, fields
                fields = {}
            elif line.startswith(":"):
                fields["comment"] = line[1:].strip()
            elif ":" in line:
                name, value = line.split(":", 1)
                fields[name] = value.strip()
    require(not pending and not fields, "SSE ended mid-event")


def server_tcp_socket(pid, server_port, client_port):
    # Match the accepted loopback connection in /proc/net/tcp by its endpoints.
    address = int.from_bytes(socket.inet_aton(HOST), sys.byteorder)
    local, peer = f"{address:08X}:{server_port:04X}", f"{address:08X}:{client_port:04X}"
    for row in Path(f"/proc/{pid}/net/tcp").read_text().splitlines()[1:]:
        fields = row.split()
        if fields[1] == local and fields[2] == peer:
            pending = int(fields[4].split(":")[0], 16)
            zero_window = fields[5].startswith("04:")
            return int(fields[9]), pending, zero_window
    return None
