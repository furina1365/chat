#!/usr/bin/env python3
"""Verify release deploy bundles, update Docker Compose host state, verify health, and roll back on failure."""

import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import fcntl
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import time
from typing import Callable


DEFAULT_IMAGE = "ghcr.io/furina1365/chat"
DEFAULT_PORT = 53411
DEFAULT_HEALTH_TIMEOUT_S = 45
DEFAULT_PULL_TIMEOUT_S = 240
PULL_FAILURE_EXIT_CODE = 3
TAG_RE = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)(?:-([0-9A-Za-z.-]+))?\Z")
CHECKSUM_LINE_RE = re.compile(r"^([0-9a-fA-F]{64})\s+\*?(.+?)\s*$")
COMPOSE_IMAGE_RE = re.compile(r"ghcr\.io/furina1365/chat:(?:\$\{CHAT_IMAGE_TAG:-([^}\s]+)\}|([^\s\"']+))")
FORBIDDEN_NAMES = frozenset(
    {
        "config.json",
        "config.standalone.json",
        ".env",
        "nginx.conf",
        "compose.build.yaml",
    }
)
BACKUP_FILES = ("compose.yaml", "compose.standalone.yaml")
MAX_BACKUPS = 5


class PullError(RuntimeError):
    """Raised when pulling the container image fails or times out."""


def parse_tag(tag: str) -> tuple[int, int, int, str]:
    """Validate a semantic release tag and return a sortable version tuple."""
    if not isinstance(tag, str):
        raise RuntimeError("Release tag must be a string")
    match = TAG_RE.fullmatch(tag)
    if not match:
        raise RuntimeError(f"Invalid release tag {tag!r}: expected vX.Y.Z[-prerelease]")
    major, minor, patch, suffix = match.groups()
    return (int(major), int(minor), int(patch), suffix or "")


def _semver_sort_key(tag: str) -> tuple[int, int, int, int, str]:
    major, minor, patch, suffix = parse_tag(tag)
    # Stable releases sort newer than prereleases sharing the same X.Y.Z.
    return (major, minor, patch, 1 if not suffix else 0, suffix)


def verify_checksum(archive_path: Path, checksums_path: Path) -> None:
    """Verify archive_path against the matching SHA-256 entry in checksums_path."""
    if not archive_path.is_file():
        raise RuntimeError(f"Missing release archive: {archive_path}")
    if not checksums_path.is_file():
        raise RuntimeError(f"Missing checksum file: {checksums_path}")

    expected_digest = None
    target_name = archive_path.name
    for raw_line in checksums_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line:
            continue
        match = CHECKSUM_LINE_RE.fullmatch(line)
        if not match:
            raise RuntimeError(f"Malformed checksum line in {checksums_path.name}: {raw_line!r}")
        digest, entry_name = match.groups()
        normalized_name = entry_name[2:] if entry_name.startswith("./") else entry_name
        if normalized_name == target_name:
            expected_digest = digest.lower()
            break

    if expected_digest is None:
        raise RuntimeError(f"No checksum entry for {target_name} in {checksums_path.name}")

    actual = hashlib.sha256()
    with archive_path.open("rb") as fh:
        while chunk := fh.read(65536):
            actual.update(chunk)
    actual_digest = actual.hexdigest().lower()
    if not hmac.compare_digest(actual_digest, expected_digest):
        raise RuntimeError(
            f"Archive checksum mismatch for {target_name}: expected {expected_digest}, got {actual_digest}"
        )


def _validate_member_path(name: str) -> str:
    if not name or "\x00" in name or "\\" in name or name.startswith("/"):
        raise RuntimeError(f"Unsafe tar member path: {name!r}")
    posix = PurePosixPath(name)
    if posix.is_absolute() or ".." in posix.parts or "." in posix.parts:
        raise RuntimeError(f"Unsafe tar member path: {name!r}")
    normalized = posix.as_posix()
    if normalized in ("", "."):
        raise RuntimeError(f"Unsafe tar member path: {name!r}")
    return normalized


