"""Run the MySQL idle recovery suite with a private MySQL 8.4 instance."""

import argparse
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import os
from pathlib import Path

from tests.notify.webhook_fixture import NativeFixture, WebhookControl
from tests.support import gtest, http
from tests.support.databases import command, start_databases, start_fault_mysql
from tests.support.notify import mock_feishu
from tests.support.registration import fixture


class MySqlIdleFixture(NativeFixture):
    def mysql_root(self, sql):
        env = {**os.environ, "MYSQL_PWD": self.databases.mysql_password, "MYSQL_TEST_LOGIN_FILE": os.devnull}
        return command([
            "docker", "exec", "-i", "-e", "MYSQL_PWD", "-e", "MYSQL_TEST_LOGIN_FILE",
            self.databases.mysql_container, "mysql", "--no-defaults", "--protocol=tcp",
            "-h", http.HOST, "-P", "3306", "-uroot", "-N", "-B",
        ], input=sql, env=env)

    def configuration(self, request):
        self.mysql_root(f"SET GLOBAL wait_timeout = {int(request['wait_timeout'])};")
        config = super().configuration(request)
        config["mysql"].update(
            pool_size=int(request["pool_size"]), idle_timeout_seconds=int(request["idle_timeout"]),
            connect_timeout_seconds=3, io_timeout_seconds=3, acquire_timeout_ms=2000,
        )
        return config

    def connection_ids(self):
        rows = self.mysql_root(
            "SELECT ID FROM INFORMATION_SCHEMA.PROCESSLIST "
            f"WHERE DB = '{self.databases.database}' AND ID <> CONNECTION_ID() ORDER BY ID;"
        )
        return [int(row) for row in rows.splitlines()]

    def execute(self, request):
        action = request["action"]
        if action == "connections":
            return self.connection_ids()
        if action == "kill_connections":
            ids = self.connection_ids()
            if not ids:
                raise AssertionError("No pooled MySQL connections to kill")
            self.mysql_root("".join(f"KILL {connection};\n" for connection in ids))
            return ids
        return super().execute(request)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("tests", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        databases = start_fault_mysql(stack, start_databases(stack))
        feishu = stack.enter_context(mock_feishu())
        control = stack.enter_context(fixture(ThreadingHTTPServer((http.HOST, 0), WebhookControl)))
        control.control = MySqlIdleFixture(args.server.resolve(), databases, feishu)
        stack.callback(control.control.close)
        env = {
            **os.environ,
            "CHAT_TEST_NOTIFY_CONTROL_PORT": str(control.server_port),
            "CHAT_TEST_NOTIFY_FEISHU_PORT": str(feishu.port),
        }
        return gtest.run([args.tests.resolve()], env=env, timeout=70).returncode


if __name__ == "__main__":
    raise SystemExit(main())
