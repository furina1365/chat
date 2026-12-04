#!/usr/bin/env python3
"""Regression tests for MySQL 8.4 idle timeout (4031), pool idle eviction, and killed connections (#122)."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
import runpy
import time
import uuid

import regression_databases


SUITE = runpy.run_path(str(Path(__file__).with_name("test-sse-idle-timeout.py")))
WEBHOOK_SUITE = runpy.run_path(str(Path(__file__).with_name("test-webhook-notifications.py")))
INFRA_SUITE = runpy.run_path(str(Path(__file__).with_name("test-webhook-notifications-infra.py")))

HOST = SUITE["HOST"]
require = SUITE["require"]
wait_for = SUITE["wait_for"]
mock_feishu = WEBHOOK_SUITE["mock_feishu"]
wait_for_server = INFRA_SUITE["wait_for_server"]


def make_config(databases, feishu, *, pool_size=4, idle_timeout_seconds=600):
    cfg = SUITE["server_config"](databases, pool_size=pool_size)
    cfg["server"]["io_threads"] = 1
    cfg["server"]["worker_threads"] = 2
    cfg["server"]["business_threads"] = 4
    cfg["server"]["business_queue_size"] = 32
    cfg["mysql"]["connect_timeout_seconds"] = 3
    cfg["mysql"]["io_timeout_seconds"] = 3
    cfg["mysql"]["acquire_timeout_ms"] = 2000
    cfg["mysql"]["idle_timeout_seconds"] = idle_timeout_seconds
    cfg["auth"]["secure_cookie"] = False
    cfg["auth"]["key_namespace"] += ":mysql-idle:" + uuid.uuid4().hex[:8]
    cfg["notifications"] = {
        "instance": "mysql-idle-test",
        "timeout_ms": 2000,
        "queue_size": 64,
        "critical_cooldown_seconds": 0,
        "warning_cooldown_seconds": 0,
        "summary_interval_seconds": 3600,
        "summary_send_when_empty": False,
        "channels": {
            "critical": {"type": "feishu", "webhook_url": feishu.url("/hook/critical"), "secret": "crit-sec"},
            "warning": {"type": "feishu", "webhook_url": feishu.url("/hook/warning"), "secret": "warn-sec"},
            "summary": {"type": "feishu", "webhook_url": "", "secret": ""},
        },
    }
    return cfg


def mysql_root(databases, sql):
    args = [
        "docker", "exec", "-i", "-e", "MYSQL_PWD", "-e", "MYSQL_TEST_LOGIN_FILE",
        databases.mysql_container,
        "mysql", "--no-defaults", "--protocol=tcp", "-h", HOST, "-P", "3306",
        "-uroot", "-N", "-B",
    ]
    env = {**os.environ, "MYSQL_PWD": databases.mysql_password, "MYSQL_TEST_LOGIN_FILE": os.devnull}
    return regression_databases.command(args, input=sql, env=env)


def db_connection_ids(databases):
    sql = (
        "SELECT ID FROM INFORMATION_SCHEMA.PROCESSLIST "
        f"WHERE DB = '{databases.database}' AND ID <> CONNECTION_ID();"
    )
    out = mysql_root(databases, sql)
    ids = []
    for line in out.splitlines():
        line = line.strip()
        if line.isdigit():
            ids.append(int(line))
    return sorted(ids)


def kill_db_connections(databases):
    for conn_id in db_connection_ids(databases):
        try:
            mysql_root(databases, f"KILL {conn_id};")
        except RuntimeError:
            pass


def register_and_login(port, process):
    client = SUITE["Chat"](port, process)
    username = "idle_" + uuid.uuid4().hex[:16]
    password = "isolated MySQL idle regression password"
    client.api("/api/auth/register", 201, {"username": username, "password": password})
    _, cookie = client.api("/api/auth/login", 200, {"identifier": username, "password": password})
    require(cookie, "login returned no session cookie")
    client.cookie = cookie.split(";", 1)[0]
    return client, username, password


def warm_pool(port, process, client, concurrency=6):
    def hit(_):
        peer = SUITE["Chat"](port, process)
        peer.cookie = client.cookie
        data, _ = peer.api("/api/conversations?limit=10", 200)
        require("items" in data, f"unexpected conversations payload: {data}")

    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        list(pool.map(hit, range(concurrency)))


def check_wait_timeout_4031_recovery(binary, fault_db, feishu):
    """MySQL 8.4 closes idle connections after wait_timeout=2 (sending 4031); server must recover transparently."""
    mysql_root(fault_db, "SET GLOBAL wait_timeout = 2;")
    feishu.clear()
    cfg = make_config(fault_db, feishu, pool_size=4, idle_timeout_seconds=600)
    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        client, username, password = register_and_login(port, process)
        client.api("/api/conversations", 201, {"title": "before-idle-timeout"})
        warm_pool(port, process, client, concurrency=6)

        before_ids = db_connection_ids(fault_db)
        require(len(before_ids) >= 1, f"expected pooled MySQL connections, got {before_ids}")

        # Wait past MySQL wait_timeout=2s so MySQL 8.4 actively disconnects all idle pooled connections with 4031.
        wait_for("MySQL server closes idle pooled connections", 8, lambda: len(db_connection_ids(fault_db)) == 0)
        time.sleep(0.2)

        # Every path (Begin on login, Query on /auth/me, Execute on /conversations, concurrent reads) must succeed immediately.
        relogin = SUITE["Chat"](port, process)
        login_data, cookie = relogin.api("/api/auth/login", 200, {"identifier": username, "password": password})
        require(login_data.get("user", {}).get("username") == username, f"unexpected login response: {login_data}")
        require(cookie, "relogin returned no session cookie")
        relogin.cookie = cookie.split(";", 1)[0]

        me_data, _ = relogin.api("/api/auth/me", 200)
        require(me_data.get("user", {}).get("username") == username, f"unexpected /auth/me response: {me_data}")

        created, _ = relogin.api("/api/conversations", 201, {"title": "after-idle-timeout"})
        require(created.get("conversation", {}).get("id"), f"unexpected create response: {created}")

        warm_pool(port, process, relogin, concurrency=6)
        time.sleep(0.3)
        require(len(feishu.requests()) == 0, f"expected 0 alerts after idle timeout recovery, got: {feishu.requests()!r}")
    print("  PASS wait_timeout=2 (MySQL 8.4 4031) transparent recovery", flush=True)


def check_proactive_idle_eviction(binary, fault_db, feishu):
    """Pool evicts connections older than mysql.idle_timeout_seconds before MySQL wait_timeout fires."""
    mysql_root(fault_db, "SET GLOBAL wait_timeout = 28800;")
    feishu.clear()
    cfg = make_config(fault_db, feishu, pool_size=4, idle_timeout_seconds=1)
    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        client = SUITE["Chat"](port, process)
        client.login()
        warm_pool(port, process, client, concurrency=6)

        before_ids = set(db_connection_ids(fault_db))
        require(len(before_ids) >= 1, f"expected active MySQL connections before idle eviction, got {before_ids}")

        time.sleep(1.4)
        client.api("/api/conversations?limit=10", 200)

        after_ids = set(db_connection_ids(fault_db))
        require(len(after_ids) >= 1, f"expected new MySQL connection after idle eviction, got {after_ids}")
        require(before_ids.isdisjoint(after_ids),
                f"expected expired idle connections {before_ids} to be replaced, still saw {after_ids}")
        time.sleep(0.2)
        require(len(feishu.requests()) == 0, f"unexpected alerts during proactive idle eviction: {feishu.requests()!r}")
    print("  PASS mysql.idle_timeout_seconds proactive eviction", flush=True)


def check_killed_connection_eviction(binary, fault_db, feishu):
    """Server-killed connections (1927/2013) are never returned to the pool."""
    mysql_root(fault_db, "SET GLOBAL wait_timeout = 28800;")
    feishu.clear()
    cfg = make_config(fault_db, feishu, pool_size=1, idle_timeout_seconds=600)
    with SUITE["server_process"](binary, cfg) as (port, process, _):
        wait_for_server(port, process)
        client = SUITE["Chat"](port, process)
        client.login()
        client.api("/api/conversations?limit=10", 200)

        # Case A: killed and idle >= 1s -> pre-use mysql_ping detects and recreates transparently.
        kill_db_connections(fault_db)
        wait_for("killed connection gone", 5, lambda: len(db_connection_ids(fault_db)) == 0)
        time.sleep(1.1)
        client.api("/api/conversations?limit=10", 200)
        require(len(feishu.requests()) == 0, f"expected 0 alerts when ping catches killed conn, got: {feishu.requests()!r}")

        # Case B: killed immediately (< 1s, skipping ping) -> at most one 503, dead conn is evicted, next request succeeds.
        kill_db_connections(fault_db)
        wait_for("killed connection gone immediately", 5, lambda: len(db_connection_ids(fault_db)) == 0)
        status, _, _ = INFRA_SUITE["http_json"](
            port, "GET", "/api/conversations?limit=10",
            headers={"Cookie": client.cookie},
        )
        require(status in (200, 503), f"unexpected status on immediate killed conn: {status}")
        # Next request MUST succeed (no dead connection returned to pool).
        client.api("/api/conversations?limit=10", 200)
    print("  PASS server-killed connection eviction (no zombie returned to pool)", flush=True)


def run_for_binary(label, binary, databases):
    print(f"=== Testing {label}: {binary} ===", flush=True)
    with ExitStack() as stack:
        fault_db = regression_databases.start_fault_mysql(stack, databases)
        feishu = stack.enter_context(mock_feishu())
        check_wait_timeout_4031_recovery(binary, fault_db, feishu)
        check_proactive_idle_eviction(binary, fault_db, feishu)
        check_killed_connection_eviction(binary, fault_db, feishu)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", help="path to reactor server binary")
    parser.add_argument("--proactor", help="path to proactor server binary")
    parser.add_argument("--binary", help="path to a single server binary")
    args = parser.parse_args()

    targets = []
    if args.binary:
        targets.append(("binary", Path(args.binary).resolve()))
    if args.reactor:
        targets.append(("reactor", Path(args.reactor).resolve()))
    if args.proactor:
        targets.append(("proactor", Path(args.proactor).resolve()))
    if not targets:
        default_bin = Path(__file__).resolve().parents[1] / "build" / "server"
        targets.append(("default", default_bin))

    for _, binary in targets:
        require(binary.is_file() and os.access(binary, os.X_OK), f"missing executable server binary: {binary}")

    with ExitStack() as stack:
        databases = regression_databases.start_databases(stack)
        for label, binary in targets:
            run_for_binary(label, binary, databases)

    print("PASS all MySQL idle timeout / 4031 regression tests", flush=True)


if __name__ == "__main__":
    main()
