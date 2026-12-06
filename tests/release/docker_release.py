#!/usr/bin/env python3
"""Unit tests for release validation, tag parsing, and deploy bundle packaging."""

import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "release-bundle.py"
spec = importlib.util.spec_from_file_location("release_bundle", SCRIPT)
release_bundle = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = release_bundle
spec.loader.exec_module(release_bundle)

parse_release_tag = release_bundle.parse_release_tag
check_repo = release_bundle.check_repo
build_release_bundle = release_bundle.build_release_bundle

REQUIRED_FRONTEND_FILES = (
    "frontend/index.html",
    "frontend/admin.html",
    "frontend/favicon.svg",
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

ALLOWLIST_STATIC_FILES = (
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


def copy_repo_subset(dest: Path) -> list[str]:
    """Copy tracked templates, SQL, compose files, and runtime frontend assets to dest."""
    migration_rels = sorted(
        p.relative_to(ROOT).as_posix() for p in (ROOT / "backend" / "db" / "migrations").glob("*.sql")
    )
    font_rels = sorted(
        p.relative_to(ROOT).as_posix() for p in (ROOT / "frontend" / "vendor" / "fonts").glob("KaTeX_*.woff2")
    )
    for rel in (*ALLOWLIST_STATIC_FILES, *migration_rels, *REQUIRED_FRONTEND_FILES, *font_rels):
        src = ROOT / rel
        target = dest / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, target)
    return migration_rels


class ReleaseBundleTest(unittest.TestCase):
    def test_parse_stable_tag(self):
        info = parse_release_tag("v1.2.3")
        self.assertEqual(info["tag"], "v1.2.3")
        self.assertEqual(info["version"], "1.2.3")
        self.assertEqual(info["major_minor"], "1.2")
        self.assertIs(info["prerelease"], False)
        self.assertEqual(
            info["image_tags"],
            [
                "ghcr.io/furina1365/chat:v1.2.3",
                "ghcr.io/furina1365/chat:1.2.3",
                "ghcr.io/furina1365/chat:1.2",
                "ghcr.io/furina1365/chat:latest",
            ],
        )

    def test_parse_prerelease_tag(self):
        info = parse_release_tag("v0.2.0-rc.1")
        self.assertEqual(info["tag"], "v0.2.0-rc.1")
        self.assertEqual(info["version"], "0.2.0-rc.1")
        self.assertEqual(info["major_minor"], "0.2")
        self.assertIs(info["prerelease"], True)
        self.assertEqual(
            info["image_tags"],
            [
                "ghcr.io/furina1365/chat:v0.2.0-rc.1",
                "ghcr.io/furina1365/chat:0.2.0-rc.1",
            ],
        )

    def test_parse_invalid_tags(self):
        for bad in ("v1.2", "vtest", "1.2.3", "v1.2.3_bad", "", "v1.2.3\n"):
            with self.subTest(tag=bad), self.assertRaises(ValueError):
                parse_release_tag(bad)

    def test_check_repo_passes_on_current_repo(self):
        self.assertEqual(check_repo(ROOT), [])

    def test_check_repo_rejects_read_only_library_volume(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            compose = tmp_root / "compose.standalone.yaml"
            text = compose.read_text(encoding="utf-8")
            compose.write_text(text.replace("library_data:/app/data/library", "library_data:/app/data/library:ro"), encoding="utf-8")
            self.assertIn(
                "compose.standalone.yaml: must mount the library_data volume at /app/data/library with write access",
                check_repo(tmp_root),
            )

    def test_check_repo_detects_key_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            standalone_path = tmp_root / "config.standalone.json.example"
            cfg = json.loads(standalone_path.read_text(encoding="utf-8"))
            del cfg["auth"]["registration_enabled"]
            standalone_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")

            errors = check_repo(tmp_root)
            self.assertTrue(errors)
            self.assertIn("auth.registration_enabled", "\n".join(errors))

    def test_check_repo_detects_non_allowed_value_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            standalone_path = tmp_root / "config.standalone.json.example"
            cfg = json.loads(standalone_path.read_text(encoding="utf-8"))
            cfg["server"]["port"] = 18080
            standalone_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")

            errors = check_repo(tmp_root)
            self.assertTrue(errors)
            self.assertIn("server.port", "\n".join(errors))

    def test_check_repo_rejects_leaked_secrets_and_models(self):
        mutations = {
            "enable_test_routes_true": (
                "config.json.example",
                lambda cfg: cfg["server"].__setitem__("enable_test_routes", True),
            ),
            "enable_test_routes_int": (
                "config.json.example",
                lambda cfg: cfg["server"].__setitem__("enable_test_routes", 0),
            ),
            "unapproved_api_key": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("api_key", "unapproved-model-key"),
            ),
            "bare_api_key": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("api_key", "replace-with-your-"),
            ),
            "unapproved_model": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("model", "unapproved-model"),
            ),
            "bare_model": ("config.json.example", lambda cfg: cfg["models"][0].__setitem__("model", "example-")),
            "unapproved_provider": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("provider", "unapproved-provider"),
            ),
            "bare_provider": ("config.json.example", lambda cfg: cfg["models"][0].__setitem__("provider", "example-")),
            "non_invalid_base_url": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("base_url", "https://api.example.com/v1"),
            ),
            "bare_invalid_base_url": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("base_url", "https://.invalid/v1"),
            ),
            "empty_label_invalid_base_url": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("base_url", "https://foo..invalid/v1"),
            ),
            "non_empty_admin_hash": (
                "config.standalone.json.example",
                lambda cfg: cfg["auth"].__setitem__("admin_password_hash", "scrypt$32768$8$3$abc$def"),
            ),
            "bare_auth_key_namespace": (
                "config.json.example",
                lambda cfg: cfg["auth"].__setitem__("key_namespace", "example:"),
            ),
            "bare_auth_session_namespace": (
                "config.json.example",
                lambda cfg: cfg["auth"].__setitem__("session_namespace", "example:"),
            ),
            "bare_auth_cookie_name": (
                "config.json.example",
                lambda cfg: cfg["auth"].__setitem__("cookie_name", "example_"),
            ),
            "bare_email_key_namespace": (
                "config.json.example",
                lambda cfg: cfg["email"].__setitem__("key_namespace", "example:"),
            ),
            "mysql_password": (
                "config.json.example",
                lambda cfg: cfg["mysql"].__setitem__("password", "actual-db-password"),
            ),
            "bare_mysql_password": (
                "config.json.example",
                lambda cfg: cfg["mysql"].__setitem__("password", "replace-with-your-"),
            ),
            "redis_username": (
                "config.json.example",
                lambda cfg: cfg["redis"].__setitem__("username", "default"),
            ),
            "redis_password": (
                "config.json.example",
                lambda cfg: cfg["redis"].__setitem__("password", "actual-redis-password"),
            ),
            "smtp_password": (
                "config.json.example",
                lambda cfg: cfg["email"]["smtp"].__setitem__("password", "actual-smtp-password"),
            ),
            "smtp_from_name": (
                "config.json.example",
                lambda cfg: cfg["email"]["smtp"].__setitem__("from_name", "Chat"),
            ),
            "smtp_ca_file": (
                "config.json.example",
                lambda cfg: cfg["email"]["smtp"].__setitem__("ca_file", "/etc/ssl/certs/ca.pem"),
            ),
            "notifications_webhook_url": (
                "config.json.example",
                lambda cfg: cfg["notifications"]["channels"]["critical"].__setitem__(
                    "webhook_url", "https://open.feishu.cn/open-apis/bot/v2/hook/secret"
                ),
            ),
            "notifications_secret": (
                "config.json.example",
                lambda cfg: cfg["notifications"]["channels"]["warning"].__setitem__("secret", "feishu-secret"),
            ),
            "notifications_instance": (
                "config.json.example",
                lambda cfg: cfg["notifications"].__setitem__("instance", "prod-1"),
            ),
            "notifications_summary_send_when_empty": (
                "config.json.example",
                lambda cfg: cfg["notifications"].__setitem__("summary_send_when_empty", True),
            ),
        }

        for name, (rel_file, mutator) in mutations.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory() as tmp:
                tmp_root = Path(tmp)
                copy_repo_subset(tmp_root)
                target = tmp_root / rel_file
                cfg = json.loads(target.read_text(encoding="utf-8"))
                mutator(cfg)
                target.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
                # Keep config parity when mutating config.json.example so sanitization itself is tested.
                if rel_file == "config.json.example":
                    other = tmp_root / "config.standalone.json.example"
                    other_cfg = json.loads(other.read_text(encoding="utf-8"))
                    mutator(other_cfg)
                    other.write_text(json.dumps(other_cfg, indent=2) + "\n", encoding="utf-8")
                self.assertTrue(check_repo(tmp_root), f"Expected check_repo failure for {name}")

        for env_key in ("MYSQL_PASSWORD", "MYSQL_ROOT_PASSWORD"):
            with self.subTest(case=f"env_{env_key}"), tempfile.TemporaryDirectory() as tmp:
                tmp_root = Path(tmp)
                copy_repo_subset(tmp_root)
                env_path = tmp_root / ".env.standalone.example"
                lines = []
                for line in env_path.read_text(encoding="utf-8").splitlines():
                    if line.startswith(f"{env_key}="):
                        lines.append(f"{env_key}=supersecret")
                    else:
                        lines.append(line)
                env_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
                self.assertTrue(check_repo(tmp_root), f"Expected check_repo failure for {env_key}")

    def _assert_template_rejected(self, root: Path, marker: str, diagnostic: str):
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "dist"
            commands = (
                ("check",),
                ("package", "--tag", "v0.1.0", "--output-dir", str(out_dir)),
            )
            for command in commands:
                with self.subTest(command=command[0]):
                    result = subprocess.run(
                        [sys.executable, str(SCRIPT), *command, "--root", str(root)],
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(result.returncode, 1)
                    self.assertIn(diagnostic, result.stderr)
                    self.assertNotIn(marker, result.stdout + result.stderr)
            self.assertFalse(out_dir.exists())

    def test_release_rejects_unapproved_env_content_without_logging_values(self):
        marker = "synthetic-review-marker"
        changes = (
            ("extra key", "", f"UNAPPROVED_API_KEY={marker}\n"),
            ("duplicate key", "MYSQL_PASSWORD=", f"MYSQL_PASSWORD={marker}\nMYSQL_PASSWORD="),
            ("extra comment", "", f"# {marker}\n"),
            ("database user", "MYSQL_USER=chat", f"MYSQL_USER={marker}"),
            ("password with placeholder prefix", "your-mysql-password", f"your-{marker}"),
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_repo_subset(root)
            path = root / ".env.standalone.example"
            original = path.read_text(encoding="utf-8")
            for case, old, new in changes:
                with self.subTest(case=case):
                    updated = original.replace(old, new, 1) if old else original + new
                    path.write_text(updated, encoding="utf-8")
                    self._assert_template_rejected(root, marker, path.name)

    def test_release_rejects_unsafe_json_placeholders_without_logging_values(self):
        marker = "synthetic-review-marker"
        changes = (
            ("URL query", "https://api.example.invalid/v1", f"https://api.example.invalid/v1?token={marker}", "base_url"),
            ("model with placeholder prefix", "example-model", f"example-{marker}", "model"),
            ("key with placeholder prefix", "your-model-api-key", f"your-{marker}", "api_key"),
            ("Turnstile secret", '"secret_key": ""', f'"secret_key": "{marker}"', "auth.turnstile.secret_key"),
            ("namespace with placeholder prefix", "example:auth:account", f"example:{marker}", "key_namespace"),
            ("database username", '"example_user"', f'"{marker}"', "mysql.username"),
            ("duplicate key", '"api_key":', f'"api_key": "{marker}",\n      "api_key":', "duplicate"),
            ("extra shared string field", '"models": [', f'"unapproved": "{marker}",\n  "models": [', "unapproved"),
            ("marker in unapproved key", '"server": {', f'"server": {{\n    "{marker}": 1,', "server"),
            ("string in tuning field", '"port": 53411', f'"port": "{marker}"', "server.port"),
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_repo_subset(root)
            paths = [root / name for name in ("config.json.example", "config.standalone.json.example")]
            originals = [path.read_text(encoding="utf-8") for path in paths]
            for case, old, new, diagnostic in changes:
                with self.subTest(case=case):
                    for path, original in zip(paths, originals):
                        path.write_text(original.replace(old, new, 1), encoding="utf-8")
                    self._assert_template_rejected(root, marker, diagnostic)

    def test_check_repo_rejects_missing_frontend_and_exposed_db_port(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            (tmp_root / "frontend/vendor/THIRD-PARTY-NOTICES.txt").unlink()
            self.assertTrue(check_repo(tmp_root))

        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            (tmp_root / "frontend/src/app.js").write_text("// modified without build\n", encoding="utf-8")
            errors = check_repo(tmp_root)
            self.assertTrue(errors)
            self.assertIn("/src/app.js", "\n".join(errors))

        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            compose_path = tmp_root / "compose.standalone.yaml"
            compose_path.write_text(
                compose_path.read_text(encoding="utf-8") + "    ports:\n      - '3306:3306'\n",
                encoding="utf-8",
            )
            self.assertTrue(check_repo(tmp_root))

    def _assert_bundle_for_tag(self, tag: str):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            tmp_root = tmp_path / "repo"
            out_dir = tmp_path / "dist"
            tmp_root.mkdir()
            migration_rels = copy_repo_subset(tmp_root)

            # Plant forbidden decoy files that must never enter the release archive.
            for decoy, content in (
                ("config.json", '{"decoy": true}\n'),
                (".env", "MYSQL_PASSWORD=decoy\n"),
                ("nginx.conf", "server {}\n"),
                ("compose.build.yaml", "services:\n  server:\n    build: .\n"),
            ):
                (tmp_root / decoy).write_text(content, encoding="utf-8")

            archive_path, checksum_path = build_release_bundle(tmp_root, tag, out_dir)
            self.assertEqual(archive_path, out_dir / f"chat-deploy-{tag}.tar.gz")
            self.assertEqual(checksum_path, out_dir / "SHA256SUMS.txt")
            self.assertTrue(archive_path.is_file())
            self.assertTrue(checksum_path.is_file())

            expected_members = set(ALLOWLIST_STATIC_FILES) | set(migration_rels)
            with tarfile.open(archive_path, "r:gz") as tar:
                members = [m.name for m in tar.getmembers() if m.isfile()]
                self.assertEqual(set(members), expected_members)
                for forbidden in ("config.json", ".env", "nginx.conf", "compose.build.yaml"):
                    self.assertNotIn(forbidden, members)

                for compose_name in ("compose.yaml", "compose.standalone.yaml"):
                    archived_compose = tar.extractfile(compose_name).read().decode("utf-8")
                    self.assertIn(f"ghcr.io/furina1365/chat:${{CHAT_IMAGE_TAG:-{tag}}}", archived_compose)
                    self.assertNotIn("${CHAT_IMAGE_TAG:-latest}", archived_compose)
                    self.assertIn("- library_data:/app/data/library", archived_compose)
                    self.assertRegex(archived_compose, r"(?m)^  library_data: \{\}$")

                for config_name in ("config.json.example", "config.standalone.json.example"):
                    archived_config = json.load(tar.extractfile(config_name))
                    self.assertEqual(archived_config["library"]["storage_dir"], "data/library")

            # Working-tree compose files must remain unmutated.
            for compose_name in ("compose.yaml", "compose.standalone.yaml"):
                repo_compose = (tmp_root / compose_name).read_text(encoding="utf-8")
                self.assertIn("ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}", repo_compose)
                self.assertNotIn(f"${{CHAT_IMAGE_TAG:-{tag}}}", repo_compose)

            digest = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            self.assertEqual(
                checksum_path.read_text(encoding="utf-8"),
                f"{digest}  chat-deploy-{tag}.tar.gz\n",
            )

    def test_build_release_bundle_allowlist_pinning_and_checksum(self):
        self._assert_bundle_for_tag("v0.1.0")

    def test_build_release_bundle_prerelease_tag(self):
        self._assert_bundle_for_tag("v0.1.0-rc.1")

    def test_cli_handles_invalid_tag_and_os_error_without_traceback(self):
        bad_tag = subprocess.run(
            [sys.executable, str(SCRIPT), "tags", "--tag", "invalid-tag"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(bad_tag.returncode, 1)
        self.assertIn("ERROR:", bad_tag.stderr)
        self.assertNotIn("Traceback", bad_tag.stderr)

        with tempfile.TemporaryDirectory() as tmp:
            file_as_dir = Path(tmp) / "not-a-dir"
            file_as_dir.write_text("occupied\n", encoding="utf-8")
            os_err = subprocess.run(
                [sys.executable, str(SCRIPT), "package", "--tag", "v0.1.0", "--output-dir", str(file_as_dir)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(os_err.returncode, 1)
            self.assertIn("ERROR:", os_err.stderr)
            self.assertNotIn("Traceback", os_err.stderr)

    def test_tags_cli_writes_github_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_file = Path(tmp) / "github_output.txt"
            result = subprocess.run(
                [sys.executable, str(SCRIPT), "tags", "--tag", "v1.2.3-rc.1", "--github-output", str(out_file)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            content = out_file.read_text(encoding="utf-8")
            self.assertIn("tag=v1.2.3-rc.1\n", content)
            self.assertIn("version=1.2.3-rc.1\n", content)
            self.assertIn("prerelease=true\n", content)
            self.assertIn(
                "image_tags<<EOF\nghcr.io/furina1365/chat:v1.2.3-rc.1\nghcr.io/furina1365/chat:1.2.3-rc.1\nEOF\n",
                content,
            )


def _extract_job_block(workflow_text: str, job_id: str) -> str:
    pattern = re.compile(
        rf"^  {re.escape(job_id)}:\s*\n(.*?)(?=^  [A-Za-z0-9_-]+:\s*\n|\Z)",
        re.MULTILINE | re.DOTALL,
    )
    match = pattern.search(workflow_text)
    if not match:
        raise AssertionError(f"Missing job {job_id!r} in workflow")
    return match.group(0)


def _extract_run_blocks_fallback(workflow_text: str) -> list[tuple[int, str]]:
    """Extract YAML `run:` command blocks using indentation rules without requiring PyYAML."""
    lines = workflow_text.splitlines()
    blocks: list[tuple[int, str]] = []
    idx = 0
    while idx < len(lines):
        match = re.match(r"^(\s*(?:-\s+)?)run:\s*(.*)$", lines[idx])
        if not match:
            idx += 1
            continue
        key_indent = len(match.group(1))
        rest = match.group(2).strip()
        start_line = idx + 1
        if rest and rest[0] in ("|", ">"):
            block_lines: list[str] = []
            idx += 1
            while idx < len(lines):
                cur = lines[idx]
                if not cur.strip():
                    block_lines.append(cur)
                    idx += 1
                    continue
                cur_indent = len(cur) - len(cur.lstrip(" "))
                if cur_indent <= key_indent:
                    break
                block_lines.append(cur)
                idx += 1
            blocks.append((start_line, "\n".join(block_lines)))
        else:
            blocks.append((start_line, rest))
            idx += 1
    return blocks


class ReleaseWorkflowContractTest(unittest.TestCase):
    WORKFLOW = ROOT / ".github" / "workflows" / "release.yml"

    def _read_workflow(self) -> str:
        self.assertTrue(self.WORKFLOW.is_file(), f"Missing release workflow: {self.WORKFLOW}")
        return self.WORKFLOW.read_text(encoding="utf-8")

    def test_workflow_triggers_permissions_and_concurrency(self):
        text = self._read_workflow()
        self.assertRegex(text, r"(?m)^permissions:\s*\{\s*\}\s*$")
        self.assertRegex(text, r"(?ms)^on:\s*\n\s+push:\s*\n\s+tags:\s*\n\s+-\s*['\"]?v\*['\"]?\s*$")
        self.assertRegex(text, r"(?ms)^concurrency:\s*\n\s+group:\s*release-\$\{\{\s*github\.ref\s*\}\}\s*\n\s+cancel-in-progress:\s*false\s*$")

        build_job = _extract_job_block(text, "build-and-smoke")
        self.assertRegex(build_job, r"(?m)^\s+contents:\s*read\s*$")
        self.assertRegex(build_job, r"(?m)^\s+packages:\s*write\s*$")

        qt_job = _extract_job_block(text, "build-qt")
        self.assertIn("uses: ./.github/workflows/qt-client.yml", qt_job)
        self.assertIn("tag: ${{ github.ref_name }}", qt_job)
        self.assertRegex(qt_job, r"(?m)^\s+contents:\s*read\s*$")

        manifest_job = _extract_job_block(text, "publish-manifest")
        self.assertIn("needs: [build-and-smoke, build-qt]", manifest_job)
        self.assertRegex(manifest_job, r"(?m)^\s+runs-on:\s*ubuntu-24\.04\s*$")
        self.assertRegex(manifest_job, r"(?m)^\s+contents:\s*read\s*$")
        self.assertRegex(manifest_job, r"(?m)^\s+packages:\s*write\s*$")

        release_job = _extract_job_block(text, "create-release")
        self.assertRegex(release_job, r"(?m)^\s+needs:\s*publish-manifest\s*$")
        self.assertRegex(release_job, r"(?m)^\s+runs-on:\s*ubuntu-24\.04\s*$")
        self.assertRegex(release_job, r"(?m)^\s+contents:\s*write\s*$")
        self.assertNotRegex(release_job, r"(?m)^\s+packages:\s*write\s*$")
        self.assertIn("prerelease: ${{ steps.tags.outputs.prerelease }}", release_job)

        deploy_job = _extract_job_block(text, "deploy")
        self.assertRegex(deploy_job, r"(?m)^\s+needs:\s*create-release\s*$")
        self.assertRegex(deploy_job, r"(?m)^\s+contents:\s*read\s*$")
        self.assertIn("needs.create-release.outputs.prerelease != 'true'", deploy_job)
        self.assertIn("uses: ./.github/workflows/deploy.yml", deploy_job)
        self.assertIn("secrets: inherit", deploy_job)

    def test_workflow_matrix_and_oci_metadata(self):
        text = self._read_workflow()
        build_job = _extract_job_block(text, "build-and-smoke")
        manifest_job = _extract_job_block(text, "publish-manifest")
        self.assertRegex(build_job, r"(?ms)platform:\s*linux/amd64\s+arch:\s*amd64\s+runner:\s*ubuntu-24\.04\b")
        self.assertRegex(build_job, r"(?ms)platform:\s*linux/arm64\s+arch:\s*arm64\s+runner:\s*ubuntu-24\.04-arm\b")
        self.assertIn("runs-on: ${{ matrix.runner }}", build_job)
        self.assertIn("scope=chat-${{ matrix.arch }}", build_job)
        self.assertIn("provenance: false", build_job)
        self.assertIn("org.opencontainers.image.version=", build_job)
        self.assertIn("org.opencontainers.image.revision=", build_job)
        self.assertIn("org.opencontainers.image.created=", build_job)
        self.assertEqual(build_job.count("CHAT_BUILD_TAG=${{ github.ref_name }}"), 2)
        self.assertEqual(build_job.count("CHAT_BUILD_COMMIT=${{ github.sha }}"), 2)

        dockerfile = (ROOT / "Dockerfile").read_text(encoding="utf-8")
        self.assertIn("ARG CHAT_BUILD_TAG=dev", dockerfile)
        self.assertIn("ARG CHAT_BUILD_COMMIT=unknown", dockerfile)
        self.assertIn('-DCHAT_BUILD_TAG="${CHAT_BUILD_TAG}"', dockerfile)
        self.assertIn('-DCHAT_BUILD_COMMIT="${CHAT_BUILD_COMMIT}"', dockerfile)

        for key_expr in (
            "index:org.opencontainers.image.title=chat",
            "index:org.opencontainers.image.description=Self-hosted full-stack AI chat server built with C++17 and TypeScript",
            "index:org.opencontainers.image.source=https://github.com/furina1365/chat",
            "index:org.opencontainers.image.version=${IMAGE_VERSION}",
            "index:org.opencontainers.image.revision=${IMAGE_REVISION}",
            "index:org.opencontainers.image.created=${IMAGE_CREATED}",
        ):
            self.assertIn(f'--annotation "{key_expr}"', manifest_job)
        self.assertIn("IMAGE_VERSION: ${{ steps.tags.outputs.version }}", manifest_job)
        self.assertIn("IMAGE_REVISION: ${{ github.sha }}", manifest_job)
        self.assertIn("IMAGE_CREATED: ${{ steps.tags.outputs.created }}", manifest_job)
        self.assertIn("date -u +%Y-%m-%dT%H:%M:%SZ", manifest_job)
        self.assertNotIn("org.opencontainers.image.licenses", text)

    def test_workflow_invokes_release_bundle_and_stays_node_free(self):
        text = self._read_workflow()
        for subcommand in ("tags", "check", "smoke", "package"):
            self.assertRegex(text, rf"python3 scripts/release-bundle\.py {subcommand}\b")
        self.assertNotRegex(text, r"(?i)\b(npm|npx|setup-node)\b")

    def test_workflow_digest_push_manifest_merge_and_github_release(self):
        text = self._read_workflow()
        build_job = _extract_job_block(text, "build-and-smoke")
        manifest_job = _extract_job_block(text, "publish-manifest")
        release_job = _extract_job_block(text, "create-release")

        self.assertIn(
            "outputs: type=image,name=ghcr.io/furina1365/chat,oci-mediatypes=true,push-by-digest=true,name-canonical=true,push=true",
            build_job,
        )
        self.assertIn("oci-mediatypes=true", build_job)
        self.assertIn("steps.push.outputs.digest", build_job)
        self.assertIn("/tmp/digests/${IMAGE_ARCH}.digest", build_job)
        self.assertIn("actions/upload-artifact@v4", build_job)

        self.assertIn("actions/download-artifact@v4", manifest_job)
        self.assertIn("pattern: digest-*", manifest_job)
        self.assertIn("merge-multiple: true", manifest_job)
        self.assertIn("docker buildx imagetools create", manifest_job)
        self.assertIn("ghcr.io/furina1365/chat@", manifest_job)
        self.assertIn("docker buildx imagetools inspect", manifest_job)
        self.assertIn("linux/amd64", manifest_job)
        self.assertIn("linux/arm64", manifest_job)

        self.assertIn("--output-dir dist", release_job)
        self.assertIn("gh ", release_job)
        self.assertIn("release create", release_job)
        self.assertIn("--generate-notes", release_job)
        self.assertIn("--notes-file", release_job)
        self.assertIn("--prerelease", release_job)
        self.assertIn("steps.tags.outputs.prerelease", release_job)
        self.assertIn("GH_TOKEN: ${{ secrets.GITHUB_TOKEN }}", release_job)
        self.assertIn("dist/chat-deploy-${GITHUB_REF_NAME}.tar.gz", release_job)
        self.assertIn("dist/SHA256SUMS.txt", release_job)
        self.assertIn("actions/download-artifact@v7", release_job)
        self.assertIn("pattern: qt-client-*", release_job)
        self.assertIn("for arch in amd64 arm64", release_job)
        self.assertIn("dist/qt/chat-qt-${GITHUB_REF_NAME}-linux-${arch}.deb", release_job)
        self.assertIn('"${qt_packages[@]}"', release_job)

    def test_workflow_yaml_syntax_and_no_run_expression_injection(self):
        text = self._read_workflow()
        fallback_blocks = _extract_run_blocks_fallback(text)
        self.assertTrue(fallback_blocks, "Expected regex fallback to find at least one run: block")
        for lineno, block in fallback_blocks:
            self.assertNotIn("${{", block, f"Direct GHA expression inside run block at line {lineno}")

        synthetic = (
            "    steps:\n"
            "      - name: Bad multiline\n"
            "        run: |\n"
            "          echo ${{ github.event.head_commit.message }}\n"
            "      - run: echo ${{ github.ref }}\n"
        )
        synthetic_blocks = _extract_run_blocks_fallback(synthetic)
        self.assertEqual(len(synthetic_blocks), 2)
        self.assertTrue(all("${{" in blk for _ln, blk in synthetic_blocks))

        if importlib.util.find_spec("yaml") is not None:
            import yaml

            parsed = yaml.safe_load(text)
            self.assertIsInstance(parsed, dict)
            self.assertEqual(parsed.get("permissions"), {})
            triggers = parsed.get("on", parsed.get(True))
            self.assertIsInstance(triggers, dict)
            self.assertIn("v*", triggers["push"]["tags"])
            jobs = parsed["jobs"]
            self.assertEqual(list(jobs.keys()), ["build-and-smoke", "build-qt", "publish-manifest", "create-release", "deploy"])
            self.assertEqual(jobs["build-and-smoke"]["permissions"], {"contents": "read", "packages": "write"})
            self.assertEqual(jobs["publish-manifest"]["permissions"], {"contents": "read", "packages": "write"})
            self.assertEqual(jobs["create-release"]["permissions"], {"contents": "write"})
            self.assertEqual(jobs["deploy"]["permissions"], {"contents": "read"})
            self.assertEqual(jobs["deploy"]["uses"], "./.github/workflows/deploy.yml")
            yaml_run_steps = 0
            for job in jobs.values():
                for step in job.get("steps", []):
                    if "run" in step:
                        yaml_run_steps += 1
                    run_cmd = step.get("run", "")
                    self.assertNotIn("${{", run_cmd, f"Direct GHA expression inside run step: {step.get('name')}")
            self.assertEqual(len(fallback_blocks), yaml_run_steps)


if __name__ == "__main__":
    unittest.main()
