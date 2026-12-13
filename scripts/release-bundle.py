#!/usr/bin/env python3
"""Validate release templates, compute Docker tags, build deploy bundles, and smoke-test images."""

import argparse
import hashlib
import http.client
import http.cookies
import io
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import sys
import tarfile
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_IMAGE = "ghcr.io/furina1365/chat"
TAG_RE = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)(?:-([0-9A-Za-z.-]+))?\Z")
IMAGE_TAG_PLACEHOLDER = "${CHAT_IMAGE_TAG:-latest}"

ALLOWED_STANDALONE_DIFFS = {
    "server.host": "0.0.0.0",
    "mysql.host": "mysql",
    "mysql.database": "chat",
    "mysql.username": "chat",
    "redis.host": "redis",
}

MYSQL_PASSWORD_PLACEHOLDER = "replace-with-your-mysql-password"
STANDALONE_ENV_TEMPLATE = f"""\
MYSQL_DATABASE={ALLOWED_STANDALONE_DIFFS["mysql.database"]}
MYSQL_USER={ALLOWED_STANDALONE_DIFFS["mysql.username"]}
MYSQL_PASSWORD={MYSQL_PASSWORD_PLACEHOLDER}
MYSQL_ROOT_PASSWORD=replace-with-your-mysql-root-password

# Optional overrides for compose.standalone.yaml
# CHAT_IMAGE_TAG=latest
# CHAT_LISTEN_ADDR=127.0.0.1
# CHAT_PORT=53411
"""

INTEGER_SETTING = (int,)
OPTIONAL_NUMBER_SETTING = (int, float, type(None))

REQUIRED_FRONTEND_FILES = (
    "frontend/index.html",
    "frontend/admin.html",
    "frontend/favicon.svg",
    "frontend/assets/coast-day.webp",
    "frontend/assets/coast-day-sm.webp",
    "frontend/assets/coast-night.webp",
    "frontend/assets/coast-night-sm.webp",
    "frontend/src/app.js",
    "frontend/src/styles.css",
    "frontend/src/admin.js",
    "frontend/src/admin.css",
    "frontend/src/library-tools.css",
    "frontend/vendor/markdown.js",
    "frontend/vendor/library-tools.js",
    "frontend/vendor/katex.css",
    "frontend/vendor/THIRD-PARTY-NOTICES.txt",
)

VERSIONED_HTML_ASSETS = {
    "/favicon.svg": "frontend/favicon.svg",
    "/vendor/katex.css": "frontend/vendor/katex.css",
    "/src/styles.css": "frontend/src/styles.css",
    "/src/admin.css": "frontend/src/admin.css",
    "/src/library-tools.css": "frontend/src/library-tools.css",
    "/vendor/markdown.js": "frontend/vendor/markdown.js",
    "/src/app.js": "frontend/src/app.js",
    "/src/admin.js": "frontend/src/admin.js",
}
ASSET_LINK_RE = re.compile(r'(?:href|src)="(/[^"?#]+)(?:\?([^"]*))?"')

BUNDLE_STATIC_FILES = (
    "compose.yaml",
    "compose.standalone.yaml",
    "config.json.example",
    "config.standalone.json.example",
    ".env.standalone.example",
    "nginx.conf.example",
    "backend/db/schema.sql",
    "scripts/set-admin-password.py",
    "README.md",
)

FORBIDDEN_BUNDLE_NAMES = frozenset(
    {
        "config.json",
        "config.standalone.json",
        ".env",
        "nginx.conf",
        "compose.build.yaml",
    }
)


def parse_release_tag(tag: str, image: str = DEFAULT_IMAGE) -> dict:
    """Validate a vX.Y.Z[-prerelease] tag and derive GHCR image tags."""
    if not isinstance(tag, str):
        raise ValueError("Release tag must be a string")
    match = TAG_RE.fullmatch(tag)
    if not match:
        raise ValueError(f"Invalid release tag {tag!r}: expected ^v[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?$")
    if not isinstance(image, str) or not image or image.strip() != image or any(c.isspace() for c in image):
        raise ValueError(f"Invalid image name {image!r}")

    major, minor, _patch, prerelease_suffix = match.groups()
    version = tag[1:]
    major_minor = f"{major}.{minor}"
    prerelease = prerelease_suffix is not None
    if prerelease:
        image_tags = [f"{image}:{tag}", f"{image}:{version}"]
    else:
        image_tags = [f"{image}:{tag}", f"{image}:{version}", f"{image}:{major_minor}", f"{image}:latest"]
    return {
        "tag": tag,
        "version": version,
        "major_minor": major_minor,
        "prerelease": prerelease,
        "image_tags": image_tags,
    }


