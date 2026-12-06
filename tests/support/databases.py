"""Isolated test data on local MySQL/Redis or a reusable Docker pair."""

import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass, field, replace
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from typing import Callable
import uuid


HOST = "127.0.0.1"
SCHEMA = Path(__file__).resolve().parents[2] / "backend/db/schema.sql"
MYSQL_USER = "chat_regression"
MYSQL_PASSWORD = "chat-regression-only"
OWNER_LABEL = "io.github.furina1365.chat.regression"
DOCKER_OWNER = f"{os.getuid() if hasattr(os, 'getuid') else 0}-v1"
MYSQL_CONTAINER = f"chat-regression-mysql-{DOCKER_OWNER}"
REDIS_CONTAINER = f"chat-regression-redis-{DOCKER_OWNER}"


def command(args, *, input=None, env=None, timeout=10):
    try:
        result = subprocess.run(args, input=input, env=env, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f"{args[0]} timed out after {timeout}s") from None
    except OSError as error:
        raise RuntimeError(f"{args[0]}: {error}") from None
    if result.returncode:
        operation = f"docker {args[1]}" if args[0] == "docker" else args[0]
        raise RuntimeError(f"{operation}: {result.stderr.strip() or result.stdout.strip()}")
    return result.stdout.strip()


def docker(*args, **kwargs):
    return command(["docker", *args], **kwargs)


def wait_until_ready(description, probe, timeout):
    deadline = time.monotonic() + timeout
    while True:
        try:
            return probe()
        except RuntimeError as error:
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{description}: {error}") from None
            time.sleep(0.25)


@dataclass(frozen=True)
class Databases:
    mysql_port: int
    redis_port: int
    mysql_password: str = field(repr=False)
    mysql_container: str = ""
    redis_container: str = ""
    redis_username: str = ""
    redis_password: str = field(default="", repr=False)
    redis_acl_credentials: dict = field(default_factory=dict, repr=False)
    run_id: str = field(default_factory=lambda: uuid.uuid4().hex)

    @property
    def database(self):
        return f"chatregression_{self.run_id}"

    @property
    def namespace(self):
        return f"chat-regression:{self.run_id}"

    def mysql(self, sql, *, use_database=True):
        args = ["mysql", "--no-defaults", "--protocol=tcp",
                "-h", HOST, "-P", str(3306 if self.mysql_container else self.mysql_port),
                "-u", MYSQL_USER, "--connect-timeout=2", "--batch", "--skip-column-names"]
        if use_database:
            args.append(self.database)
        env = {**os.environ, "MYSQL_PWD": self.mysql_password, "MYSQL_TEST_LOGIN_FILE": os.devnull}
        if self.mysql_container:
            args = ["docker", "exec", "-i", "-e", "MYSQL_PWD", "-e", "MYSQL_TEST_LOGIN_FILE", self.mysql_container, *args]
        return command(args, input=sql, env=env)

    def _redis(self, *args):
        try:
            with socket.create_connection((HOST, self.redis_port), timeout=3) as connection, connection.makefile("rb") as reply:
                if self.redis_password:
                    auth = ("AUTH", self.redis_username, self.redis_password) if self.redis_username else ("AUTH", self.redis_password)
                    send_redis_command(connection, reply, *auth)
                return send_redis_command(connection, reply, *args)
        except (OSError, ValueError) as error:
            raise RuntimeError(f"Redis on {HOST}:{self.redis_port}: {error}") from None

    def redis(self, *args):
        response = self._redis(*args)
        if response is None:
            return ""
        return response.decode() if isinstance(response, bytes) else str(response)

    @contextmanager
    def redis_acl_user(self):
        """Give a fault test a user whose ACL it can change during a request."""
        username = f"chat_regression_{self.run_id}"
        password = uuid.uuid4().hex
        self.redis("ACL", "DELUSER", username)
        self.redis("ACL", "SETUSER", username, "on", f">{password}",
                   f"~{self.namespace}:*", "+@all", "-@admin", "-@dangerous")
        try:
            yield {"username": username, "password": password}
        finally:
            self.redis("ACL", "DELUSER", username)

    def prepare(self, stack, *, redis_acl=False, drop_mysql=True):
        # Probe the commands needed for Redis isolation before creating the SQL schema.
        self.redis("PING")
        probe = f"{self.namespace}:probe"
        self.redis("SET", probe, "1", "EX", "30")
        try:
            self._redis("SCAN", "0", "MATCH", probe, "COUNT", "100")
        finally:
            self.redis("UNLINK", probe)
        self.mysql(f"CREATE DATABASE `{self.database}`;", use_database=False)
        if drop_mysql:
            stack.callback(self.mysql, f"DROP DATABASE `{self.database}`;", use_database=False)
        self.mysql(SCHEMA.read_text())
        stack.callback(self.delete_redis_keys)
        if redis_acl:
            return replace(self, redis_acl_credentials=stack.enter_context(self.redis_acl_user()))
        return self

    def delete_redis_keys(self):
        cursor = b"0"
        while True:
            cursor, keys = self._redis("SCAN", cursor, "MATCH", f"{self.namespace}:*", "COUNT", "100")
            if keys:
                self._redis("UNLINK", *keys)
            if cursor == b"0":
                break