def _validate_archive_file_policy(rel_path: str) -> None:
    parts = PurePosixPath(rel_path).parts
    basename = parts[-1]
    if basename in FORBIDDEN_NAMES or rel_path.endswith(".ts") or "node_modules" in parts:
        raise RuntimeError(f"Forbidden runtime override file inside release archive: {rel_path}")


def read_verified_archive(archive_path: Path, tag: str) -> dict[str, tuple[bytes, int]]:
    """Read and validate every member of a release deploy tarball without writing to disk."""
    parse_tag(tag)
    files: dict[str, tuple[bytes, int]] = {}
    with tarfile.open(archive_path, "r:gz") as tar:
        for member in tar.getmembers():
            rel_path = _validate_member_path(member.name)
            if not member.isfile():
                raise RuntimeError(f"Unsupported tar entry type for {rel_path!r}: regular files only")
            _validate_archive_file_policy(rel_path)
            if rel_path in files:
                raise RuntimeError(f"Duplicate tar member path: {rel_path}")
            extracted = tar.extractfile(member)
            if extracted is None:
                raise RuntimeError(f"Unable to read tar member: {rel_path}")
            mode = 0o755 if (member.mode & 0o111 or rel_path.startswith("scripts/") and rel_path.endswith(".py")) else 0o644
            files[rel_path] = (extracted.read(), mode)

    compose_entry = files.get("compose.yaml")
    if compose_entry is None:
        raise RuntimeError("Release archive is missing compose.yaml")
    compose_text = compose_entry[0].decode("utf-8")
    expected_ref = f"{DEFAULT_IMAGE}:${{CHAT_IMAGE_TAG:-{tag}}}"
    if expected_ref not in compose_text:
        raise RuntimeError(f"Archive compose.yaml does not target expected image {expected_ref}")
    return files


def find_new_or_changed_migrations(deploy_dir: Path, archive_files: dict[str, tuple[bytes, int]]) -> list[str]:
    """Return sorted migration filenames that are new or changed relative to deploy_dir."""
    changed: list[str] = []
    for rel_path, (content, _mode) in sorted(archive_files.items()):
        if not rel_path.startswith("backend/db/migrations/") or not rel_path.endswith(".sql"):
            continue
        existing_path = deploy_dir / rel_path
        if not existing_path.is_file() or existing_path.read_bytes() != content:
            changed.append(PurePosixPath(rel_path).name)
    return changed


def resolve_server_port(deploy_dir: Path, explicit_port: int | None) -> int:
    """Resolve the health-check port from explicit CLI override, config.json, or default."""
    if explicit_port is not None:
        if not (1 <= explicit_port <= 65535):
            raise RuntimeError(f"Invalid --port {explicit_port}: expected 1..65535")
        return explicit_port

    cfg_path = deploy_dir / "config.json"
    if cfg_path.is_file():
        try:
            data = json.loads(cfg_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return DEFAULT_PORT
        port = data.get("server", {}).get("port")
        if isinstance(port, int) and not isinstance(port, bool) and 1 <= port <= 65535:
            return port
    return DEFAULT_PORT


def extract_compose_tag(compose_text: str) -> str | None:
    """Extract the image tag or default CHAT_IMAGE_TAG from compose.yaml content."""
    match = COMPOSE_IMAGE_RE.search(compose_text)
    if not match:
        return None
    return match.group(1) or match.group(2)


def _run_checked(
    runner: Callable[..., subprocess.CompletedProcess],
    cmd: list[str],
    *,
    cwd: Path | None = None,
    timeout: int = 300,
    error_prefix: str = "Command failed",
) -> subprocess.CompletedProcess:
    try:
        res = runner(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout, check=False)
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f"{error_prefix}: timed out after {timeout}s") from exc
    if res.returncode != 0:
        detail = (res.stderr or res.stdout or f"exit status {res.returncode}").strip()
        raise RuntimeError(f"{error_prefix}: {detail}")
    return res