def _join_path(prefix: str, key: str) -> str:
    return f"{prefix}.{key}" if prefix else key


class DuplicateTemplateKeyError(ValueError):
    """A JSON object in a release template repeats a key."""


def _unique_json_object(pairs: list[tuple[str, object]]) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise DuplicateTemplateKeyError
        result[key] = value
    return result


def _load_json_dict(path: Path, errors: list[str]) -> dict | None:
    if not path.is_file():
        errors.append(f"Missing required template: {path.name}")
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_unique_json_object)
    except DuplicateTemplateKeyError:
        errors.append(f"{path.name} contains duplicate JSON keys")
        return None
    except json.JSONDecodeError as exc:
        errors.append(f"{path.name} contains invalid JSON at line {exc.lineno}, column {exc.colno}")
        return None
    except (OSError, ValueError):
        errors.append(f"Failed to read {path.name} as JSON")
        return None
    if not isinstance(data, dict):
        errors.append(f"{path.name} must contain a top-level JSON object")
        return None
    return data


def _compare_templates(base: object, standalone: object, path: str, errors: list[str]) -> None:
    if type(base) is not type(standalone):
        errors.append(
            f"Type mismatch at {path}: config.json.example has {type(base).__name__}, "
            f"config.standalone.json.example has {type(standalone).__name__}"
        )
        return
    if isinstance(base, dict) and isinstance(standalone, dict):
        base_keys = set(base)
        standalone_keys = set(standalone)
        for key in sorted(base_keys - standalone_keys):
            errors.append(f"Key drift at {_join_path(path, key)}: missing in config.standalone.json.example")
        for key in sorted(standalone_keys - base_keys):
            errors.append(f"Key drift at {_join_path(path, key)}: extra key in config.standalone.json.example")
        for key in sorted(base_keys & standalone_keys):
            _compare_templates(base[key], standalone[key], _join_path(path, key), errors)
        return
    if isinstance(base, list) and isinstance(standalone, list):
        if len(base) != len(standalone):
            errors.append(f"Array length mismatch at {path}: {len(base)} vs {len(standalone)}")
            return
        for idx, (left, right) in enumerate(zip(base, standalone)):
            _compare_templates(left, right, f"{path}[{idx}]", errors)
        return
    if path not in ALLOWED_STANDALONE_DIFFS and base != standalone:
        errors.append(
            f"Value drift at {path}: config.json.example and config.standalone.json.example must match"
        )


def _check_template_fields(value: object, expected: dict, label: str, errors: list[str]) -> None:
    if not isinstance(value, dict):
        errors.append(f"{label} must be an object")
        return
    if value.keys() - expected.keys():
        errors.append(f"{label} contains an unapproved field")
    for key, placeholder in expected.items():
        field = f"{label}.{key}"
        actual = value.get(key)
        if isinstance(placeholder, dict):
            _check_template_fields(actual, placeholder, field, errors)
        elif isinstance(placeholder, tuple):
            if key in value and type(actual) not in placeholder:
                errors.append(f"{field} must use its approved setting type")
        elif type(actual) is not type(placeholder) or actual != placeholder:
            errors.append(f"{field} must match its approved template value")


