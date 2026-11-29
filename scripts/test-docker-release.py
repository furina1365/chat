#!/usr/bin/env python3
"""Unit tests for release validation, tag parsing, and deploy bundle packaging."""

import hashlib
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = Path(__file__).with_name("release-bundle.py")
RELEASE_BUNDLE = runpy.run_path(str(SCRIPT))

parse_release_tag = RELEASE_BUNDLE["parse_release_tag"]
check_repo = RELEASE_BUNDLE["check_repo"]
build_release_bundle = RELEASE_BUNDLE["build_release_bundle"]

REQUIRED_FRONTEND_FILES = (
    "frontend/index.html",
    "frontend/admin.html",
    "frontend/favicon.svg",
    "frontend/src/app.js",
    "frontend/src/styles.css",
    "frontend/src/admin.js",
    "frontend/src/admin.css",
    "frontend/vendor/markdown.js",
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

    def test_check_repo_detects_key_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            standalone_path = tmp_root / "config.standalone.json.example"
            cfg = json.loads(standalone_path.read_text(encoding="utf-8"))
            cfg["auth"]["unexpected_extra_key"] = True
            standalone_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")

            errors = check_repo(tmp_root)
            self.assertTrue(errors)
            self.assertIn("unexpected_extra_key", "\n".join(errors))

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
            "real_api_key": ("config.json.example", lambda cfg: cfg["models"][0].__setitem__("api_key", "sk-live-123")),
            "real_model": ("config.json.example", lambda cfg: cfg["models"][0].__setitem__("model", "deepseek-reasoner")),
            "real_provider": ("config.json.example", lambda cfg: cfg["models"][0].__setitem__("provider", "openai")),
            "non_invalid_base_url": (
                "config.json.example",
                lambda cfg: cfg["models"][0].__setitem__("base_url", "https://api.openai.com/v1"),
            ),
            "non_empty_admin_hash": (
                "config.standalone.json.example",
                lambda cfg: cfg["auth"].__setitem__("admin_password_hash", "scrypt$32768$8$3$abc$def"),
            ),
            "mysql_password": (
                "config.json.example",
                lambda cfg: cfg["mysql"].__setitem__("password", "actual-db-password"),
            ),
            "redis_password": (
                "config.json.example",
                lambda cfg: cfg["redis"].__setitem__("password", "actual-redis-password"),
            ),
            "smtp_password": (
                "config.json.example",
                lambda cfg: cfg["email"]["smtp"].__setitem__("password", "actual-smtp-password"),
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

    def test_check_repo_rejects_missing_frontend_and_exposed_db_port(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            (tmp_root / "frontend/vendor/THIRD-PARTY-NOTICES.txt").unlink()
            self.assertTrue(check_repo(tmp_root))

        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            copy_repo_subset(tmp_root)
            compose_path = tmp_root / "compose.standalone.yaml"
            compose_path.write_text(
                compose_path.read_text(encoding="utf-8") + "    ports:\n      - '3306:3306'\n",
                encoding="utf-8",
            )
            self.assertTrue(check_repo(tmp_root))

    def test_build_release_bundle_allowlist_pinning_and_checksum(self):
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

            archive_path, checksum_path = build_release_bundle(tmp_root, "v0.1.0", out_dir)
            self.assertEqual(archive_path, out_dir / "chat-deploy-v0.1.0.tar.gz")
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
                    self.assertIn("ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-v0.1.0}", archived_compose)
                    self.assertNotIn("${CHAT_IMAGE_TAG:-latest}", archived_compose)

            # Working-tree compose files must remain unmutated.
            for compose_name in ("compose.yaml", "compose.standalone.yaml"):
                repo_compose = (tmp_root / compose_name).read_text(encoding="utf-8")
                self.assertIn("ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}", repo_compose)
                self.assertNotIn("${CHAT_IMAGE_TAG:-v0.1.0}", repo_compose)

            digest = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            self.assertEqual(
                checksum_path.read_text(encoding="utf-8"),
                f"{digest}  chat-deploy-v0.1.0.tar.gz\n",
            )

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


if __name__ == "__main__":
    unittest.main()
