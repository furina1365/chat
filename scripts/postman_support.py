"""Shared Postman CLI discovery, desktop-app safeguard, and run report helpers."""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import yaml

ROOT = Path(__file__).resolve().parents[1]
INSTALL_HINT = (
    "请安装官方 Postman CLI（例如 `npm install -g postman-cli` 或 "
    "`curl -o- https://dl-cli.pstmn.io/install/unix.sh | sh`），"
    "并通过 `--postman <path>` 或环境变量 `POSTMAN_CLI` 指定 CLI 路径。"
)
SEMVER_RE = re.compile(r"^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$")


class PostmanCliError(RuntimeError):
    """Raised when Postman CLI is missing or points to the Desktop GUI app."""


def is_postman_desktop(candidate: str | Path) -> bool:
    """Detect the Electron Postman Desktop binary before executing it."""
    path = Path(candidate)
    try:
        resolved = path.resolve(strict=False)
    except OSError:
        resolved = path
    parts_lower = [part.lower() for part in resolved.parts]
    if (resolved.parent / "resources" / "app.asar").exists():
        return True
    if resolved.name == "Postman" and "node_modules" not in parts_lower:
        return True
    if any(part.endswith(".app") and "postman" in part for part in parts_lower):
        return True
    return False


def verify_postman_cli(candidate: str | Path) -> tuple[str, str]:
    """Verify a candidate executable is Postman CLI and return (path, version)."""
    raw = str(candidate)
    resolved_exe = shutil.which(raw) if os.sep not in raw else raw
    if not resolved_exe or not Path(resolved_exe).exists():
        raise PostmanCliError(f"未找到指定的 Postman CLI 可执行文件：{raw}\n{INSTALL_HINT}")
    if is_postman_desktop(resolved_exe):
        raise PostmanCliError(
            f"检测到 Postman 桌面客户端而非 Postman CLI：{resolved_exe} -> {Path(resolved_exe).resolve()}\n"
            f"为避免误拉起桌面 GUI，已中止执行。{INSTALL_HINT}"
        )
    try:
        result = subprocess.run(
            [resolved_exe, "--version"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=15,
        )
    except subprocess.TimeoutExpired:
        raise PostmanCliError(
            f"检查 Postman CLI 版本超时：{resolved_exe}（请确认它不是桌面客户端）。\n{INSTALL_HINT}"
        ) from None
    except OSError as error:
        raise PostmanCliError(f"无法执行 Postman CLI（{resolved_exe}）：{error}\n{INSTALL_HINT}") from None

    combined = "\n".join(line.strip() for line in (result.stdout + "\n" + result.stderr).splitlines() if line.strip())
    if "Booting Postman" in combined or "DevTools listening" in combined:
        raise PostmanCliError(
            f"检测到 Postman 桌面客户端输出而非 Postman CLI：{resolved_exe}\n{INSTALL_HINT}"
        )
    if result.returncode != 0:
        raise PostmanCliError(
            f"Postman CLI 版本检查失败（退出码 {result.returncode}）：{combined}\n{INSTALL_HINT}"
        )
    for line in combined.splitlines():
        if SEMVER_RE.match(line):
            return resolved_exe, line
    raise PostmanCliError(
        f"无法识别 {resolved_exe} 为官方 Postman CLI（输出：{combined[:200]}）。\n{INSTALL_HINT}"
    )


def find_postman_cli(explicit: str | None = None) -> tuple[str, str]:
    """Locate and validate Postman CLI without ever launching Postman Desktop."""
    if explicit:
        return verify_postman_cli(explicit)
    env_cli = os.environ.get("POSTMAN_CLI", "").strip()
    if env_cli:
        return verify_postman_cli(env_cli)

    desktop_hits: list[str] = []
    for name in ("postman-cli", "postman"):
        found = shutil.which(name)
        if not found:
            continue
        if is_postman_desktop(found):
            desktop_hits.append(f"{found} -> {Path(found).resolve()}")
            continue
        return verify_postman_cli(found)

    if desktop_hits:
        raise PostmanCliError(
            "PATH 上仅发现 Postman 桌面客户端（" + ", ".join(desktop_hits) + "），未找到独立的 Postman CLI。\n"
            + INSTALL_HINT
        )
    raise PostmanCliError(f"未在 PATH 上找到 Postman CLI。\n{INSTALL_HINT}")


def load_run_summary(output_dir: Path) -> dict:
    """Load the newest *.collection-run-summary.yaml emitted by `postman collection run --output`."""
    summaries = sorted(
        output_dir.glob("*.collection-run-summary.yaml"),
        key=lambda item: item.stat().st_mtime,
    )
    if not summaries:
        raise RuntimeError(f"未在 {output_dir} 找到 Postman 运行摘要文件 (*.collection-run-summary.yaml)")
    data = yaml.safe_load(summaries[-1].read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise RuntimeError(f"Postman 运行摘要格式异常：{summaries[-1]}")
    return data