def _check_config_sanitization(label: str, cfg: dict, errors: list[str], *, standalone: bool = False) -> None:
    host_fields = {
        "server.host": "127.0.0.1",
        "mysql.host": "127.0.0.1",
        "mysql.database": "example_db",
        "mysql.username": "example_user",
        "redis.host": "127.0.0.1",
    }
    if standalone:
        host_fields.update(ALLOWED_STANDALONE_DIFFS)

    # Tuning fields may vary within their declared types. String fields use fixed values.
    sections = {
        "server": {
            "host": host_fields["server.host"],
            "port": INTEGER_SETTING,
            "enable_test_routes": False,
            "io_threads": INTEGER_SETTING,
            "worker_threads": INTEGER_SETTING,
            "business_threads": INTEGER_SETTING,
            "business_queue_size": INTEGER_SETTING,
            "model_queue_size": INTEGER_SETTING,
            "generation_lease_ms": INTEGER_SETTING,
            "personal_token_quota": INTEGER_SETTING,
            "site_token_quota": INTEGER_SETTING,
        },
        "library": {
            "storage_dir": "data/library",
            "account_quota_mib": INTEGER_SETTING,
            "site_quota_mib": INTEGER_SETTING,
            "retention_seconds": INTEGER_SETTING,
            "share_ttl_seconds": INTEGER_SETTING,
            "share_base_url": "",
        },
        "mysql": {
            "host": host_fields["mysql.host"],
            "port": INTEGER_SETTING,
            "database": host_fields["mysql.database"],
            "username": host_fields["mysql.username"],
            "password": MYSQL_PASSWORD_PLACEHOLDER,
            "pool_size": INTEGER_SETTING,
            "acquire_timeout_ms": INTEGER_SETTING,
            "connect_timeout_seconds": INTEGER_SETTING,
            "io_timeout_seconds": INTEGER_SETTING,
            "idle_timeout_seconds": INTEGER_SETTING,
        },
        "redis": {
            "host": host_fields["redis.host"],
            "port": INTEGER_SETTING,
            "username": "",
            "password": "",
            "database": INTEGER_SETTING,
            "pool_size": INTEGER_SETTING,
            "acquire_timeout_ms": INTEGER_SETTING,
            "connect_timeout_ms": INTEGER_SETTING,
            "io_timeout_ms": INTEGER_SETTING,
        },
        "auth": {
            "admin_password_hash": "",
            "registration_enabled": (bool,),
            "turnstile": {
                "enabled": False,
                "site_key": "",
                "secret_key": "",
                "expected_hostnames": [],
                "timeout_ms": INTEGER_SETTING,
                "chat": {
                    "credential_ttl_seconds": INTEGER_SETTING,
                    "credential_max_generations": INTEGER_SETTING,
                },
            },
            "min_password_length": INTEGER_SETTING,
            "max_password_length": INTEGER_SETTING,
            "key_namespace": "example:auth:account",
            "login_attempts": INTEGER_SETTING,
            "login_window_seconds": INTEGER_SETTING,
            "operation_attempts": INTEGER_SETTING,
            "operation_window_seconds": INTEGER_SETTING,
            "password_verification_seconds": INTEGER_SETTING,
            "session_namespace": "example:auth:session",
            "session_idle_seconds": INTEGER_SETTING,
            "cookie_name": "example_chat_session",
            "secure_cookie": True,
            "allowed_origins": [],
        },
        "email": {
            "key_namespace": "example:auth:email",
            "code_timeout_seconds": INTEGER_SETTING,
            "resend_interval_seconds": INTEGER_SETTING,
            "max_code_attempts": INTEGER_SETTING,
            "smtp": {
                "host": "",
                "port": INTEGER_SETTING,
                "security": "tls",
                "username": "",
                "from_address": "",
                "from_name": "",
                "ca_file": "",
                "timeout_ms": INTEGER_SETTING,
                "password": "",
            },
        },
        "notifications": {
            "instance": "",
            "timeout_ms": INTEGER_SETTING,
            "queue_size": INTEGER_SETTING,
            "critical_cooldown_seconds": INTEGER_SETTING,
            "warning_cooldown_seconds": INTEGER_SETTING,
            "summary_interval_seconds": INTEGER_SETTING,
            "summary_send_when_empty": False,
            "channels": {
                "critical": {
                    "type": "feishu",
                    "webhook_url": "",
                    "secret": "",
                },
                "warning": {
                    "type": "feishu",
                    "webhook_url": "",
                    "secret": "",
                },
                "summary": {
                    "type": "feishu",
                    "webhook_url": "",
                    "secret": "",
                },
            },
        },
    }
    for section, placeholders in sections.items():
        _check_template_fields(cfg.get(section), placeholders, f"{label}: {section}", errors)
    if cfg.keys() - sections.keys() - {"models"}:
        errors.append(f"{label} contains an unapproved field at the top level")

    models = cfg.get("models")
    if not isinstance(models, list) or not models:
        errors.append(f"{label}: models must be a non-empty array")
        return
    model_placeholders = {
        "api": "openai-completions",
        "provider": "example-provider",
        "model": "example-model",
        "base_url": "https://api.example.invalid/v1",
        "api_key": "replace-with-your-model-api-key",
        "max_output_tokens": INTEGER_SETTING,
        "temperature": OPTIONAL_NUMBER_SETTING,
        "top_p": OPTIONAL_NUMBER_SETTING,
        "timeout_ms": INTEGER_SETTING,
        "connect_timeout_ms": INTEGER_SETTING,
        "stream_idle_timeout_ms": INTEGER_SETTING,
        "max_response_bytes": INTEGER_SETTING,
        "max_stream_bytes": INTEGER_SETTING,
        "max_sse_event_bytes": INTEGER_SETTING,
    }
    for idx, entry in enumerate(models):
        _check_template_fields(entry, model_placeholders, f"{label}: models[{idx}]", errors)


