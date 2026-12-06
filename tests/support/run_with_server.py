"""Supply isolated dependencies and optionally a running server to native tests."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import tempfile

from tests.support import admin, gtest
from tests.support.databases import HOST, start_databases
from tests.support.http import model_config, server_config, server_process, wait_for_listener
from tests.support.smtp import tls_inbox


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--database-only", action="store_true")
    mode.add_argument("--server", type=Path)
    parser.add_argument("--smtp", choices=("trusted", "untrusted", "starttls", "ipv6"))
    parser.add_argument("--peer", action="store_true", help="start a second instance with the same databases")
    parser.add_argument("--admin", action="store_true", help="configure an isolated administrator password")
    parser.add_argument("--session-idle", type=int)
    parser.add_argument("--login-window", type=int)
    parser.add_argument("--default-library-storage", action="store_true")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a test executable is required")
    if args.peer and not args.server:
        parser.error("--peer requires --server")

    with ExitStack() as stack:
        databases = start_databases(stack)
        config = server_config(databases, pool_size=2)
        if args.default_library_storage:
            config.get("library", {}).pop("storage_dir", None)
        config["server"].update(host=HOST, io_threads=2, worker_threads=2, business_threads=2,
                                enable_test_routes=True)
        config["auth"]["secure_cookie"] = False
        config["auth"]["allowed_origins"] = ["https://allowed.example.test"]
        if args.session_idle is not None:
            config["auth"]["session_idle_seconds"] = args.session_idle
        if args.login_window is not None:
            config["auth"].update(login_attempts=2, login_window_seconds=args.login_window)
        # The HTTP framing tests do not invoke a model.
        config["models"] = [model_config("fixture", 1, 5)]
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-native-test-")))
        env = os.environ.copy()
        server_env = env.copy()
        if args.admin:
            config["auth"].update(admin_password_hash=admin.password_hash(), login_attempts=30)
            env["CHAT_TEST_ADMIN_PASSWORD"] = admin.PASSWORD
        if args.smtp:
            starttls = args.smtp == "starttls"
            smtp_host = "::1" if args.smtp == "ipv6" else HOST
            if args.smtp == "ipv6":
                local_exceptions = ",".join(filter(None, (
                    env.get("no_proxy"), env.get("NO_PROXY"), HOST, "::1", "localhost")))
                server_env.update(no_proxy=local_exceptions, NO_PROXY=local_exceptions)
            credentials = ("fixture-smtp", secrets.token_hex(16)) if args.smtp != "untrusted" else None
            inbox = stack.enter_context(tls_inbox(root, credentials, starttls=starttls, host=smtp_host))
            config["auth"]["password_verification_seconds"] = 3
            config["email"].update(code_timeout_seconds=4, resend_interval_seconds=2, max_code_attempts=2)
            config["email"]["smtp"].update(host=smtp_host, port=inbox.server_address[1],
                                             from_address="sender@example.test", security="starttls" if starttls else "tls")
            if credentials:
                config["email"]["smtp"].update(ca_file=str(inbox.certificate), from_name="聊天助手",
                                                 username=credentials[0], password=credentials[1])
            env["CHAT_TEST_SMTP_INBOX"] = str(inbox.messages)
        config_path = root / "config.json"
        config_path.write_text(json.dumps(config), encoding="utf-8")
        env["CHAT_TEST_CONFIG"] = str(config_path)
        if args.server:
            port, process, _ = stack.enter_context(server_process(args.server.resolve(), config, env=server_env))
            wait_for_listener(port, process)
            env["CHAT_TEST_PORT"] = str(port)
            env["CHAT_TEST_SERVER_PID"] = str(process.pid)
            if args.peer:
                peer_port, peer, _ = stack.enter_context(server_process(args.server.resolve(), config, env=server_env))
                wait_for_listener(peer_port, peer)
                env["CHAT_TEST_PEER_PORT"] = str(peer_port)
        gtest.run(args.command, env=env, timeout=120, check=True)
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
