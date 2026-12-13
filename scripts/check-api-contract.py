#!/usr/bin/env python3
"""Zero-cloud static API contract gate: Postman v3 lint, OpenAPI 3.1 lint, and 4-way sync check."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import urllib.parse

from jsonschema import Draft202012Validator
import yaml

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from postman_support import PostmanCliError, find_postman_cli  # noqa: E402

HTTP_METHODS = {"GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"}
TEST_ONLY_ROUTES: set[tuple[str, str]] = {
    ("GET", "/api/hello"),
    ("POST", "/api/echo"),
    ("GET", "/api/test/error"),
}
# Intentional negative method-not-allowed or CORS preflight probes in Postman collections.
NEGATIVE_METHOD_PROBES: set[tuple[str, str]] = {
    ("OPTIONS", "/api/chat"),
    ("PUT", "/api/chat"),
}

ROUTE_CALL_RE = re.compile(
    r'\b(?:route|router\.Add)\s*\(\s*"(GET|POST|PUT|DELETE|PATCH)"\s*,\s*"(/api/[A-Za-z0-9/_-]+)"'
)
DOC_ROUTE_RE = re.compile(r"\b(GET|POST|PUT|DELETE|PATCH)\s+(/api/[A-Za-z0-9/_-]+)\b")


def extract_backend_routes(backend_dir: Path) -> set[tuple[str, str]]:
    routes: set[tuple[str, str]] = set()
    sources = sorted((backend_dir / "core").rglob("*.cc"))
    if not sources:
        raise RuntimeError(f"未在 {backend_dir / 'core'} 找到后端路由源码")
    for source in sources:
        text = source.read_text(encoding="utf-8")
        for method, path in ROUTE_CALL_RE.findall(text):
            routes.add((method.upper(), path))
    return routes


def normalize_api_path(raw_url: str) -> str | None:
    cleaned = raw_url.replace("{{base_url}}", "http://placeholder.invalid")
    parsed = urllib.parse.urlsplit(cleaned)
    path = parsed.path or ""
    if not path.startswith("/api/"):
        return None
    return path


def resolve_local_ref(doc: dict, ref: str) -> object:
    if not ref.startswith("#/"):
        return None
    node: object = doc
    for part in ref[2:].split("/"):
        key = part.replace("~1", "/").replace("~0", "~")
        if isinstance(node, list) and key.isdecimal() and int(key) < len(node):
            node = node[int(key)]
        elif isinstance(node, dict) and key in node:
            node = node[key]
        else:
            return None
    return node


def collect_refs(node: object, out: list[str]) -> None:
    if isinstance(node, dict):
        for key in ("$ref", "$dynamicRef"):
            if isinstance(node.get(key), str):
                out.append(node[key])
        for value in node.values():
            collect_refs(value, out)
    elif isinstance(node, list):
        for item in node:
            collect_refs(item, out)


def validate_openapi_spec(spec_path: Path) -> tuple[dict, set[tuple[str, str]], list[str]]:
    errors: list[str] = []
    routes: set[tuple[str, str]] = set()
    if not spec_path.exists():
        return {}, routes, [f"OpenAPI 文件不存在：{spec_path}"]
    try:
        doc = yaml.safe_load(spec_path.read_text(encoding="utf-8"))
    except yaml.YAMLError as err:
        return {}, routes, [f"OpenAPI YAML 解析失败：{err}"]
    if not isinstance(doc, dict):
        return {}, routes, ["OpenAPI 根节点必须是 YAML mapping"]

    version = str(doc.get("openapi", ""))
    if not version.startswith("3.1."):
        errors.append(f"OpenAPI 版本须为 3.1.x，实际为：{version!r}")
    info = doc.get("info")
    if not isinstance(info, dict) or not info.get("title") or not info.get("version"):
        errors.append("OpenAPI 缺少 info.title 或 info.version")

    paths = doc.get("paths")
    if not isinstance(paths, dict) or not paths:
        errors.append("OpenAPI paths 为空或格式错误")
        return {}, routes, errors

    operation_ids: set[str] = set()
    for path, path_item in paths.items():
        if not isinstance(path_item, dict):
            errors.append(f"OpenAPI path 对象非法：{path}")
            continue
        for method_key, operation in path_item.items():
            method = method_key.upper()
            if method not in HTTP_METHODS:
                continue
            if not isinstance(operation, dict):
                errors.append(f"OpenAPI operation 非法：{method} {path}")
                continue
            routes.add((method, path))
            op_id = operation.get("operationId")
            if not isinstance(op_id, str) or not op_id.strip():
                errors.append(f"OpenAPI 缺少 operationId：{method} {path}")
            elif op_id in operation_ids:
                errors.append(f"OpenAPI operationId 重复：{op_id}")
            else:
                operation_ids.add(op_id)
            responses = operation.get("responses")
            if not isinstance(responses, dict) or not responses:
                errors.append(f"OpenAPI 缺少 responses：{method} {path}")

    refs: list[str] = []
    collect_refs(doc, refs)
    for ref in refs:
        if resolve_local_ref(doc, ref) is None:
            errors.append(f"OpenAPI 存在无法解析的 $ref：{ref}")

    # Never hand a document with unresolved or remote references to the validator.
    return ({} if errors else doc), routes, errors


def validate_example(doc: dict, method: str, path: str, response: dict, file: Path) -> list[str]:
    operation = doc["paths"].get(path, {}).get(method.lower())
    if not operation:
        return [f"{file} {method} {path}：OpenAPI 未声明该接口"]
    status = str(response.get("statusCode", ""))
    label = f"{file} {method} {path} {status}"
    responses = operation["responses"]
    if not re.fullmatch(r"[1-5]\d\d", status):
        return [f"{label}：缺少有效的 statusCode"]
    definition = responses.get(status, responses.get(status[0] + "XX", responses.get("default")))
    seen = set()
    while isinstance(definition, dict) and "$ref" in definition:
        ref = definition["$ref"]
        if ref in seen:
            return [f"{label}：响应 $ref 循环引用 {ref}"]
        seen.add(ref)
        definition = resolve_local_ref(doc, ref)
    if not isinstance(definition, dict):
        return [f"{label}：OpenAPI 未声明该响应"]

    content = definition.get("content", {})
    schema = content.get("application/json", {}).get("schema")
    if schema is None:
        return []
    # A status can also serve SSE or a download. Only skip declared alternatives.
    for header in response.get("headers", []):
        if header.get("key", "").lower() == "content-type":
            media = header["value"].split(";", 1)[0].strip().lower()
            if media != "application/json" and any(t.split(";", 1)[0] == media for t in content):
                return []
    try:
        body = json.loads(response["body"]["content"])
    except (KeyError, TypeError, ValueError) as err:
        return [f"{label}：响应正文不是有效的 JSON：{err}"]

    # Keep the OpenAPI document at the root for nested #/components/... references.
    validator = Draft202012Validator({**doc, "allOf": [schema]})
    return [f"{label} {err.json_path}: {err.message}" for err in validator.iter_errors(body)]


def inspect_postman_collections(
    collections_dir: Path, doc: dict,
) -> tuple[set[tuple[str, str]], set[tuple[str, str]], set[tuple[str, str]], list[str]]:
    errors: list[str] = []
    all_routes: set[tuple[str, str]] = set()
    tested_routes: set[tuple[str, str]] = set()
    example_routes: set[tuple[str, str]] = set()

    legacy_files = sorted(collections_dir.glob("*.postman_collection.json"))
    for legacy in legacy_files:
        errors.append(f"检测到旧版单文件 v2.1 集合，请迁移并移除：{legacy}")

    collection_dirs = sorted(p for p in collections_dir.iterdir() if p.is_dir() and not p.name.startswith("."))
    if not collection_dirs:
        errors.append(f"未在 {collections_dir} 找到任何 Postman v3 集合目录")
        return all_routes, tested_routes, example_routes, errors

    for cdir in collection_dirs:
        for req_file in sorted(cdir.rglob("*.request.yaml")):
            data = yaml.safe_load(req_file.read_text(encoding="utf-8"))
            if not isinstance(data, dict):
                errors.append(f"请求文件格式无效：{req_file}")
                continue
            method = str(data.get("method", "")).upper()
            path = normalize_api_path(str(data.get("url", "")))
            if not path:
                continue
            route = (method, path)
            if route in NEGATIVE_METHOD_PROBES:
                continue
            all_routes.add(route)
            scripts = data.get("scripts") or []
            has_test = any(
                isinstance(s, dict)
                and s.get("type") == "afterResponse"
                and "pm.test(" in str(s.get("code", ""))
                for s in scripts
            )
            if has_test:
                tested_routes.add(route)

        for ex_file in sorted(cdir.rglob("*.example.yaml")):
            data = yaml.safe_load(ex_file.read_text(encoding="utf-8"))
            if not isinstance(data, dict):
                errors.append(f"示例文件格式无效：{ex_file}")
                continue
            req = data.get("request") or {}
            method = str(req.get("method", "")).upper()
            path = normalize_api_path(str(req.get("url", "")))
            if path:
                example_routes.add((method, path))
                if doc and (method, path) not in TEST_ONLY_ROUTES:
                    errors.extend(validate_example(doc, method, path, data.get("response") or {}, ex_file))

    return all_routes, tested_routes, example_routes, errors


def extract_api_doc_routes(api_doc: Path) -> set[tuple[str, str]]:
    if not api_doc.exists():
        raise RuntimeError(f"API 文档不存在：{api_doc}")
    text = api_doc.read_text(encoding="utf-8")
    return {(method.upper(), path) for method, path in DOC_ROUTE_RE.findall(text)}


def run_cli(cmd: list[str], label: str) -> list[str]:
    result = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if result.returncode != 0:
        detail = (result.stdout + "\n" + result.stderr).strip()
        return [f"{label} 失败（退出码 {result.returncode}）：\n{detail}"]
    print(f"  [OK] {label}", flush=True)
    return []


def format_routes(routes: set[tuple[str, str]]) -> str:
    return ", ".join(f"{m} {p}" for m, p in sorted(routes))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--postman", help="Path to Postman CLI executable (not Postman Desktop)")
    parser.add_argument("--skip-cli-lint", action="store_true", help="Skip Postman CLI lint (testing helper)")
    parser.add_argument("--backend-dir", type=Path, default=ROOT / "backend")
    parser.add_argument("--collections-dir", type=Path, default=ROOT / "postman/collections")
    parser.add_argument("--environments-dir", type=Path, default=ROOT / "postman/environments")
    parser.add_argument("--openapi", type=Path, default=ROOT / "postman/specs/chat.openapi.yaml")
    parser.add_argument("--api-doc", type=Path, default=ROOT / "docs/api.md")
    args = parser.parse_args()

    errors: list[str] = []

    # 1. Postman CLI structural lint (collections, environments, and offline OpenAPI syntax)
    if not args.skip_cli_lint:
        try:
            postman_cli, version = find_postman_cli(args.postman)
        except PostmanCliError as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2
        print(f"==> Postman CLI {version} 离线结构校验", flush=True)
        collection_dirs = sorted(
            p for p in args.collections_dir.iterdir() if p.is_dir() and not p.name.startswith(".")
        )
        for cdir in collection_dirs:
            errors.extend(
                run_cli(
                    [postman_cli, "collection", "lint", str(cdir), "-f", "warning"],
                    f"collection lint ({cdir.name})",
                )
            )
        errors.extend(
            run_cli(
                [postman_cli, "environment", "lint", str(args.environments_dir), "--fail-severity", "warning"],
                "environment lint",
            )
        )
        errors.extend(
            run_cli(
                [
                    postman_cli,
                    "spec",
                    "lint",
                    str(args.openapi),
                    "--no-report-events",
                    "--issueType",
                    "syntax",
                    "-f",
                    "error",
                ],
                f"spec lint ({args.openapi.name})",
            )
        )

    # 2. Structural OpenAPI 3.1 validation & 4-way consistency check
    print("==> 四方静态契约一致性校验（后端路由 ↔ OpenAPI 3.1 ↔ Postman v3 ↔ docs/api.md）", flush=True)
    backend_routes = extract_backend_routes(args.backend_dir)
    missing_test_allowlist = TEST_ONLY_ROUTES - backend_routes
    if missing_test_allowlist:
        errors.append(f"测试路由白名单与后端不一致，以下路由未在后端找到：{format_routes(missing_test_allowlist)}")
    prod_routes = backend_routes - TEST_ONLY_ROUTES

    doc, openapi_routes, spec_errors = validate_openapi_spec(args.openapi)
    errors.extend(spec_errors)

    pm_routes, pm_tested, pm_examples, pm_errors = inspect_postman_collections(args.collections_dir, doc)
    errors.extend(pm_errors)

    doc_routes = extract_api_doc_routes(args.api_doc)

    # Backend <-> OpenAPI (exact parity on production routes)
    if prod_routes - openapi_routes:
        errors.append(f"OpenAPI 缺失生产路由：{format_routes(prod_routes - openapi_routes)}")
    if openapi_routes - prod_routes:
        errors.append(f"OpenAPI 包含多余或测试路由：{format_routes(openapi_routes - prod_routes)}")

    # Backend <-> Postman v3 (exact parity on all routes + assertions + examples on all production routes)
    if backend_routes - pm_routes:
        errors.append(f"Postman v3 集合缺失后端路由：{format_routes(backend_routes - pm_routes)}")
    if pm_routes - backend_routes:
        errors.append(f"Postman v3 集合包含后端不存在的过时路由：{format_routes(pm_routes - backend_routes)}")
    if backend_routes - pm_tested:
        errors.append(f"Postman v3 集合以下路由缺少 pm.test 断言：{format_routes(backend_routes - pm_tested)}")
    if prod_routes - pm_examples:
        errors.append(f"Postman v3 集合以下生产路由缺少 Saved Example：{format_routes(prod_routes - pm_examples)}")

    # Backend <-> docs/api.md (exact parity on all routes)
    if backend_routes - doc_routes:
        errors.append(f"docs/api.md 缺失后端路由：{format_routes(backend_routes - doc_routes)}")
    if doc_routes - backend_routes:
        errors.append(f"docs/api.md 包含后端不存在的过时路由：{format_routes(doc_routes - backend_routes)}")

    if errors:
        print("\n静态契约校验失败：", file=sys.stderr)
        for idx, msg in enumerate(errors, 1):
            print(f"  {idx}. {msg}", file=sys.stderr)
        return 1

    print(
        f"  [OK] 全部对齐：后端 {len(backend_routes)} 路由"
        f"（生产 {len(prod_routes)} + 测试 {len(TEST_ONLY_ROUTES)}），"
        f"OpenAPI {len(openapi_routes)} 生产路由，"
        f"Postman 覆盖 {len(pm_routes)} 路由（断言 {len(pm_tested)}，示例 {len(pm_examples)}），"
        f"docs/api.md {len(doc_routes)} 路由。",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
