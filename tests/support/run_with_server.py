"""Supply isolated dependencies and optionally a running server to native tests."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile

from tests.support.databases import HOST, start_databases
from tests.support.http import model_config, require, server_config, server_process, wait_for
from tests.support.smtp import tls_inbox


def listener_ready(port, process):
    require(process.poll() is None, f"server exited with code {process.returncode}")
    try:
        with socket.create_connection((HOST, port), timeout=0.5):
            return True
    except OSError:
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--database-only", action="store_true")
    mode.add_argument("--server", type=Path)
    parser.add_argument("--smtp", choices=("trusted", "untrusted"))
    parser.add_argument("--peer", action="store_true", help="start a second instance with the same databases")
    parser.add_argument("--session-idle", type=int)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a test executable is required")
    if args.peer and not args.server:
        parser.error("--peer requires --server")

    with ExitStack() as stack:
        databases = start_databases(stack)
        config = server_config(databases, pool_size=2)
        config["server"].update(host=HOST, io_threads=2, worker_threads=2, business_threads=2,
                                enable_test_routes=True)
        config["auth"]["secure_cookie"] = False
        config["auth"]["allowed_origins"] = ["https://allowed.example.test"]
        if args.session_idle is not None:
            config["auth"]["session_idle_seconds"] = args.session_idle
        # The HTTP framing tests do not invoke a model.
        config["models"] = [model_config("fixture", 1, 5)]
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-native-test-")))
        env = os.environ.copy()
        if args.smtp:
            inbox = stack.enter_context(tls_inbox(root))
            config["auth"]["password_verification_seconds"] = 3
            config["email"].update(code_timeout_seconds=4, resend_interval_seconds=2, max_code_attempts=2)
            config["email"]["smtp"].update(host=HOST, port=inbox.server_address[1],
                                             from_address="sender@example.test")
            if args.smtp == "trusted":
                config["email"]["smtp"]["ca_file"] = str(inbox.certificate)
            env["CHAT_TEST_SMTP_INBOX"] = str(inbox.messages)
        config_path = root / "config.json"
        config_path.write_text(json.dumps(config), encoding="utf-8")
        env["CHAT_TEST_CONFIG"] = str(config_path)
        if args.server:
            port, process, _ = stack.enter_context(server_process(args.server.resolve(), config))
            wait_for("chat HTTP listener", 15, lambda: listener_ready(port, process))
            env["CHAT_TEST_PORT"] = str(port)
            if args.peer:
                peer_port = server_config(databases, pool_size=2)["server"]["port"]
                peer_config = {**config, "server": {**config["server"], "port": peer_port}}
                peer_port, peer, _ = stack.enter_context(server_process(args.server.resolve(), peer_config))
                wait_for("second chat HTTP listener", 15, lambda: listener_ready(peer_port, peer))
                env["CHAT_TEST_PEER_PORT"] = str(peer_port)
        return subprocess.run(args.command, env=env, timeout=120).returncode


if __name__ == "__main__":
    raise SystemExit(main())