def pull_image(
    image_ref: str,
    *,
    runner: Callable[..., subprocess.CompletedProcess] = subprocess.run,
    sleep: Callable[[float], None] = time.sleep,
    attempts: int = 2,
    timeout_s: int = DEFAULT_PULL_TIMEOUT_S,
) -> None:
    """Pull target container image before mutating deploy files or stopping the running server."""
    last_error = "unknown error"
    for attempt in range(1, attempts + 1):
        try:
            res = runner(
                ["docker", "pull", image_ref],
                cwd=None,
                capture_output=True,
                text=True,
                timeout=timeout_s,
                check=False,
            )
            if res.returncode == 0:
                return
            last_error = (res.stderr or res.stdout or f"exit status {res.returncode}").strip()
        except subprocess.TimeoutExpired:
            last_error = f"timed out after {timeout_s}s"
        if attempt < attempts:
            sleep(5.0)
    raise PullError(f"docker pull {image_ref} failed: {last_error}")


def backup_existing_files(deploy_dir: Path, prev_tag: str) -> Path | None:
    """Save existing compose files under deploy_dir/.deploy-backups and prune older backups."""
    existing = [deploy_dir / rel for rel in BACKUP_FILES if (deploy_dir / rel).is_file()]
    if not existing:
        return None

    backup_root = deploy_dir / ".deploy-backups"
    backup_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    safe_tag = re.sub(r"[^0-9A-Za-z._-]", "_", prev_tag or "unknown")
    backup_dir = backup_root / f"{stamp}-{safe_tag}"
    suffix = 1
    while backup_dir.exists():
        backup_dir = backup_root / f"{stamp}-{safe_tag}-{suffix}"
        suffix += 1
    backup_dir.mkdir(parents=True, exist_ok=False)

    for src in existing:
        shutil.copy2(src, backup_dir / src.name)

    backups = sorted((p for p in backup_root.iterdir() if p.is_dir()), key=lambda p: p.name)
    for old in backups[:-MAX_BACKUPS]:
        shutil.rmtree(old, ignore_errors=True)
    return backup_dir


def _write_atomic(target: Path, data: bytes, mode: int) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = target.parent / f".{target.name}.{os.getpid()}.tmp"
    try:
        tmp_path.write_bytes(data)
        os.chmod(tmp_path, mode)
        os.replace(tmp_path, target)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise


def apply_archive_files(deploy_dir: Path, archive_files: dict[str, tuple[bytes, int]]) -> None:
    """Atomically write allowlisted release files into deploy_dir without touching local configs."""
    for rel_path, (content, mode) in archive_files.items():
        _write_atomic(deploy_dir / rel_path, content, mode)


def restore_backup_files(deploy_dir: Path, backup_dir: Path) -> None:
    """Restore compose files from backup_dir back into deploy_dir."""
    for rel in BACKUP_FILES:
        src = backup_dir / rel
        if src.is_file():
            _write_atomic(deploy_dir / rel, src.read_bytes(), 0o644)


def _default_http_get(port: int, path: str) -> tuple[int, str, bytes]:
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        conn.request("GET", path)
        resp = conn.getresponse()
        return resp.status, resp.getheader("Content-Type", ""), resp.read()
    finally:
        conn.close()


def _check_endpoints_once(
    deploy_dir: Path,
    port: int,
    *,
    runner: Callable[..., subprocess.CompletedProcess],
    http_get: Callable[[int, str], tuple[int, str, bytes]],
) -> None:
    status, content_type, body = http_get(port, "/")
    if status != 200 or "text/html" not in content_type or b"<html" not in body.lower():
        raise RuntimeError(f"GET / check failed: HTTP {status} ({content_type})")

    status, content_type, body = http_get(port, "/api/models")
    if status != 401 or "application/json" not in content_type:
        raise RuntimeError(f"GET /api/models check failed: HTTP {status} ({content_type})")
    try:
        payload = json.loads(body.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"GET /api/models returned invalid JSON: {exc}") from exc
    if not isinstance(payload, dict) or "code" not in payload:
        raise RuntimeError("GET /api/models JSON payload is missing 'code'")

    ps_res = _run_checked(
        runner,
        ["docker", "compose", "ps", "--status", "running", "-q", "server"],
        cwd=deploy_dir,
        timeout=30,
        error_prefix="docker compose ps failed",
    )
    if not ps_res.stdout.strip():
        raise RuntimeError("server container is not in running state")