def _check_env_template(path: Path, errors: list[str]) -> None:
    if not path.is_file():
        errors.append(f"Missing required template: {path.name}")
        return
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        errors.append(f"Failed to read {path.name}")
        return
    # The archive copies the original file, including comments and duplicate assignments.
    if text != STANDALONE_ENV_TEMPLATE:
        errors.append(f"{path.name} must match the approved assignments and comments")


def _check_frontend_assets(root: Path, errors: list[str]) -> None:
    for rel in REQUIRED_FRONTEND_FILES:
        target = root / rel
        if not target.is_file() or target.stat().st_size == 0:
            errors.append(f"Missing or empty frontend runtime asset: {rel}")
    fonts_dir = root / "frontend" / "vendor" / "fonts"
    fonts = sorted(fonts_dir.glob("KaTeX_*.woff2")) if fonts_dir.is_dir() else []
    if not fonts:
        errors.append("Missing KaTeX font assets matching frontend/vendor/fonts/KaTeX_*.woff2")
    else:
        for font in fonts:
            if not font.is_file() or font.stat().st_size == 0:
                errors.append(f"Empty font asset: {font.relative_to(root).as_posix()}")

    expected_hashes: dict[str, str] = {}
    for url_path, rel_path in VERSIONED_HTML_ASSETS.items():
        asset_file = root / rel_path
        if asset_file.is_file():
            expected_hashes[url_path] = hashlib.sha256(asset_file.read_bytes()).hexdigest()[:10]

    for html_rel in ("frontend/index.html", "frontend/admin.html"):
        html_path = root / html_rel
        if not html_path.is_file():
            continue
        html_text = html_path.read_text(encoding="utf-8")
        for url_path, query in ASSET_LINK_RE.findall(html_text):
            expected_hash = expected_hashes.get(url_path)
            if expected_hash is None:
                continue
            if query != f"v={expected_hash}":
                errors.append(
                    f"{html_rel}: asset {url_path} must use cache-busting query ?v={expected_hash} "
                    "(run `npm run build` in frontend/)"
                )


def _check_compose_files(root: Path, errors: list[str]) -> None:
    expected_image = f"{DEFAULT_IMAGE}:{IMAGE_TAG_PLACEHOLDER}"
    for name in ("compose.yaml", "compose.standalone.yaml"):
        path = root / name
        if not path.is_file():
            errors.append(f"Missing compose file: {name}")
            continue
        text = path.read_text(encoding="utf-8")
        if not re.search(rf"^\s*image:\s*{re.escape(expected_image)}\s*$", text, re.MULTILINE):
            errors.append(f"{name}: server image must reference {expected_image}")
        if not re.search(r"^\s*-\s*library_data:/app/data/library\s*$", text, re.MULTILINE) or not re.search(
            r"^\s*library_data:\s*\{\}\s*$", text, re.MULTILINE
        ):
            errors.append(f"{name}: must mount the library_data volume at /app/data/library with write access")
        if "3306:" in text or "6379:" in text:
            errors.append(f"{name}: must not map MySQL (3306:) or Redis (6379:) host ports")
        if name == "compose.yaml":
            if re.search(r"^\s*build\s*:", text, re.MULTILINE):
                errors.append("compose.yaml: must not define inline build:")
        else:
            port_blocks = re.findall(r"^\s*ports\s*:", text, re.MULTILINE)
            if len(port_blocks) != 1:
                errors.append("compose.standalone.yaml: must define ports: only once (for server)")
            if '"${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411"' not in text:
                errors.append(
                    'compose.standalone.yaml: server ports must bind "${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411"'
                )
            if "MYSQL_PASSWORD:?" not in text or "MYSQL_ROOT_PASSWORD:?" not in text:
                errors.append("compose.standalone.yaml: must require MYSQL_PASSWORD:? and MYSQL_ROOT_PASSWORD:?")
            if "./backend/db/schema.sql:/docker-entrypoint-initdb.d/01-schema.sql:ro" not in text:
                errors.append("compose.standalone.yaml: must mount ./backend/db/schema.sql read-only into initdb")


