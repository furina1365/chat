#!/usr/bin/env python3
"""Unit tests for scripts/deploy.py and .github/workflows/deploy.yml contract."""

import contextlib
import http.client
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
RELEASE_BUNDLE_PATH = ROOT / "scripts" / "release-bundle.py"
DEPLOY_SCRIPT_PATH = ROOT / "scripts" / "deploy.py"
DEPLOY_WORKFLOW_PATH = ROOT / ".github" / "workflows" / "deploy.yml"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to load module from {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def _write_tar_entries(tar_path: Path, entries: list[tuple[str, bytes, int]]) -> None:
    with tarfile.open(tar_path, "w:gz") as tar:
        for name, data, tar_type in entries:
            info = tarfile.TarInfo(name=name)
            info.type = tar_type
            if tar_type == tarfile.SYMTYPE:
                info.linkname = "/etc/passwd"
                info.size = 0
                tar.addfile(info)
            else:
                info.size = len(data)
                info.mode = 0o644
                tar.addfile(info, io.BytesIO(data))


class FakeHttpResponse:
    def __init__(self, status: int, content_type: str, body: bytes):
        self.status = status
        self._content_type = content_type
        self._body = body

    def getheader(self, name: str, default: str = "") -> str:
        if name.lower() == "content-type":
            return self._content_type
        return default

    def read(self) -> bytes:
        return self._body


class FakeRunner:
    def __init__(self, *, fail_pull: bool = False, timeout_pull_attempts: int = 0, fail_up_once: bool = False):
        self.calls: list[tuple[list[str], Path | None]] = []
        self.fail_pull = fail_pull
        self.timeout_pull_attempts = timeout_pull_attempts
        self.pull_calls = 0
        self.fail_up_once = fail_up_once
        self.up_calls = 0
        self.removed_images: list[str] = []
        self.listed_tags = ["v0.1.0", "v0.1.1", "v0.1.2", "v0.1.3", "v0.1.4", "v0.1.5", "v0.1.6"]

    def __call__(self, cmd: list[str], cwd: Path | None = None, **_kwargs) -> subprocess.CompletedProcess:
        self.calls.append((list(cmd), cwd))
        if cmd[:2] == ["docker", "pull"]:
            self.pull_calls += 1
            if self.pull_calls <= self.timeout_pull_attempts:
                raise subprocess.TimeoutExpired(cmd, _kwargs.get("timeout", 240))
            if self.fail_pull:
                return subprocess.CompletedProcess(cmd, 1, "", "pull failed")
            return subprocess.CompletedProcess(cmd, 0, "pulled\n", "")
        if cmd[:3] == ["docker", "compose", "up"]:
            self.up_calls += 1
            if self.fail_up_once and self.up_calls == 1:
                return subprocess.CompletedProcess(cmd, 1, "", "compose up failed")
            return subprocess.CompletedProcess(cmd, 0, "started\n", "")
        if cmd[:3] == ["docker", "compose", "ps"]:
            return subprocess.CompletedProcess(cmd, 0, "container123\n", "")
        if cmd[:3] == ["docker", "compose", "logs"]:
            return subprocess.CompletedProcess(cmd, 0, "server boot log\n", "")
        if cmd[:2] == ["docker", "images"]:
            return subprocess.CompletedProcess(cmd, 0, "\n".join(self.listed_tags) + "\n", "")
        if cmd[:2] == ["docker", "rmi"]:
            self.removed_images.extend(cmd[2:])
            return subprocess.CompletedProcess(cmd, 0, "", "")
        raise AssertionError(f"Unexpected command: {cmd!r}")


class DeployScriptTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.release_bundle = _load_module("release_bundle_mod", RELEASE_BUNDLE_PATH)
        cls.deploy = _load_module("deploy_mod", DEPLOY_SCRIPT_PATH)

    def _create_deploy_dir(self, base: Path, *, prev_tag: str = "v0.1.5") -> Path:
        deploy_dir = base / "deploy"
        migrations = deploy_dir / "backend" / "db" / "migrations"
        migrations.mkdir(parents=True)
        for src in (ROOT / "backend" / "db" / "migrations").glob("*.sql"):
            (migrations / src.name).write_bytes(src.read_bytes())
        (deploy_dir / "compose.yaml").write_text(
            "name: chat\n\nservices:\n  server:\n"
            f"    image: ghcr.io/furina1365/chat:${{CHAT_IMAGE_TAG:-{prev_tag}}}\n",
            encoding="utf-8",
        )
        (deploy_dir / "config.json").write_text(
            json.dumps({"server": {"port": 54321}, "auth": {"secret": "keep-me"}}),
            encoding="utf-8",
        )
        return deploy_dir

    def test_verify_checksum_accepts_valid_and_rejects_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", tmp_dir)
            self.deploy.verify_checksum(archive, checksum)

            corrupt = tmp_dir / "bad.txt"
            corrupt.write_text(f"{'0' * 64}  {archive.name}\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "checksum mismatch"):
                self.deploy.verify_checksum(archive, corrupt)

            missing = tmp_dir / "missing.txt"
            missing.write_text(f"{'0' * 64}  other.tar.gz\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "No checksum entry"):
                self.deploy.verify_checksum(archive, missing)

    def test_read_verified_archive_rejects_traversal_symlinks_and_forbidden_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            compose_bytes = b"services:\n  server:\n    image: ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-v0.1.6}\n"

            bad_traversal = tmp_dir / "traversal.tar.gz"
            _write_tar_entries(bad_traversal, [("../evil", b"x", tarfile.REGTYPE), ("compose.yaml", compose_bytes, tarfile.REGTYPE)])
            with self.assertRaisesRegex(RuntimeError, "Unsafe"):
                self.deploy.read_verified_archive(bad_traversal, "v0.1.6")

            bad_symlink = tmp_dir / "symlink.tar.gz"
            _write_tar_entries(bad_symlink, [("link", b"", tarfile.SYMTYPE), ("compose.yaml", compose_bytes, tarfile.REGTYPE)])
            with self.assertRaisesRegex(RuntimeError, "Unsupported tar entry"):
                self.deploy.read_verified_archive(bad_symlink, "v0.1.6")

            bad_secret = tmp_dir / "secret.tar.gz"
            _write_tar_entries(bad_secret, [("config.json", b"{}", tarfile.REGTYPE), ("compose.yaml", compose_bytes, tarfile.REGTYPE)])
            with self.assertRaisesRegex(RuntimeError, "Forbidden"):
                self.deploy.read_verified_archive(bad_secret, "v0.1.6")

            bad_tag = tmp_dir / "wrong-tag.tar.gz"
            _write_tar_entries(
                bad_tag,
                [("compose.yaml", b"services:\n  server:\n    image: ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-v0.1.5}\n", tarfile.REGTYPE)],
            )
            with self.assertRaisesRegex(RuntimeError, "does not target"):
                self.deploy.read_verified_archive(bad_tag, "v0.1.6")

    def test_deploy_happy_path_preserves_config_and_prunes_old_images(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            runner = FakeRunner()

            seen_ports: list[int] = []

            def fake_http(port: int, path: str):
                seen_ports.append(port)
                if path == "/":
                    return 200, "text/html; charset=utf-8", b"<!doctype html><html></html>"
                if path == "/api/models":
                    return 401, "application/json", b'{"code":"unauthenticated"}'
                raise AssertionError(f"Unexpected path: {path}")

            result = self.deploy.deploy_release(
                deploy_dir=deploy_dir,
                archive_path=archive,
                checksums_path=checksum,
                tag="v0.1.6",
                runner=runner,
                http_get=fake_http,
                sleep=lambda _s: None,
            )

            self.assertEqual(result["previous_tag"], "v0.1.5")
            self.assertEqual(result["tag"], "v0.1.6")
            self.assertEqual(seen_ports, [54321, 54321])
            self.assertEqual(
                json.loads((deploy_dir / "config.json").read_text(encoding="utf-8")),
                {"server": {"port": 54321}, "auth": {"secret": "keep-me"}},
            )
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.6}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))
            backups = list((deploy_dir / ".deploy-backups").iterdir())
            self.assertEqual(len(backups), 1)
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.5}", (backups[0] / "compose.yaml").read_text(encoding="utf-8"))
            self.assertEqual(
                runner.calls[0][0],
                ["docker", "pull", "ghcr.io/furina1365/chat:v0.1.6"],
            )
            self.assertIn("ghcr.io/furina1365/chat:v0.1.0", runner.removed_images)
            self.assertIn("ghcr.io/furina1365/chat:v0.1.2", runner.removed_images)
            self.assertNotIn("ghcr.io/furina1365/chat:v0.1.5", runner.removed_images)
            self.assertNotIn("ghcr.io/furina1365/chat:v0.1.6", runner.removed_images)

    def test_deploy_aborts_on_new_migration_without_mutating_host_until_allowed(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            # Remove one migration on host to simulate a brand-new SQL migration in release bundle.
            removed = sorted((deploy_dir / "backend" / "db" / "migrations").glob("*.sql"))[-1]
            removed.unlink()

            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            runner = FakeRunner()

            with self.assertRaisesRegex(RuntimeError, removed.name):
                self.deploy.deploy_release(
                    deploy_dir=deploy_dir,
                    archive_path=archive,
                    checksums_path=checksum,
                    tag="v0.1.6",
                    runner=runner,
                    sleep=lambda _s: None,
                )
            self.assertEqual(runner.calls, [])
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.5}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))

            self.deploy.deploy_release(
                deploy_dir=deploy_dir,
                archive_path=archive,
                checksums_path=checksum,
                tag="v0.1.6",
                allow_new_migrations=True,
                runner=runner,
                http_get=lambda _p, path: (200, "text/html", b"<html></html>") if path == "/" else (401, "application/json", b'{"code":"unauthenticated"}'),
                sleep=lambda _s: None,
            )
            self.assertTrue(removed.is_file())
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.6}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))

    def test_deploy_pull_failure_leaves_existing_compose_and_container_untouched(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            runner = FakeRunner(fail_pull=True)

            with self.assertRaises(self.deploy.PullError):
                self.deploy.deploy_release(
                    deploy_dir=deploy_dir,
                    archive_path=archive,
                    checksums_path=checksum,
                    tag="v0.1.6",
                    runner=runner,
                    sleep=lambda _s: None,
                )
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.5}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))
            self.assertEqual(runner.up_calls, 0)

    def test_pull_retries_after_timeout_and_skip_pull_skips_docker_pull(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)

            retry_runner = FakeRunner(timeout_pull_attempts=1)
            self.deploy.deploy_release(
                deploy_dir=deploy_dir,
                archive_path=archive,
                checksums_path=checksum,
                tag="v0.1.6",
                pull_timeout=120,
                runner=retry_runner,
                http_get=lambda _p, path: (200, "text/html", b"<html>ok</html>")
                if path == "/"
                else (401, "application/json", b'{"code":"unauthenticated"}'),
                sleep=lambda _s: None,
            )
            self.assertEqual(retry_runner.pull_calls, 2)

            timeout_runner = FakeRunner(timeout_pull_attempts=5)
            with self.assertRaisesRegex(self.deploy.PullError, "timed out after 120s"):
                self.deploy.deploy_release(
                    deploy_dir=deploy_dir,
                    archive_path=archive,
                    checksums_path=checksum,
                    tag="v0.1.6",
                    pull_timeout=120,
                    runner=timeout_runner,
                    sleep=lambda _s: None,
                )

            skip_runner = FakeRunner(fail_pull=True)
            self.deploy.deploy_release(
                deploy_dir=deploy_dir,
                archive_path=archive,
                checksums_path=checksum,
                tag="v0.1.6",
                skip_pull=True,
                runner=skip_runner,
                http_get=lambda _p, path: (200, "text/html", b"<html>ok</html>")
                if path == "/"
                else (401, "application/json", b'{"code":"unauthenticated"}'),
                sleep=lambda _s: None,
            )
            self.assertEqual(skip_runner.pull_calls, 0)

    def test_deploy_rolls_back_when_health_check_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            runner = FakeRunner()

            def flaky_http(_port: int, path: str):
                compose_text = (deploy_dir / "compose.yaml").read_text(encoding="utf-8")
                if "v0.1.6" in compose_text:
                    raise OSError("connection refused")
                if path == "/":
                    return 200, "text/html", b"<html>ok</html>"
                return 401, "application/json", b'{"code":"unauthenticated"}'

            with self.assertRaisesRegex(RuntimeError, "rolled back"):
                self.deploy.deploy_release(
                    deploy_dir=deploy_dir,
                    archive_path=archive,
                    checksums_path=checksum,
                    tag="v0.1.6",
                    health_timeout=1,
                    runner=runner,
                    http_get=flaky_http,
                    sleep=lambda _s: None,
                )

            self.assertEqual(runner.up_calls, 2)
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.5}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))

    def test_deploy_rolls_back_when_compose_up_fails_and_handles_cli_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            runner = FakeRunner(fail_up_once=True)

            with self.assertRaisesRegex(RuntimeError, "rolled back to v0.1.5"):
                self.deploy.deploy_release(
                    deploy_dir=deploy_dir,
                    archive_path=archive,
                    checksums_path=checksum,
                    tag="v0.1.6",
                    health_timeout=1,
                    runner=runner,
                    http_get=lambda _p, path: (200, "text/html", b"<html>ok</html>")
                    if path == "/"
                    else (401, "application/json", b'{"code":"unauthenticated"}'),
                    sleep=lambda _s: None,
                )
            self.assertEqual(runner.up_calls, 2)
            self.assertIn("${CHAT_IMAGE_TAG:-v0.1.5}", (deploy_dir / "compose.yaml").read_text(encoding="utf-8"))

        proc = subprocess.run(
            [
                sys.executable,
                str(DEPLOY_SCRIPT_PATH),
                "--deploy-dir",
                "/tmp/unused",
                "--archive",
                "/tmp/missing.tar.gz",
                "--checksums",
                "/tmp/SHA256SUMS.txt",
                "--tag",
                "bad-tag",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 1)
        self.assertIn("ERROR:", proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            deploy_dir = self._create_deploy_dir(tmp_dir, prev_tag="v0.1.5")
            out_dir = tmp_dir / "out"
            archive, checksum = self.release_bundle.build_release_bundle(ROOT, "v0.1.6", out_dir)
            orig_run = self.deploy.subprocess.run
            orig_sleep = self.deploy.time.sleep
            stderr_buf = io.StringIO()
            try:
                self.deploy.subprocess.run = FakeRunner(timeout_pull_attempts=5)
                self.deploy.time.sleep = lambda _s: None
                with contextlib.redirect_stderr(stderr_buf):
                    exit_code = self.deploy.main(
                        [
                            "--deploy-dir",
                            str(deploy_dir),
                            "--archive",
                            str(archive),
                            "--checksums",
                            str(checksum),
                            "--tag",
                            "v0.1.6",
                            "--pull-timeout",
                            "1",
                        ]
                    )
            finally:
                self.deploy.subprocess.run = orig_run
                self.deploy.time.sleep = orig_sleep
            self.assertEqual(exit_code, 3)
            self.assertIn("ERROR: docker pull ghcr.io/furina1365/chat:v0.1.6 failed: timed out after 1s", stderr_buf.getvalue())


class DeployWorkflowContractTest(unittest.TestCase):
    def test_deploy_workflow_contract(self):
        self.assertTrue(DEPLOY_WORKFLOW_PATH.is_file(), f"Missing workflow: {DEPLOY_WORKFLOW_PATH}")
        text = DEPLOY_WORKFLOW_PATH.read_text(encoding="utf-8")
        self.assertRegex(text, r"(?m)^permissions:\s*\{\s*\}\s*$")
        self.assertIn("workflow_call:", text)
        self.assertIn("workflow_dispatch:", text)
        self.assertIn("environment: production", text)
        self.assertIn("group: deploy-production", text)
        self.assertIn("StrictHostKeyChecking=yes", text)
        self.assertIn("secrets.DEPLOY_DIR", text)
        self.assertIn("secrets.DEPLOY_SSH_KEY", text)
        self.assertIn("secrets.DEPLOY_SSH_KNOWN_HOSTS", text)
        self.assertIn('--deploy-dir $(printf \'%q\' "${DEPLOY_DIR}")', text)
        self.assertIn("--skip-pull", text)
        self.assertIn("docker load", text)
        self.assertIn("scripts/deploy.py", text)

        if importlib.util.find_spec("yaml") is not None:
            import yaml

            parsed = yaml.safe_load(text)
            self.assertEqual(parsed.get("permissions"), {})
            jobs = parsed["jobs"]
            self.assertEqual(list(jobs.keys()), ["deploy"])
            self.assertEqual(jobs["deploy"]["permissions"], {"contents": "read"})
            self.assertEqual(jobs["deploy"]["environment"], "production")
            for step in jobs["deploy"]["steps"]:
                self.assertNotIn("${{", step.get("run", ""), f"Direct GHA expression inside run step: {step.get('name')}")


if __name__ == "__main__":
    unittest.main()