def send_redis_command(connection, reply, *args):
    fields = [arg.encode() if isinstance(arg, str) else arg for arg in args]
    wire = [f"*{len(fields)}\r\n".encode()]
    for argument in fields:
        wire.extend((f"${len(argument)}\r\n".encode(), argument, b"\r\n"))
    connection.sendall(b"".join(wire))
    return read_redis_reply(reply)


def read_redis_reply(reply):
    header = reply.readline()
    if not header.endswith(b"\r\n"):
        raise RuntimeError("incomplete Redis reply")
    kind, value = header[:1], header[1:-2]
    if kind == b"+":
        return value
    if kind == b"-":
        raise RuntimeError(f"Redis: {value.decode(errors='replace')}")
    if kind == b":":
        return int(value)
    if kind == b"$":
        size = int(value)
        if size == -1:
            return None
        payload = reply.read(size + 2)
        if len(payload) != size + 2 or not payload.endswith(b"\r\n"):
            raise RuntimeError("incomplete Redis bulk reply")
        return payload[:-2]
    if kind == b"*":
        return [read_redis_reply(reply) for _ in range(int(value))]
    raise RuntimeError(f"unexpected Redis reply type {kind!r}")


def read_redis_reply_wire(stream):
    """Read one RESP2 reply while preserving the bytes for a proxy client."""
    header = stream.readline()
    if header.startswith(b"$"):
        size = int(header[1:])
        return header + (stream.read(size + 2) if size >= 0 else b"")
    if header.startswith(b"*"):
        return header + b"".join(read_redis_reply_wire(stream) for _ in range(int(header[1:])))
    return header


@contextmanager
def docker_lock(name, *, exclusive=False, blocking=True):
    try:
        import fcntl
    except ImportError:
        raise RuntimeError("Docker regressions require POSIX file locking") from None
    operation = fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH
    if not blocking:
        operation |= fcntl.LOCK_NB
    directory = Path.home() / ".cache" / "chat-regression"
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (directory / f"{DOCKER_OWNER}-{name}.lock").open("a") as handle:
        fcntl.flock(handle, operation)
        yield


def owned_container(name):
    ids = docker("container", "ls", "-aq", "--no-trunc", "--filter", f"name=^/{name}$")
    if not ids:
        return None
    container, = json.loads(docker("container", "inspect", ids))
    if (container["Config"].get("Labels") or {}).get(OWNER_LABEL) != DOCKER_OWNER:
        raise RuntimeError(f"Docker container {name} has an unexpected owner label")
    return container


def published_port(container, port):
    mappings = json.loads(docker("container", "inspect", "--format",
                                 f'{{{{json (index .NetworkSettings.Ports "{port}/tcp")}}}}', container))
    if not mappings or len(mappings) != 1 or mappings[0]["HostIp"] != HOST:
        raise RuntimeError(f"Docker container {container} has no single loopback binding for {port}/tcp")
    return int(mappings[0]["HostPort"])