def check_repo(root: Path) -> list[str]:
    """Run template parity, secret sanitization, frontend asset, and compose guardrails."""
    root_path = Path(root)
    errors: list[str] = []

    base_cfg = _load_json_dict(root_path / "config.json.example", errors)
    standalone_cfg = _load_json_dict(root_path / "config.standalone.json.example", errors)
    if base_cfg is not None:
        _check_config_sanitization("config.json.example", base_cfg, errors)
    if standalone_cfg is not None:
        _check_config_sanitization("config.standalone.json.example", standalone_cfg, errors, standalone=True)
    if not errors and base_cfg is not None and standalone_cfg is not None:
        _compare_templates(base_cfg, standalone_cfg, "", errors)

    _check_env_template(root_path / ".env.standalone.example", errors)
    _check_frontend_assets(root_path, errors)
    _check_compose_files(root_path, errors)
    return errors


def build_release_bundle(root: Path, tag: str, output_dir: Path) -> tuple[Path, Path]:
    """Validate repo and package allowlisted deploy files with tag-pinned compose files."""
    root_path = Path(root)
    out_path = Path(output_dir)
    parse_release_tag(tag)

    errors = check_repo(root_path)
    if errors:
        raise ValueError("Repository checks failed:\n- " + "\n- ".join(errors))

    migrations_dir = root_path / "backend" / "db" / "migrations"
    migrations = sorted(
        p.relative_to(root_path).as_posix() for p in migrations_dir.glob("*.sql") if p.is_file()
    )
    if not migrations:
        raise ValueError("No SQL migration files found under backend/db/migrations/")

    allowlist = [*BUNDLE_STATIC_FILES, *migrations]
    for rel in allowlist:
        if not (root_path / rel).is_file():
            raise ValueError(f"Missing allowlisted release file: {rel}")

    out_path.mkdir(parents=True, exist_ok=True)
    archive_path = out_path / f"chat-deploy-{tag}.tar.gz"
    checksum_path = out_path / "SHA256SUMS.txt"
    tmp_archive = out_path / f".{archive_path.name}.{os.getpid()}.tmp"

    pinned_ref = f"${{CHAT_IMAGE_TAG:-{tag}}}"
    try:
        with tarfile.open(tmp_archive, "w:gz") as tar:
            for rel in allowlist:
                src = root_path / rel
                data = src.read_bytes()
                if rel in ("compose.yaml", "compose.standalone.yaml"):
                    text = data.decode("utf-8")
                    if IMAGE_TAG_PLACEHOLDER not in text:
                        raise ValueError(f"{rel} does not contain expected placeholder {IMAGE_TAG_PLACEHOLDER}")
                    data = text.replace(IMAGE_TAG_PLACEHOLDER, pinned_ref).encode("utf-8")
                info = tarfile.TarInfo(name=rel)
                info.size = len(data)
                info.mode = 0o755 if (src.stat().st_mode & 0o111) else 0o644
                info.mtime = int(src.stat().st_mtime)
                info.uid = 0
                info.gid = 0
                info.uname = ""
                info.gname = ""
                tar.addfile(info, io.BytesIO(data))

        with tarfile.open(tmp_archive, "r:gz") as tar:
            members = [m.name for m in tar.getmembers()]
        if set(members) != set(allowlist) or len(members) != len(allowlist):
            raise ValueError(f"Archive member verification failed: got {members!r}")
        for member in members:
            name = Path(member).name
            if name in FORBIDDEN_BUNDLE_NAMES or member.endswith(".ts") or "node_modules" in Path(member).parts:
                raise ValueError(f"Forbidden file detected in release archive: {member}")

        os.replace(tmp_archive, archive_path)
    except Exception:
        if tmp_archive.exists():
            tmp_archive.unlink()
        raise

    digest = hashlib.sha256()
    with archive_path.open("rb") as fh:
        while chunk := fh.read(65536):
            digest.update(chunk)
    checksum_path.write_text(f"{digest.hexdigest()}  {archive_path.name}\n", encoding="utf-8")
    return archive_path, checksum_path


def _redact_secrets(text: str, secrets_to_mask: tuple[str, ...]) -> str:
    masked = text
    for secret in secrets_to_mask:
        if secret:
            masked = masked.replace(secret, "<redacted>")
    return masked


