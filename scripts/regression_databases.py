"""Isolated test data on local MySQL/Redis or a reusable Docker pair."""

import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass, field, replace
import fcntl
import json
import os
from pathlib import Path
import subprocess
import time
import uuid


HOST = "127.0.0.1"
SCHEMA = Path(__file__).resolve().parents[1] / "backend/db/schema.sql"
MYSQL_USER = "chat_regression"
MYSQL_PASSWORD = "chat-regression-only"
OWNER_LABEL = "io.github.furina1365.chat.regression"
DOCKER_OWNER = f"{os.getuid()}-v1"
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
    run_id: str = field(default_factory=lambda: uuid.uuid4().hex)

    @property
    def database(self):
        return f"chatregression_{self.run_id}"

    @property
    def namespace(self):
        return f"chat-regression:{self.run_id}"

    def mysql(self, sql, *, use_database=True):
        args = ["mysql", "--no-defaults", "--no-login-paths", "--protocol=tcp",
                "-h", HOST, "-P", str(3306 if self.mysql_container else self.mysql_port),
                "-u", MYSQL_USER, "--connect-timeout=2", "--batch", "--skip-column-names"]
        if use_database:
            args.append(self.database)
        env = {**os.environ, "MYSQL_PWD": self.mysql_password}
        if self.mysql_container:
            args = ["docker", "exec", "-i", "-e", "MYSQL_PWD", self.mysql_container, *args]
        return command(args, input=sql, env=env)

    def redis(self, *args):
        if self.redis_container:
            return docker("exec", self.redis_container, "redis-cli", "-e", "--raw", *args)
        cli = ["redis-cli", "-e", "--raw", "-h", HOST, "-p", str(self.redis_port)]
        if self.redis_username:
            cli.extend(["--user", self.redis_username])
        env = {**os.environ, "REDISCLI_AUTH": self.redis_password}
        if not self.redis_password:
            env.pop("REDISCLI_AUTH")
        return command([*cli, *args], env=env)

    @contextmanager
    def redis_acl_user(self):
        """Give a fault test a user whose ACL it can change during a request."""
        username = f"chat_regression_{self.run_id}"
        password = uuid.uuid4().hex
        self.redis("ACL", "SETUSER", username, "on", f">{password}",
                   f"~{self.namespace}:*", "+@all", "-@admin", "-@dangerous")
        try:
            yield {"username": username, "password": password}
        finally:
            self.redis("ACL", "DELUSER", username)

    def prepare(self, stack, *, drop_mysql=True):
        # Probe the commands needed for Redis isolation before creating the SQL schema.
        self.redis("PING")
        probe = f"{self.namespace}:probe"
        self.redis("SET", probe, "1", "EX", "30")
        try:
            self.redis("--scan", "--pattern", probe)
        finally:
            self.redis("UNLINK", probe)
        self.mysql(f"CREATE DATABASE `{self.database}`;", use_database=False)
        if drop_mysql:
            stack.callback(self.mysql, f"DROP DATABASE `{self.database}`;", use_database=False)
        self.mysql(SCHEMA.read_text())
        stack.callback(self.delete_redis_keys)

    def delete_redis_keys(self):
        prefix = f"{self.namespace}:"
        keys = [key for key in self.redis("--scan", "--pattern", f"{prefix}*").splitlines()
                if key.startswith(prefix)]
        for offset in range(0, len(keys), 100):
            self.redis("UNLINK", *keys[offset:offset + 100])


@contextmanager
def docker_lock(name, operation):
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
    mapping, = json.loads(docker("container", "inspect", "--format",
                                f'{{{{json (index .NetworkSettings.Ports "{port}/tcp")}}}}', container))
    if mapping["HostIp"] != HOST:
        raise RuntimeError(f"expected a loopback binding for Docker container {container}")
    return int(mapping["HostPort"])


def shared_container(name, image, port, *options):
    container = owned_container(name)
    if container is None:
        return docker("run", "-d", "--name", name, "--label", f"{OWNER_LABEL}={DOCKER_OWNER}",
                      "-p", f"{HOST}::{port}", *options, image, timeout=180)
    if not container["State"]["Running"]:
        docker("start", container["Id"])
    return container["Id"]


def prepare_container_mysql(container):
    root = ["docker", "exec", "-i", "-e", "MYSQL_PWD", container, "mysql", "--no-defaults",
            "--protocol=tcp", "-h", HOST, "-u", "root", "--connect-timeout=2"]
    env = {**os.environ, "MYSQL_PWD": MYSQL_PASSWORD}
    wait_until_ready("Docker MySQL", lambda: command(root, input="SELECT 1;", env=env), 60)
    command(root, input=f"""
        CREATE USER IF NOT EXISTS '{MYSQL_USER}'@'%' IDENTIFIED BY '{MYSQL_PASSWORD}';
        GRANT ALL ON `chatregression%`.* TO '{MYSQL_USER}'@'%';
    """, env=env)


def docker_databases(stack):
    stack.enter_context(docker_lock("active", fcntl.LOCK_SH))
    with docker_lock("setup", fcntl.LOCK_EX):
        mysql = shared_container(MYSQL_CONTAINER, "mysql:8.4", 3306,
                                 "-e", f"MYSQL_ROOT_PASSWORD={MYSQL_PASSWORD}")
        redis = shared_container(REDIS_CONTAINER, "redis:8.0-alpine", 6379)
        prepare_container_mysql(mysql)
        databases = Databases(published_port(mysql, 3306), published_port(redis, 6379),
                              MYSQL_PASSWORD, mysql, redis)
        wait_until_ready("Docker Redis", lambda: databases.redis("PING"), 10)
        return databases


def start_databases(stack):
    mode = os.environ.get("CHAT_TEST_DATABASES", "auto")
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
                databases.prepare(local)
                stack.enter_context(local.pop_all())
            print(f"Test databases on localhost: MySQL {databases.mysql_port}, Redis {databases.redis_port}",
                  flush=True)
            return databases
        except (RuntimeError, ValueError) as error:
            local_error = f"Local test databases unavailable: {error}"
            if mode == "local":
                raise SystemExit(f"{local_error}\nSee docs/testing.md#python-回归的数据库依赖") from None
    try:
        databases = docker_databases(stack)
        databases.prepare(stack)
    except RuntimeError as error:
        reasons = [local_error] if mode == "auto" else []
        reasons.append(f"Docker test databases unavailable: {error}")
        reasons.append("Prepare local MySQL and Redis or start Docker. See docs/testing.md#python-回归的数据库依赖")
        raise SystemExit("\n".join(reasons)) from None
    print(f"Test databases in Docker: MySQL {databases.mysql_port}, Redis {databases.redis_port}", flush=True)
    return databases


def start_fault_mysql(stack, databases):
    """Start a private MySQL container for a test that stops the server."""
    container = docker("run", "-d", "-p", f"{HOST}::3306", "-e", f"MYSQL_ROOT_PASSWORD={MYSQL_PASSWORD}",
                       "mysql:8.4", timeout=180)
    stack.callback(docker, "rm", "-f", "-v", container)
    prepare_container_mysql(container)
    fault = replace(databases, mysql_port=published_port(container, 3306), mysql_container=container,
                    mysql_password=MYSQL_PASSWORD, run_id=uuid.uuid4().hex)
    fault.prepare(stack, drop_mysql=False)
    return fault


def cleanup_docker():
    try:
        with docker_lock("active", fcntl.LOCK_EX | fcntl.LOCK_NB):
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
