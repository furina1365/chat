"""Run browser origin and cookie checks through a private Nginx proxy."""

import argparse
from contextlib import ExitStack, contextmanager
import json
from pathlib import Path
import subprocess
import tempfile

from tests.support.databases import HOST, start_databases
from tests.support.http import model_config, reserved_server_port, server_config, server_process, wait_for_listener


@contextmanager
def proxy(nginx, root, http_port, https_port, http_backend, https_backend, *, release_ports):
    certificate = root / "certificate.pem"
    key = root / "key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-noenc",
         "-days", "1", "-subj", "/CN=chat.example.test", "-addext", "subjectAltName=DNS:chat.example.test",
         "-out", certificate, "-keyout", key],
        check=True, capture_output=True, timeout=15,
    )
    config = root / "nginx.conf"
    servers = []
    for listener, backend in ((f"{http_port}", http_backend), (f"{https_port} ssl", https_backend)):
        servers.append(f"""
        server {{
          listen {HOST}:{listener};
          ssl_certificate "{certificate}";
          ssl_certificate_key "{key}";
          location / {{
            proxy_pass http://{HOST}:{backend};
            proxy_http_version 1.1;
            proxy_set_header Host {HOST}:{backend};
            proxy_set_header Connection "";
            proxy_buffering off;
          }}
        }}
        """)
    config.write_text(f"""
      daemon off;
      pid "{root / 'nginx.pid'}";
      error_log stderr warn;
      events {{}}
      http {{
        log_format fixture escape=json
          '{{"method":"$request_method","uri":"$uri","status":$status,'
          '"origin":"$http_origin","allow_origin":"$sent_http_access_control_allow_origin"}}';
        access_log "{root / 'access.log'}" fixture;
        client_body_temp_path "{root / 'client'}";
        proxy_temp_path "{root / 'proxy'}";
        fastcgi_temp_path "{root / 'fastcgi'}";
        uwsgi_temp_path "{root / 'uwsgi'}";
        scgi_temp_path "{root / 'scgi'}";
        {''.join(servers)}
      }}
    """, encoding="utf-8")
    with tempfile.TemporaryFile(mode="w+t") as log:
        release_ports()
        with subprocess.Popen([nginx, "-p", str(root), "-c", str(config)], stdout=log,
                              stderr=subprocess.STDOUT) as child:
            try:
                wait_for_listener(http_port, child)
                yield
            except Exception as error:
                log.seek(0)
                raise RuntimeError(f"{error}\n{log.read()}") from error
            finally:
                if child.poll() is None:
                    child.terminate()
                    try:
                        child.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        child.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--chromium", type=Path, required=True)
    parser.add_argument("--nginx", type=Path, required=True)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_databases(stack)
        reserved_ports = stack.enter_context(ExitStack())
        http_port = reserved_ports.enter_context(reserved_server_port())
        https_port = reserved_ports.enter_context(reserved_server_port())
        allowed_origin = f"https://allowed.example.test:{https_port}"
        ports = []
        for secure in (False, True):
            config = server_config(databases, pool_size=2)
            config["server"].update(io_threads=2, worker_threads=2, business_threads=2)
            config["auth"].update(secure_cookie=secure, allowed_origins=[allowed_origin] if secure else [])
            config["models"] = [model_config("origin-fixture", 1, 5)]
            port, child, _ = stack.enter_context(server_process(args.server.resolve(), config, serve_frontend=True))
            wait_for_listener(port, child)
            ports.append(port)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-nginx-browser-")))
        stack.enter_context(proxy(args.nginx.resolve(), root, http_port, https_port, *ports,
                                  release_ports=reserved_ports.close))
        subprocess.run(["node", Path(__file__).with_name("proxy-origin-browser.cjs"), args.chromium,
                        str(http_port), str(https_port)], check=True, timeout=60)
        observed = [json.loads(line) for line in (root / "access.log").read_text().splitlines()]
        preflights = {(row["origin"], row["status"], row["allow_origin"]) for row in observed
                      if row["method"] == "OPTIONS" and row["uri"] == "/api/auth/login"}
        expected = {(f"https://{host}:{https_port}", 403, "") for host in ("other.example.test", "outside.test")}
        if not expected.issubset(preflights):
            raise AssertionError(f"expected both origins to be rejected through Nginx, got {preflights}")
        if not any(row["method"] == "OPTIONS" and row["uri"] == "/api/conversations"
                   and row["origin"] == allowed_origin and row["status"] == 204
                   and row["allow_origin"] == allowed_origin for row in observed):
            raise AssertionError("the allowlisted origin did not receive its credentialed preflight response")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