def _http_request(port: int, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        resp = conn.getresponse()
        raw = resp.read()
        return resp.status, resp.getheader("Content-Type", ""), resp.headers.get_all("Set-Cookie") or [], raw
    finally:
        conn.close()


def _check_image_hygiene(image: str) -> None:
    hygiene_script = """
set -eu
uid="$(id -u)"
if [ "$uid" != "10001" ]; then
  echo "expected uid 10001, got $uid" >&2
  exit 1
fi
if [ ! -x /app/build/server ]; then
  echo "missing executable /app/build/server" >&2
  exit 1
fi
if [ ! -d /app/data/library ] || [ ! -w /app/data/library ]; then
  echo "Library storage directory /app/data/library is not writable by uid $uid" >&2
  exit 1
fi
for f in \
  /app/frontend/index.html \
  /app/frontend/admin.html \
  /app/frontend/assets/coast-day.webp \
  /app/frontend/assets/coast-day-sm.webp \
  /app/frontend/assets/coast-night.webp \
  /app/frontend/assets/coast-night-sm.webp \
  /app/frontend/favicon.svg \
  /app/frontend/src/app.js \
  /app/frontend/src/styles.css \
  /app/frontend/src/admin.js \
  /app/frontend/src/admin.css \
  /app/frontend/src/library-tools.css \
  /app/frontend/vendor/markdown.js \
  /app/frontend/vendor/library-tools.js \
  /app/frontend/vendor/katex.css \
  /app/frontend/vendor/THIRD-PARTY-NOTICES.txt; do
  if [ ! -s "$f" ]; then
    echo "missing or empty required runtime asset: $f" >&2
    exit 1
  fi
done
found_katex_font=0
for f in /app/frontend/vendor/fonts/KaTeX_*.woff2; do
  if [ ! -e "$f" ] && [ ! -L "$f" ]; then
    continue
  fi
  if [ ! -s "$f" ]; then
    echo "missing or empty KaTeX font file: $f" >&2
    exit 1
  fi
  found_katex_font=1
done
if [ "$found_katex_font" -ne 1 ]; then
  echo "missing KaTeX font files under /app/frontend/vendor/fonts" >&2
  exit 1
fi
forbidden="$(find /app \\( -name '*.ts' -o -name 'config.json' -o -name 'config.standalone.json' -o -name '.env' -o -name 'nginx.conf' -o -name 'compose.build.yaml' -o -name 'package.json' -o -name 'package-lock.json' -o -name 'tsconfig.json' -o -name 'node_modules' \\) -print)"
if [ -n "$forbidden" ]; then
  echo "forbidden files found inside /app: $forbidden" >&2
  exit 1
fi
"""
    result = subprocess.run(
        ["docker", "run", "--rm", "--entrypoint", "/bin/sh", image, "-c", hygiene_script],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise RuntimeError(f"Image hygiene check failed for {image}: {detail}")


def _pick_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _extract_session_cookie(set_cookie_headers: list[str], cookie_name: str) -> str:
    jar = http.cookies.SimpleCookie()
    for header in set_cookie_headers:
        jar.load(header)
    morsel = jar.get(cookie_name)
    if morsel is None or not morsel.value:
        raise RuntimeError(f"Login response did not set non-empty {cookie_name} cookie")
    return morsel.value


def run_container_smoke(root: Path, image: str) -> None:
    """Verify image hygiene and exercise live standalone compose auth + models flow."""
    root_path = Path(root)
    if not isinstance(image, str) or not image or any(c in image for c in ("\r", "\n", "\0")):
        raise ValueError(f"Invalid image reference: {image!r}")

    compose_src = root_path / "compose.standalone.yaml"
    schema_src = root_path / "backend" / "db" / "schema.sql"
    template_src = root_path / "config.standalone.json.example"
    for req in (compose_src, schema_src, template_src):
        if not req.is_file():
            raise FileNotFoundError(f"Missing required file for smoke test: {req}")

    _check_image_hygiene(image)
    print(f"PASS hygiene {image}", flush=True)

    with tempfile.TemporaryDirectory(prefix="chat-smoke-") as tmp:
        tmp_dir = Path(tmp)
        shutil.copy2(compose_src, tmp_dir / "compose.standalone.yaml")
        schema_dst = tmp_dir / "backend" / "db" / "schema.sql"
        schema_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(schema_src, schema_dst)
        os.chmod(schema_dst, 0o644)

        (tmp_dir / "compose.smoke-override.yaml").write_text(
            f"services:\n  server:\n    image: {json.dumps(image)}\n",
            encoding="utf-8",
        )

        port = _pick_loopback_port()
        db_password = secrets.token_urlsafe(16)
        root_password = secrets.token_urlsafe(16)
        user_password = secrets.token_urlsafe(16)
        username = f"smoke_{secrets.token_hex(4)}"
        masked_secrets = (db_password, root_password, user_password)

        env_path = tmp_dir / ".env"
        env_path.write_text(
            "\n".join(
                [
                    "MYSQL_DATABASE=chat",
                    "MYSQL_USER=chat",
                    f"MYSQL_PASSWORD={db_password}",
                    f"MYSQL_ROOT_PASSWORD={root_password}",
                    "CHAT_LISTEN_ADDR=127.0.0.1",
                    f"CHAT_PORT={port}",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        os.chmod(env_path, 0o600)

        cfg = json.loads(template_src.read_text(encoding="utf-8"))
        cfg["mysql"]["password"] = db_password
        cfg["auth"]["secure_cookie"] = False
        cookie_name = cfg["auth"]["cookie_name"]
        cfg_path = tmp_dir / "config.json"
        cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
        os.chmod(cfg_path, 0o644)

        project = f"chat-smoke-{secrets.token_hex(6)}"
        compose_cmd = [
            "docker",
            "compose",
            "-p",
            project,
            "-f",
            "compose.standalone.yaml",
            "-f",
            "compose.smoke-override.yaml",
            "--env-file",
            ".env",
        ]

        body_failed = False
        try:
            up_res = subprocess.run(
                [*compose_cmd, "up", "-d"],
                cwd=tmp_dir,
                capture_output=True,
                text=True,
                timeout=300,
                check=False,
            )
            if up_res.returncode != 0:
                err = _redact_secrets(up_res.stderr or up_res.stdout, masked_secrets)
                raise RuntimeError(f"docker compose up failed:\n{err.strip()}")

            deadline = time.monotonic() + 60
            last_error = "no HTTP response"
            while time.monotonic() < deadline:
                try:
                    status, content_type, _cookies, raw = _http_request(port, "GET", "/")
                    if status == 200 and "text/html" in content_type and b"<html" in raw.lower():
                        break
                    last_error = f"unexpected HTTP {status} ({content_type})"
                except (OSError, http.client.HTTPException) as exc:
                    last_error = str(exc)
                time.sleep(0.25)
            else:
                raise RuntimeError(f"Timed out waiting for GET / on 127.0.0.1:{port}: {last_error}")
            print("PASS smoke GET / -> 200 HTML", flush=True)

            status, content_type, _cookies, raw = _http_request(port, "GET", "/api/models")
            if status != 401 or "application/json" not in content_type:
                raise RuntimeError(f"Expected 401 JSON for unauth GET /api/models, got {status} {content_type}")
            unauth_json = json.loads(raw.decode("utf-8"))
            if "code" not in unauth_json:
                raise RuntimeError("Expected JSON error code in unauth GET /api/models response")
            print("PASS smoke unauth GET /api/models -> 401 JSON", flush=True)

            json_headers = {"Content-Type": "application/json", "X-Chat-Request": "1"}
            reg_body = json.dumps({"username": username, "password": user_password}).encode("utf-8")
            status, content_type, _cookies, raw = _http_request(
                port, "POST", "/api/auth/register", body=reg_body, headers=json_headers
            )
            if status not in (200, 201) or "application/json" not in content_type:
                raise RuntimeError(f"POST /api/auth/register failed: HTTP {status} {content_type}")
            reg_json = json.loads(raw.decode("utf-8"))
            if reg_json.get("user", {}).get("username") != username:
                raise RuntimeError("POST /api/auth/register did not return expected username")
            print(f"PASS smoke POST /api/auth/register -> {status}", flush=True)

            login_body = json.dumps({"identifier": username, "password": user_password}).encode("utf-8")
            status, content_type, set_cookies, _raw = _http_request(
                port, "POST", "/api/auth/login", body=login_body, headers=json_headers
            )
            if status != 200 or "application/json" not in content_type:
                raise RuntimeError(f"POST /api/auth/login failed: HTTP {status} {content_type}")
            session_token = _extract_session_cookie(set_cookies, cookie_name)
            masked_secrets = (*masked_secrets, session_token)
            print("PASS smoke POST /api/auth/login -> 200 + session cookie", flush=True)

            status, content_type, _cookies, raw = _http_request(
                port,
                "GET",
                "/api/models",
                headers={"Cookie": f"{cookie_name}={session_token}"},
            )
            if status != 200 or "application/json" not in content_type:
                raise RuntimeError(f"Authenticated GET /api/models failed: HTTP {status} {content_type}")
            models_json = json.loads(raw.decode("utf-8"))
            model_names = [entry.get("model") for entry in models_json.get("models", [])]
            if "example-model" not in model_names:
                raise RuntimeError(f"Authenticated GET /api/models missing 'example-model': {model_names!r}")
            print("PASS smoke auth GET /api/models -> 200 JSON (example-model)", flush=True)
        except Exception:
            body_failed = True
            try:
                logs = subprocess.run(
                    [*compose_cmd, "logs", "--no-color", "server"],
                    cwd=tmp_dir,
                    capture_output=True,
                    text=True,
                    timeout=30,
                    check=False,
                )
            except (subprocess.SubprocessError, OSError):
                logs = None
            if logs is not None and logs.returncode == 0:
                combined = _redact_secrets((logs.stdout or "") + (logs.stderr or ""), masked_secrets).strip()
                if combined:
                    print(f"[smoke] server container logs:\n{combined}", file=sys.stderr, flush=True)
            raise
        finally:
            down_res = subprocess.run(
                [*compose_cmd, "down", "-v", "--remove-orphans"],
                cwd=tmp_dir,
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
            )
            if down_res.returncode != 0:
                err = _redact_secrets(down_res.stderr or down_res.stdout, masked_secrets).strip()
                if not body_failed:
                    raise RuntimeError(f"docker compose down failed: {err}")
                print(f"[smoke] warning: docker compose down failed: {err}", file=sys.stderr, flush=True)


def _write_github_output(path: Path, tag_info: dict) -> None:
    lines = [
        f"tag={tag_info['tag']}",
        f"version={tag_info['version']}",
        f"major_minor={tag_info['major_minor']}",
        f"prerelease={'true' if tag_info['prerelease'] else 'false'}",
        "image_tags<<EOF",
        *tag_info["image_tags"],
        "EOF",
        "",
    ]
    with path.open("a", encoding="utf-8") as fh:
        fh.write("\n".join(lines))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)

    check_parser = subparsers.add_parser("check", help="Validate templates, frontend assets, and compose files")
    check_parser.add_argument("--root", type=Path, default=ROOT, help="Repository root path")

    tags_parser = subparsers.add_parser("tags", help="Validate release tag and emit GHCR image tags")
    tags_parser.add_argument("--tag", required=True, help="Release tag (vX.Y.Z or vX.Y.Z-prerelease)")
    tags_parser.add_argument("--image", default=DEFAULT_IMAGE, help="Target OCI image repository")
    tags_parser.add_argument("--github-output", type=Path, help="Optional $GITHUB_OUTPUT file to append outputs")

    pkg_parser = subparsers.add_parser("package", help="Build allowlisted release tarball and SHA256SUMS.txt")
    pkg_parser.add_argument("--tag", required=True, help="Release tag (vX.Y.Z or vX.Y.Z-prerelease)")
    pkg_parser.add_argument("--output-dir", type=Path, required=True, help="Directory for output release files")
    pkg_parser.add_argument("--root", type=Path, default=ROOT, help="Repository root path")

    smoke_parser = subparsers.add_parser("smoke", help="Run container image hygiene and standalone compose smoke test")
    smoke_parser.add_argument("--image", required=True, help="Docker image reference to test")
    smoke_parser.add_argument("--root", type=Path, default=ROOT, help="Repository root path")

    args = parser.parse_args(argv)
    try:
        if args.command == "check":
            errors = check_repo(args.root)
            if errors:
                for err in errors:
                    print(f"ERROR: {err}", file=sys.stderr)
                return 1
            print("PASS release checks", flush=True)
            return 0

        if args.command == "tags":
            info = parse_release_tag(args.tag, image=args.image)
            if args.github_output is not None:
                _write_github_output(args.github_output, info)
            print(json.dumps(info, indent=2), flush=True)
            return 0

        if args.command == "package":
            archive_path, checksum_path = build_release_bundle(args.root, args.tag, args.output_dir)
            print(f"Created {archive_path}", flush=True)
            print(f"Created {checksum_path}", flush=True)
            return 0

        if args.command == "smoke":
            run_container_smoke(args.root, args.image)
            return 0
    except (ValueError, RuntimeError, FileNotFoundError, subprocess.TimeoutExpired, OSError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