def shared_container(name, image, port, *options):
    container = owned_container(name)
    if container is None:
        return docker("run", "-d", "--name", name, "--label", f"{OWNER_LABEL}={DOCKER_OWNER}",
                      "-p", f"{HOST}::{port}", *options, image, timeout=180)
    if not container["State"]["Running"]:
        docker("start", container["Id"])
    return container["Id"]


def regression_account_sql():
    return f"""
        CREATE USER IF NOT EXISTS '{MYSQL_USER}'@'%' IDENTIFIED BY '{MYSQL_PASSWORD}';
        GRANT ALL ON `chatregression%`.* TO '{MYSQL_USER}'@'%';
    """


def mysql_root_command(connection, password, sql):
    env = {**os.environ, "MYSQL_PWD": password, "MYSQL_TEST_LOGIN_FILE": os.devnull}
    return command([*connection, "-uroot", "--connect-timeout=2", "-N", "-B"], input=sql, env=env)


def container_mysql_root(container, sql):
    return mysql_root_command(
        ["docker", "exec", "-i", "-e", "MYSQL_PWD", "-e", "MYSQL_TEST_LOGIN_FILE", container,
         "mysql", "--no-defaults", "--protocol=tcp", "-h", HOST, "-P", "3306"], MYSQL_PASSWORD, sql)


def prepare_container_mysql(container):
    wait_until_ready("Docker MySQL", lambda: container_mysql_root(container, "SELECT 1;"), 60)
    container_mysql_root(container, regression_account_sql())


@dataclass(frozen=True)
class NativeMySql:
    port: int
    socket_path: Path
    password: str = field(repr=False)
    process: subprocess.Popen = field(repr=False)

    def root(self, sql):
        return mysql_root_command(
            ["mysql", "--no-defaults", "--protocol=socket", "--socket", str(self.socket_path)], self.password, sql)

    def stop(self):
        if self.process.poll() is None:
            # AppArmor may restrict signals between the test runner and mysqld profiles.
            try:
                self.root("SHUTDOWN;")
            except RuntimeError:
                if self.process.poll() is None:
                    self.process.terminate()
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()