def verify_running_and_healthy(
    deploy_dir: Path,
    port: int,
    *,
    timeout_s: int,
    runner: Callable[..., subprocess.CompletedProcess],
    http_get: Callable[[int, str], tuple[int, str, bytes]],
    sleep: Callable[[float], None],
) -> None:
    """Wait until server responds properly on / and /api/models and stays running."""
    deadline = time.monotonic() + max(timeout_s, 1)
    last_error = "health check did not run"
    while True:
        try:
            _check_endpoints_once(deploy_dir, port, runner=runner, http_get=http_get)
            return
        except (OSError, http.client.HTTPException, RuntimeError) as exc:
            last_error = str(exc)
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Health check timed out on 127.0.0.1:{port}: {last_error}")
        sleep(1.0)


def _collect_server_logs(deploy_dir: Path, runner: Callable[..., subprocess.CompletedProcess]) -> str:
    res = runner(
        ["docker", "compose", "logs", "--no-color", "--tail", "80", "server"],
        cwd=deploy_dir,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    return (res.stdout or res.stderr or "").strip()


def prune_old_images(
    image_repo: str,
    keep_tags: set[str],
    *,
    keep_recent: int = 3,
    runner: Callable[..., subprocess.CompletedProcess] = subprocess.run,
) -> list[str]:
    """Best-effort cleanup of old semver tags beyond keep_recent while preserving rollback tags."""
    res = runner(
        ["docker", "images", image_repo, "--format", "{{.Tag}}"],
        cwd=None,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if res.returncode != 0:
        return []

    semver_tags: list[str] = []
    for raw in res.stdout.splitlines():
        tag = raw.strip()
        if not tag or tag == "<none>":
            continue
        try:
            parse_tag(tag)
        except RuntimeError:
            continue
        semver_tags.append(tag)

    semver_tags.sort(key=_semver_sort_key, reverse=True)
    protected = set(keep_tags) | set(semver_tags[:keep_recent])
    to_remove = [f"{image_repo}:{tag}" for tag in semver_tags if tag not in protected]
    if not to_remove:
        return []

    rm_res = runner(["docker", "rmi", *to_remove], cwd=None, capture_output=True, text=True, timeout=60, check=False)
    return to_remove if rm_res.returncode == 0 else []


@contextmanager
def _deploy_lock(deploy_dir: Path):
    deploy_dir.mkdir(parents=True, exist_ok=True)
    lock_path = deploy_dir / ".deploy.lock"
    with lock_path.open("w", encoding="utf-8") as fh:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(fh.fileno(), fcntl.LOCK_UN)


def deploy_release(
    *,
    deploy_dir: Path,
    archive_path: Path,
    checksums_path: Path,
    tag: str,
    port: int | None = None,
    health_timeout: int = DEFAULT_HEALTH_TIMEOUT_S,
    pull_timeout: int = DEFAULT_PULL_TIMEOUT_S,
    skip_pull: bool = False,
    allow_new_migrations: bool = False,
    runner: Callable[..., subprocess.CompletedProcess] = subprocess.run,
    http_get: Callable[[int, str], tuple[int, str, bytes]] = _default_http_get,
    sleep: Callable[[float], None] = time.sleep,
) -> dict[str, object]:
    """Validate, pull, back up, apply, verify, and automatically roll back on unhealthy deploys."""
    deploy_dir = Path(deploy_dir)
    archive_path = Path(archive_path)
    checksums_path = Path(checksums_path)

    parse_tag(tag)
    verify_checksum(archive_path, checksums_path)
    archive_files = read_verified_archive(archive_path, tag)

    with _deploy_lock(deploy_dir):
        new_migrations = find_new_or_changed_migrations(deploy_dir, archive_files)
        if new_migrations and not allow_new_migrations:
            joined = ", ".join(new_migrations)
            raise RuntimeError(
                f"Detected new or modified SQL migration(s) ({joined}). "
                "Apply database migrations first, then re-run deploy with allow_new_migrations=true."
            )

        compose_path = deploy_dir / "compose.yaml"
        previous_tag = "unknown"
        if compose_path.is_file():
            detected = extract_compose_tag(compose_path.read_text(encoding="utf-8"))
            if detected:
                previous_tag = detected

        target_port = resolve_server_port(deploy_dir, port)
        image_ref = f"{DEFAULT_IMAGE}:{tag}"
        if not skip_pull:
            pull_image(image_ref, runner=runner, sleep=sleep, timeout_s=pull_timeout)

        backup_dir = backup_existing_files(deploy_dir, previous_tag)
        apply_archive_files(deploy_dir, archive_files)

        try:
            _run_checked(
                runner,
                ["docker", "compose", "up", "-d", "--remove-orphans"],
                cwd=deploy_dir,
                timeout=180,
                error_prefix="docker compose up failed",
            )
            verify_running_and_healthy(
                deploy_dir,
                target_port,
                timeout_s=health_timeout,
                runner=runner,
                http_get=http_get,
                sleep=sleep,
            )
        except Exception as exc:
            logs = _collect_server_logs(deploy_dir, runner)
            if backup_dir is not None:
                restore_backup_files(deploy_dir, backup_dir)
                rollback_up = runner(
                    ["docker", "compose", "up", "-d", "--remove-orphans"],
                    cwd=deploy_dir,
                    capture_output=True,
                    text=True,
                    timeout=180,
                    check=False,
                )
                rollback_state = "rollback compose up failed"
                if rollback_up.returncode == 0:
                    try:
                        verify_running_and_healthy(
                            deploy_dir,
                            target_port,
                            timeout_s=min(health_timeout, 30),
                            runner=runner,
                            http_get=http_get,
                            sleep=sleep,
                        )
                        rollback_state = "rollback verified healthy"
                    except Exception as rb_exc:
                        rollback_state = f"rollback health check failed: {rb_exc}"
                raise RuntimeError(
                    f"Deploy of {tag} failed ({exc}); rolled back to {previous_tag} ({rollback_state}).\n{logs}"
                ) from exc
            raise RuntimeError(f"Deploy of {tag} failed ({exc}).\n{logs}") from exc

        keep_tags = {tag, "latest"}
        if previous_tag != "unknown":
            keep_tags.add(previous_tag)
        pruned = prune_old_images(DEFAULT_IMAGE, keep_tags, runner=runner)
        return {
            "tag": tag,
            "previous_tag": previous_tag,
            "port": target_port,
            "pruned_images": pruned,
        }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deploy-dir", type=Path, required=True, help="Target deployment directory (e.g. ~/chat)")
    parser.add_argument("--archive", type=Path, required=True, help="Path to chat-deploy-<tag>.tar.gz")
    parser.add_argument("--checksums", type=Path, required=True, help="Path to SHA256SUMS.txt")
    parser.add_argument("--tag", required=True, help="Release tag to deploy (e.g. v0.1.6)")
    parser.add_argument("--port", type=int, default=None, help="Override health-check port")
    parser.add_argument("--health-timeout", type=int, default=DEFAULT_HEALTH_TIMEOUT_S, help="Health check timeout (s)")
    parser.add_argument("--pull-timeout", type=int, default=DEFAULT_PULL_TIMEOUT_S, help="Docker pull timeout per attempt (s)")
    parser.add_argument("--skip-pull", action="store_true", help="Skip docker pull when image is already loaded")
    parser.add_argument(
        "--allow-new-migrations",
        action="store_true",
        help="Allow deploying when archive contains new or modified SQL files under backend/db/migrations/",
    )

    args = parser.parse_args(argv)
    try:
        summary = deploy_release(
            deploy_dir=args.deploy_dir,
            archive_path=args.archive,
            checksums_path=args.checksums,
            tag=args.tag,
            port=args.port,
            health_timeout=args.health_timeout,
            pull_timeout=args.pull_timeout,
            skip_pull=args.skip_pull,
            allow_new_migrations=args.allow_new_migrations,
        )
        print(json.dumps(summary, ensure_ascii=False), flush=True)
        return 0
    except PullError as exc:
        print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return PULL_FAILURE_EXIT_CODE
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
