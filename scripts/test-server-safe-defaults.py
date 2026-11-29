#!/usr/bin/env python3
"""Check listener and test route configuration on live chat servers."""

import argparse
from contextlib import ExitStack, contextmanager
import http.client
import json
from pathlib import Path
import runpy
import socket
import subprocess
import tempfile


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
ROOT = SUITE["ROOT"]
HOST = SUITE["HOST"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]


def request(host, port, method, path, body=None):
    client = http.client.HTTPConnection(host, port, timeout=5)
    try:
        client.request(method, path, body)
        response = client.getresponse()
        return response.status, response.getheader("Content-Type"), response.read()
    finally:
        client.close()


@contextmanager
def server(binary, database_ports, **server_options):
    mysql_port, redis_port = database_ports
    with tempfile.TemporaryDirectory(prefix="chat-safe-defaults-") as directory, tempfile.TemporaryFile(mode="w+t") as log:
        root = Path(directory)
        with socket.socket() as reservation:
            reservation.bind((HOST, 0))
            port = reservation.getsockname()[1]
        config = json.loads((ROOT / "config.json.example").read_text())
        config["server"] = {"port": port, "io_threads": 1, **server_options}
        config["mysql"].update(
            port=mysql_port, database="sse_test", username="sse_test", password=SUITE["DB_PASSWORD"], pool_size=2,
        )
        config["redis"].update(port=redis_port, pool_size=2)
        (root / "config.json").write_text(json.dumps(config))
        (root / "frontend").symlink_to(ROOT / "frontend", target_is_directory=True)
        process = subprocess.Popen([binary], cwd=root, stdout=log, stderr=subprocess.STDOUT)
        try:
            yield port, process, log
        except Exception as error:
            log.seek(0)
            raise AssertionError(f"{error}\n{log.read()}") from error
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def wait_for_http(host, port, process):
    def ready():
        require(process.poll() is None, f"server exited with code {process.returncode}")
        try:
            return request(host, port, "GET", "/")
        except OSError:
            return None

    status, content_type, _ = wait_for(f"HTTP at {host}:{port}", 15, ready)
    require(status == 200 and content_type == "text/html; charset=utf-8", f"GET /: HTTP {status} {content_type}")


def check_listener(binary, database_ports):
    for host, expected, access_host in ((None, HOST, HOST), ("0.0.0.0", "0.0.0.0", "127.0.0.2")):
        options = {} if host is None else {"host": host}
        with server(binary, database_ports, **options) as (port, process, _):
            wait_for_http(access_host, port, process)
            output = subprocess.check_output(["ss", "-H", "-ltn", "sport", "=", f":{port}"], text=True, timeout=5)
            endpoints = [line.split()[3] for line in output.splitlines()]
            require(endpoints == [f"{expected}:{port}"], f"expected {expected}:{port}, found {endpoints}")


def check_routes_disabled(binary, database_ports, **options):
    with server(binary, database_ports, **options) as (port, process, _):
        wait_for_http(HOST, port, process)
        for method, path, body, status in (("GET", "/api/hello", None, 404), ("POST", "/api/echo", b"echo", 405)):
            missing = request(HOST, port, method, "/api/unmatched", body)
            response = request(HOST, port, method, path, body)
            require(response == missing and response[0] == status,
                    f"{method} {path} should return the HTTP {status} fallback, got {response!r}")


def check_routes_enabled(binary, database_ports):
    with server(binary, database_ports, enable_test_routes=True) as (port, process, _):
        wait_for_http(HOST, port, process)
        hello = request(HOST, port, "GET", "/api/hello")
        require(hello == (200, "text/plain; charset=utf-8", b"Hello from C++ HTTP server\n"), f"GET /api/hello: {hello!r}")
        body = "你好，echo\n第二行\n".encode()
        echo = request(HOST, port, "POST", "/api/echo", body)
        require(echo == (200, "text/plain; charset=utf-8", body), f"POST /api/echo: {echo!r}")


def check_invalid_switch(binary, database_ports):
    with server(binary, database_ports, enable_test_routes="true") as (_, process, log):
        exit_code = process.wait(timeout=5)
        log.seek(0)
        output = log.read()
        require(exit_code == 1 and "server.enable_test_routes must be a boolean" in output,
                f"invalid switch should fail boolean validation, got exit code {exit_code}: {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for backend in ("reactor", "proactor"):
        parser.add_argument(f"--{backend}", type=Path, required=True, help=f"path to the {backend} server")
    args = parser.parse_args()
    servers = {backend: getattr(args, backend).resolve() for backend in ("reactor", "proactor")}
    for backend, binary in servers.items():
        actual = subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip()
        require(actual == backend, f"expected a {backend} server, got {actual}")
    with ExitStack() as stack:
        database_ports = SUITE["start_databases"](stack)
        for backend, binary in servers.items():
            check_listener(binary, database_ports)
            print(f"PASS {backend}/listener", flush=True)
            check_routes_disabled(binary, database_ports)
            print(f"PASS {backend}/test routes omitted", flush=True)
            check_routes_disabled(binary, database_ports, enable_test_routes=False)
            print(f"PASS {backend}/test routes false", flush=True)
            check_routes_enabled(binary, database_ports)
            print(f"PASS {backend}/test routes true", flush=True)
            check_invalid_switch(binary, database_ports)
            print(f"PASS {backend}/test routes invalid type", flush=True)


if __name__ == "__main__":
    main()