@contextmanager
def native_mysql():
    # An APT installation can restrict mysqld with AppArmor. Its profile permits user temp directories.
    with tempfile.TemporaryDirectory(prefix="chat-mysql-") as directory:
        root = Path(directory)
        data = root / "data"
        socket_path = root / "mysql.sock"
        bootstrap = root / "bootstrap.sql"
        password = uuid.uuid4().hex
        bootstrap.write_text(f"ALTER USER 'root'@'localhost' IDENTIFIED BY '{password}';\n" + regression_account_sql())
        base = ["mysqld", "--no-defaults", f"--datadir={data}", "--skip-log-bin", "--secure-file-priv=NULL"]
        command([*base, "--initialize-insecure", f"--log-error={root / 'init.log'}"], timeout=45)
        with socket.socket() as reservation:
            reservation.bind((HOST, 0))
            port = reservation.getsockname()[1]
        log = root / "mysql.log"
        process = subprocess.Popen([*base, f"--bind-address={HOST}", f"--port={port}", "--mysqlx=OFF",
                                    f"--socket={socket_path}", f"--pid-file={root / 'mysql.pid'}",
                                    f"--init-file={bootstrap}", f"--log-error={log}"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        instance = NativeMySql(port, socket_path, password, process)
        try:
            def ready():
                if process.poll() is not None:
                    raise RuntimeError(f"mysqld exited with status {process.returncode}; see {log}")
                return instance.root("SELECT 1;")

            wait_until_ready("Private MySQL", ready, 15)
            bootstrap.unlink()
            yield instance
        finally:
            instance.stop()


def docker_databases(stack):
    stack.enter_context(docker_lock("active"))
    with docker_lock("setup", exclusive=True):
        mysql = shared_container(MYSQL_CONTAINER, "mysql:8.4", 3306,
                                 "-e", f"MYSQL_ROOT_PASSWORD={MYSQL_PASSWORD}")
        redis = shared_container(REDIS_CONTAINER, "redis:8.0-alpine", 6379)
        prepare_container_mysql(mysql)
        databases = Databases(published_port(mysql, 3306), published_port(redis, 6379),
                              MYSQL_PASSWORD, mysql, redis)
        wait_until_ready("Docker Redis", lambda: databases.redis("PING"), 10)
        return databases


def start_databases(stack, *, redis_acl=False):
    mode = os.environ.get("CHAT_TEST_DATABASES", "local")
    if mode not in ("auto", "local", "docker"):
        raise SystemExit("CHAT_TEST_DATABASES must be auto, local or docker")

    if mode != "docker":
        try:
            with ExitStack() as local:
                databases = Databases(int(os.environ.get("CHAT_TEST_MYSQL_PORT", "3306")),
                                      int(os.environ.get("CHAT_TEST_REDIS_PORT", "6379")),
                                      os.environ.get("CHAT_TEST_MYSQL_PASSWORD", MYSQL_PASSWORD),
                                      redis_username=os.environ.get("CHAT_TEST_REDIS_USERNAME", ""),
                                      redis_password=os.environ.get("CHAT_TEST_REDIS_PASSWORD", ""))
                databases = databases.prepare(local, redis_acl=redis_acl)
                stack.enter_context(local.pop_all())
            print(f"Test databases on localhost: MySQL {databases.mysql_port}, Redis {databases.redis_port}",
                  flush=True)
            return databases
        except (RuntimeError, ValueError) as error:
            local_error = f"Local test databases unavailable: {error}"
            if mode == "local":
                raise SystemExit(f"{local_error}\nSee docs/testing.md#测试数据库") from None
    try:
        databases = docker_databases(stack)
        databases = databases.prepare(stack, redis_acl=redis_acl)
    except RuntimeError as error:
        reasons = [local_error] if mode == "auto" else []
        reasons.append(f"Docker test databases unavailable: {error}")
        reasons.append("Prepare local MySQL and Redis or start Docker. See docs/testing.md#测试数据库")
        raise SystemExit("\n".join(reasons)) from None
    print(f"Test databases in Docker: MySQL {databases.mysql_port}, Redis {databases.redis_port}", flush=True)
    return databases


@dataclass(frozen=True)
class FaultMySql:
    databases: Databases
    root: Callable[[str], str]
    stop: Callable[[], None]


def start_fault_mysql(stack, databases):
    """Start a private MySQL instance for a test that changes globals or stops it."""
    if databases.mysql_container:
        container = docker("run", "-d", "-p", f"{HOST}::3306", "-e", f"MYSQL_ROOT_PASSWORD={MYSQL_PASSWORD}",
                           "mysql:8.4", timeout=180)
        stack.callback(docker, "rm", "-f", "-v", container)
        prepare_container_mysql(container)
        fault = replace(databases, mysql_port=published_port(container, 3306), mysql_container=container,
                        mysql_password=MYSQL_PASSWORD, run_id=uuid.uuid4().hex)
        instance = FaultMySql(fault, lambda sql: container_mysql_root(container, sql),
                              lambda: docker("stop", "-t", "2", container))
    else:
        native = stack.enter_context(native_mysql())
        fault = replace(databases, mysql_port=native.port, mysql_password=MYSQL_PASSWORD, run_id=uuid.uuid4().hex)
        instance = FaultMySql(fault, native.root, native.stop)
    instance.databases.prepare(stack, drop_mysql=False)
    return instance


def cleanup_docker():
    try:
        with docker_lock("active", exclusive=True, blocking=False):
            containers = [owned_container(name) for name in (MYSQL_CONTAINER, REDIS_CONTAINER)]
            ids = [container["Id"] for container in containers if container]
            if ids:
                docker("rm", "-f", "-v", *ids)
                print("Removed the chat regression database containers.")
    except BlockingIOError:
        raise SystemExit("A Docker-backed regression is still running.") from None
    except RuntimeError as error:
        raise SystemExit(str(error)) from None


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["cleanup"], help="remove the reusable test database containers")
    parser.parse_args()
    cleanup_docker()
