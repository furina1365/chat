# Docker Releases & GitHub Packages (GHCR) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver automated dual-architecture (`linux/amd64` + `linux/arm64`) GHCR Docker image publishing, GitHub Releases with a lightweight deploy bundle, host-DB and standalone Docker Compose stacks, strict secret/placeholder guardrails, and updated deployment docs.

**Architecture:** Refine `Dockerfile` to package only runtime `frontend/` assets with OCI labels; split default `compose.yaml` (GHCR image + host MySQL/Redis), `compose.build.yaml` (local source build override), and `compose.standalone.yaml` (internal bridge network `mysql:8.4` + `redis:8.0-alpine` with zero host DB port exposure). Centralize tag parsing, template parity/sanitization checks, allowlist bundle packaging, and live container smoke testing in a stdlib-only Python CLI (`scripts/release-bundle.py`) invoked both locally and by `.github/workflows/release.yml` on native `ubuntu-24.04` and `ubuntu-24.04-arm` runners.

**Tech Stack:** Docker / Docker Compose, GitHub Actions (`ubuntu-24.04` + `ubuntu-24.04-arm`, Docker Buildx, GHCR), Python 3 stdlib (`unittest`, `tarfile`, `hashlib`, `http.client`, `subprocess`, `tempfile`, `json`), Markdown docs.

**Spec:** `docs/superpowers/specs/2026-11-29-docker-releases-and-packages-design.md`

## Global Constraints

- Image registry & name: `ghcr.io/furina1365/chat`; built with `ubuntu:24.04`, `-DCMAKE_BUILD_TYPE=Release`, `-DNET_BACKEND=reactor` (`epoll`), running as non-root UID/GID `10001` (`server`).
- Target platforms: `linux/amd64` (native `ubuntu-24.04`) and `linux/arm64` (native `ubuntu-24.04-arm`); `furina1365/chat` is already a public repository.
- Release trigger: git tag matching `^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$`; stable `vX.Y.Z` publishes `vX.Y.Z`, `X.Y.Z`, `X.Y`, `latest`; prerelease (`vX.Y.Z-*`) publishes only `vX.Y.Z-*` and `X.Y.Z-*`, never `latest` or `X.Y`, and sets GitHub Release `prerelease: true`.
- Standalone stack: `mysql:8.4` and `redis:8.0-alpine` on private Compose bridge network, zero published host ports for `3306`/`6379`, auto-init `./backend/db/schema.sql`, `server` listening on `0.0.0.0:53411` inside container and mapped to `${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411` on host.
- Secret & internal-name hygiene: never read or copy values from local `config.json`, `nginx.conf`, or `.env`; all committed templates, scripts, tests, and Release bundles must use strictly generic placeholders (`example-provider`, `example-model`, `https://api.example.invalid/v1`, `replace-with-your-*`, `example:auth:*`, `example_chat_session`); no real credentials, internal names, or test model names anywhere in repo, image, CI logs, or tarball.
- Backend auth untouched: container smoke test verifies `GET /` (200 HTML), unauth `GET /api/models` (401 JSON), `POST /api/auth/register` + `POST /api/auth/login` (`Content-Type: application/json`, `X-Chat-Request: 1`) + authenticated `GET /api/models` (200 JSON).
- No root `LICENSE` file exists: do not fabricate `org.opencontainers.image.licenses`.
- Release CI stays Node.js-free; do not touch unrelated working tree files (`GLOSSARY.md`, `docs/agents/`).

## Review Focus

- **Prerelease & malformed tags (`v0.2.0-rc.1`, `v1.2`, `vtest`)**: prerelease must never emit `latest` or `X.Y` and must set `prerelease=true`; malformed tags must fail fast with non-zero exit before build/release. (Pinned in Task 2)
- **Secret / internal model leak in templates**: placing a real API key, non-`.invalid` base URL, non-`example-*` provider/model name, or non-empty SMTP/Redis/admin password in `config.json.example`, `config.standalone.json.example`, or `.env.standalone.example` must fail `release-bundle.py check` and `package`. (Pinned in Task 2)
- **Config key drift between host and standalone templates**: adding, removing, or changing a non-whitelisted key in `config.standalone.json.example` relative to `config.json.example` must fail `release-bundle.py check` with a clear error. (Pinned in Task 2)
- **Standalone compose missing `.env` secrets or leaking host DB ports**: `compose.standalone.yaml` must fail `docker compose config` when `MYSQL_PASSWORD` or `MYSQL_ROOT_PASSWORD` is unset, must never publish `3306`/`6379`, and must default host binding to `127.0.0.1:53411`. (Pinned in Task 1 & Task 2)
- **Local untracked files leaking into Release tarball or mutating working tree**: even when local `config.json`, `.env`, `nginx.conf`, and `compose.build.yaml` exist in the workspace, `release-bundle.py package` must exclude them, pin `${CHAT_IMAGE_TAG:-<tag>}` only inside the archive's `compose*.yaml` (leaving repo files untouched), and produce matching `SHA256SUMS.txt`. (Pinned in Task 2)

---

### File Structure

| Path | Action | Responsibility |
| --- | --- | --- |
| `.gitignore` | Modify | Unignore `.env.standalone.example`, ignore `/config.standalone.json` and `/deploy/release/` |
| `Dockerfile` | Modify | Copy only runtime `frontend/` assets (`Chat.cc` list + `THIRD-PARTY-NOTICES.txt`), drop unused `curl` CLI, add OCI labels |
| `compose.yaml` | Modify | Default host-DB Compose pulling `ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}` (no inline `build:`) |
| `compose.build.yaml` | Create | Developer override adding `build: .` for local source builds |
| `compose.standalone.yaml` | Create | Standalone Compose (`mysql:8.4` + `redis:8.0-alpine` + `server`), private network, auto `schema.sql`, healthchecks |
| `config.standalone.json.example` | Create | Standalone config template matching `config.json.example` keys with 5 bridge-network/DB overrides |
| `.env.standalone.example` | Create | Standalone `.env` template with placeholder MySQL credentials & optional image/listen overrides |
| `scripts/release-bundle.py` | Create | Stdlib CLI: `check`, `tags`, `package`, `smoke` (shared by local verification and GitHub Actions) |
| `scripts/test-docker-release.py` | Create | Stdlib `unittest` regression suite covering `release-bundle.py`, compose invariants, and workflow contract |
| `.github/workflows/release.yml` | Create | Tag-triggered dual-arch native build + smoke test + manifest merge + GitHub Release publishing |
| `docs/deployment.md` | Modify | Document GHCR default deploy, standalone deploy & migrations, local build, offline deploy, first-release GHCR Public note |
| `README.md` | Modify | Update Docker Quick Start for Releases + GHCR images and add Releases/GHCR links |

---

### Task 1: Docker image hygiene, Compose stacks, standalone templates, and `.gitignore`

**Files:**
- Modify: `.gitignore:47-60`
- Modify: `Dockerfile:17-32`
- Modify: `compose.yaml:1-10`
- Create: `compose.build.yaml`
- Create: `compose.standalone.yaml`
- Create: `config.standalone.json.example`
- Create: `.env.standalone.example`

**Interfaces:**
- Produces:
  - `compose.yaml` (`services.server.image: ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}`, `network_mode: host`, `./config.json:/app/config.json:ro`)
  - `compose.build.yaml` (`services.server.build: .`)
  - `compose.standalone.yaml` (`services.mysql`, `services.redis`, `services.server` with `ports: ["${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411"]`, `MYSQL_DATABASE`, `MYSQL_USER`, `MYSQL_PASSWORD:?`, `MYSQL_ROOT_PASSWORD:?`, `./backend/db/schema.sql:/docker-entrypoint-initdb.d/01-schema.sql:ro`)
  - `config.standalone.json.example` (exact key parity with `config.json.example`; differs only on `server.host="0.0.0.0"`, `mysql.host="mysql"`, `mysql.database="chat"`, `mysql.username="chat"`, `redis.host="redis"`)
  - `.env.standalone.example` (`MYSQL_DATABASE=chat`, `MYSQL_USER=chat`, `MYSQL_PASSWORD=replace-with-your-mysql-password`, `MYSQL_ROOT_PASSWORD=replace-with-your-mysql-root-password`)

- [ ] **Step 1: Update `.gitignore`**

Add `/deploy/release/`, `/config.standalone.json`, and `!/config.standalone.json.example` / `!.env.standalone.example` under the deployment packages and local configuration sections of `.gitignore` so `.env.standalone.example` is tracked while `.env`, `.env.*`, `config.json`, and `config.standalone.json` stay ignored.

- [ ] **Step 2: Refine `Dockerfile` runtime stage**

Update `Dockerfile` runtime stage (`FROM ubuntu:24.04 AS runtime`):
- Remove CLI `curl` from `apt-get install` (keep `ca-certificates libcurl4t64 libmysqlclient21 libssl3t64 libstdc++6`).
- Add OCI `LABEL` directives:
  - `org.opencontainers.image.title="chat"`
  - `org.opencontainers.image.description="Self-hosted full-stack AI chat server built with C++17 and TypeScript"`
  - `org.opencontainers.image.source="https://github.com/furina1365/chat"`
- Replace `COPY frontend/ ./frontend/` with explicit copies of only the runtime assets served by `backend/core/Chat.cc` plus license notices:
  - `frontend/index.html`, `frontend/admin.html`, `frontend/favicon.svg` → `./frontend/`
  - `frontend/src/app.js`, `frontend/src/styles.css`, `frontend/src/admin.js`, `frontend/src/admin.css` → `./frontend/src/`
  - `frontend/vendor/` → `./frontend/vendor/`
- Keep `USER server` (UID/GID `10001`), `EXPOSE 53411`, `CMD ["./build/server"]`, and no hardcoded `HEALTHCHECK`.

- [ ] **Step 3: Update `compose.yaml` and create `compose.build.yaml`**

- In `compose.yaml`, set `services.server.image` to `ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}` and remove `build: .`; keep `name: chat`, `restart: unless-stopped`, `network_mode: host`, `volumes: ["./config.json:/app/config.json:ro"]`.
- Create `compose.build.yaml` setting `services.server.build: .` so `docker compose -f compose.yaml -f compose.build.yaml up -d --build` builds locally.

- [ ] **Step 4: Create `compose.standalone.yaml`, `config.standalone.json.example`, and `.env.standalone.example`**

- Create `compose.standalone.yaml` (`name: chat-standalone`) with:
  - `mysql`: `mysql:8.4`, `restart: unless-stopped`, no `ports:`, env `MYSQL_DATABASE=${MYSQL_DATABASE:-chat}`, `MYSQL_USER=${MYSQL_USER:-chat}`, `MYSQL_PASSWORD=${MYSQL_PASSWORD:?Set MYSQL_PASSWORD in .env}`, `MYSQL_ROOT_PASSWORD=${MYSQL_ROOT_PASSWORD:?Set MYSQL_ROOT_PASSWORD in .env}`, volumes `mysql_data:/var/lib/mysql` and `./backend/db/schema.sql:/docker-entrypoint-initdb.d/01-schema.sql:ro`, healthcheck using `MYSQL_PWD="$$MYSQL_PASSWORD" mysqladmin ping -h 127.0.0.1 -u "$$MYSQL_USER" --silent`.
  - `redis`: `redis:8.0-alpine`, `restart: unless-stopped`, no `ports:`, `command: ["redis-server", "--appendonly", "yes"]`, volume `redis_data:/data`, healthcheck `["CMD", "redis-cli", "ping"]`.
  - `server`: `image: ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}`, `restart: unless-stopped`, `depends_on` both `mysql` and `redis` with `condition: service_healthy`, `ports: ["${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411"]`, `volumes: ["./config.json:/app/config.json:ro"]`.
  - Top-level `volumes: mysql_data: {}` and `redis_data: {}`.
- Create `config.standalone.json.example` by copying `config.json.example` verbatim and changing only the 5 standalone values (`server.host: "0.0.0.0"`, `mysql.host: "mysql"`, `mysql.database: "chat"`, `mysql.username: "chat"`, `redis.host: "redis"`). Never read local `config.json`.
- Create `.env.standalone.example` with placeholder `MYSQL_DATABASE=chat`, `MYSQL_USER=chat`, `MYSQL_PASSWORD=replace-with-your-mysql-password`, `MYSQL_ROOT_PASSWORD=replace-with-your-mysql-root-password`, and commented optional `CHAT_IMAGE_TAG`, `CHAT_LISTEN_ADDR`, `CHAT_PORT`.

- [ ] **Step 5: Verify Compose parsing, `.gitignore` rules, and local Docker build**

Run:
```bash
git check-ignore -v .env .env.standalone.example config.json config.standalone.json config.standalone.json.example
docker compose -f compose.yaml config >/dev/null
docker compose -f compose.yaml -f compose.build.yaml config >/dev/null
docker compose -f compose.standalone.yaml --env-file .env.standalone.example config >/dev/null
docker compose -f compose.standalone.yaml --env-file /dev/null config 2>&1 || true
docker build -t chat:dev-check .
```
Expected:
- `.env`, `config.json`, `config.standalone.json` are ignored; `.env.standalone.example` and `config.standalone.json.example` are NOT ignored.
- All three valid `docker compose config` commands exit `0`.
- `compose.standalone.yaml` with `/dev/null` env fails with `Set MYSQL_PASSWORD in .env`.
- `docker build -t chat:dev-check .` exits `0`.

- [ ] **Step 6: Commit Task 1**

```bash
git add .gitignore Dockerfile compose.yaml compose.build.yaml compose.standalone.yaml config.standalone.json.example .env.standalone.example
git commit -m "feat: add GHCR compose stacks and refine runtime Dockerfile"
```

---

### Task 2: Release validation, tag computation, allowlist bundler, and container smoke CLI

**Files:**
- Create: `scripts/test-docker-release.py`
- Create: `scripts/release-bundle.py`

**Interfaces:**
- Consumes: Task 1 files (`compose.yaml`, `compose.standalone.yaml`, `config.standalone.json.example`, `.env.standalone.example`, `Dockerfile`) plus `config.json.example`, `nginx.conf.example`, `backend/db/schema.sql`, `backend/db/migrations/`, `scripts/set-admin-password.py`, `README.md`, `frontend/`.
- Produces (`scripts/release-bundle.py` importable functions & CLI subcommands):
  - `parse_release_tag(tag: str, image: str = "ghcr.io/furina1365/chat") -> dict`: validates `^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$`; returns `{"tag", "version", "major_minor", "prerelease", "image_tags"}` where stable `v1.2.3` yields `["ghcr.io/furina1365/chat:v1.2.3", "ghcr.io/furina1365/chat:1.2.3", "ghcr.io/furina1365/chat:1.2", "ghcr.io/furina1365/chat:latest"]` and prerelease `v1.2.3-rc.1` yields `["ghcr.io/furina1365/chat:v1.2.3-rc.1", "ghcr.io/furina1365/chat:1.2.3-rc.1"]`.
  - `check_repo(root: Path) -> list[str]`: returns list of validation error strings (empty list means pass), checking:
    1. `config.json.example` vs `config.standalone.json.example` exact recursive key parity & only the 5 allowed differences (`server.host`, `mysql.host`, `mysql.database`, `mysql.username`, `redis.host`).
    2. Strict placeholder sanitization on both config templates (`mysql.password.startswith("replace-with-your-")`, `admin_password_hash == ""`, `redis.password == ""`, `email.smtp.password == ""`, `auth.key_namespace.startswith("example:")`, `auth.session_namespace.startswith("example:")`, `email.key_namespace.startswith("example:")`, `auth.cookie_name.startswith("example_")`, every model entry has `provider.startswith("example-")`, `model.startswith("example-")`, `base_url` host ending with `.invalid`, `api_key.startswith("replace-with-your-")`) and `.env.standalone.example` (`MYSQL_PASSWORD` and `MYSQL_ROOT_PASSWORD` start with `replace-with-your-`).
    3. Required `frontend/` runtime assets exist and are non-empty (`index.html`, `admin.html`, `favicon.svg`, `src/app.js`, `src/styles.css`, `src/admin.js`, `src/admin.css`, `vendor/markdown.js`, `vendor/katex.css`, `vendor/THIRD-PARTY-NOTICES.txt`, and at least one `vendor/fonts/KaTeX_*.woff2`).
    4. `compose.yaml` and `compose.standalone.yaml` static guardrails (image points to `ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}`, no `3306:` or `6379:` host port mappings, standalone binds `127.0.0.1` by default and requires `MYSQL_PASSWORD:?` & `MYSQL_ROOT_PASSWORD:?`).
  - `build_release_bundle(root: Path, tag: str, output_dir: Path) -> tuple[Path, Path]`: validates tag & `check_repo(root)`, writes `chat-deploy-<tag>.tar.gz` from explicit allowlist (`compose.yaml`, `compose.standalone.yaml`, `config.json.example`, `config.standalone.json.example`, `.env.standalone.example`, `nginx.conf.example`, `backend/db/schema.sql`, all `backend/db/migrations/*.sql`, `scripts/set-admin-password.py`, `README.md`), replaces `${CHAT_IMAGE_TAG:-latest}` with `${CHAT_IMAGE_TAG:-<tag>}` only inside archived `compose.yaml` and `compose.standalone.yaml`, verifies archive members exclude forbidden files (`config.json`, `.env`, `nginx.conf`, `compose.build.yaml`), and writes `SHA256SUMS.txt` (`<sha256>  chat-deploy-<tag>.tar.gz\n`).
  - `run_container_smoke(root: Path, image: str) -> None`: runs image hygiene checks via `docker run --rm --entrypoint /bin/sh` (`id -u` == `10001`, required frontend files exist, forbidden dev/secret files absent under `/app`), then brings up `compose.standalone.yaml` in an isolated `tempfile.TemporaryDirectory` with generated random test DB password, ephemeral loopback port, and placeholder `example-model` config (`auth.secure_cookie: false`), asserting `GET /` → `200` HTML, unauth `GET /api/models` → `401` JSON, `POST /api/auth/register` → `201`/`200`, `POST /api/auth/login` (`X-Chat-Request: 1`) → `200` + `Set-Cookie`, authenticated `GET /api/models` → `200` JSON containing `example-model`, and tearing down with `docker compose down -v` in `finally`.
  - CLI subcommands: `python3 scripts/release-bundle.py check`, `tags --tag <tag> [--github-output <path>]`, `package --tag <tag> --output-dir <dir>`, `smoke --image <ref>`.

- [ ] **Step 1: Write failing unit tests in `scripts/test-docker-release.py`**

Create `scripts/test-docker-release.py` using stdlib `unittest` loading `scripts/release-bundle.py` via `runpy.run_path` (matching `scripts/test-sse-http-framing.py`). Include tests for:
- `test_parse_stable_tag`: `parse_release_tag("v1.2.3")` returns `prerelease=False` and all 4 tags (`v1.2.3`, `1.2.3`, `1.2`, `latest`).
- `test_parse_prerelease_tag`: `parse_release_tag("v0.2.0-rc.1")` returns `prerelease=True` and only `v0.2.0-rc.1`, `0.2.0-rc.1` (no `latest`, no `0.2`).
- `test_parse_invalid_tags`: `"v1.2"`, `"vtest"`, `"1.2.3"`, `"v1.2.3_bad"` raise `ValueError`.
- `test_check_repo_passes_on_current_repo`: `check_repo(ROOT)` returns `[]`.
- `test_check_repo_detects_key_drift`: mutated temp copy adding an extra key to `config.standalone.json.example` returns non-empty error mentioning the drifted key.
- `test_check_repo_rejects_leaked_secrets_and_models`: subtests mutating a temp copy with (a) real-looking `api_key: "sk-live-123"`, (b) real model name `"deepseek-reasoner"`, (c) real provider `"openai"`, (d) non-`.invalid` `base_url: "https://api.openai.com/v1"`, (e) non-empty `admin_password_hash`, (f) non-placeholder `MYSQL_PASSWORD=supersecret` in `.env.standalone.example` — each fails `check_repo`.
- `test_build_release_bundle_allowlist_pinning_and_checksum`: copies repo subset plus decoy `config.json`, `.env`, `nginx.conf`, `compose.build.yaml` into a temp repo, runs `build_release_bundle(tmp_root, "v0.1.0", out_dir)`, asserts:
  - archive contains exact expected files and none of `config.json`, `.env`, `nginx.conf`, `compose.build.yaml`;
  - archived `compose.yaml` and `compose.standalone.yaml` contain `ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-v0.1.0}`;
  - working-tree `compose.yaml` and `compose.standalone.yaml` still contain `${CHAT_IMAGE_TAG:-latest}` (unmutated);
  - `SHA256SUMS.txt` matches `hashlib.sha256` of `chat-deploy-v0.1.0.tar.gz`.

- [ ] **Step 2: Run tests to verify failure**

Run: `python3 scripts/test-docker-release.py -v`
Expected: FAIL (`FileNotFoundError` for `scripts/release-bundle.py`).

- [ ] **Step 3: Implement `scripts/release-bundle.py`**

Implement `parse_release_tag`, `check_repo`, `build_release_bundle`, `run_container_smoke`, and `main()` (`argparse` subcommands `check`, `tags`, `package`, `smoke`) using Python 3 stdlib only.
- In `tags --github-output <path>`, write `tag=...`, `version=...`, `prerelease=true|false`, and multiline `image_tags<<EOF ... EOF` cleanly for GitHub Actions.
- In `smoke`, copy `compose.standalone.yaml` and `backend/db/schema.sql` into the isolated `TemporaryDirectory`, write generated `.env` and `config.json` (with `0o644` permissions so container UID `10001` can read it, never touching repo files), pick a free ephemeral port on `127.0.0.1` via `socket.bind(("127.0.0.1", 0))`, generate random temp passwords with `secrets.token_urlsafe(16)`, use a unique compose project name (`-p chat-smoke-<random>`), never print temp passwords/config/cookies, and always run `docker compose down -v --remove-orphans` in `finally` (dumping `server` logs on failure without printing secrets).

- [ ] **Step 4: Run unit tests and real Docker smoke test**

Run:
```bash
python3 scripts/test-docker-release.py -v
python3 scripts/release-bundle.py check
python3 scripts/release-bundle.py smoke --image chat:dev-check
```
Expected:
- All `unittest` cases PASS.
- `release-bundle.py check` exits `0`.
- `release-bundle.py smoke --image chat:dev-check` passes image hygiene (UID `10001`, clean `/app`) and live standalone stack smoke (`GET /` 200, unauth `GET /api/models` 401, register, login, auth `GET /api/models` 200) and leaves zero leftover containers/volumes.

- [ ] **Step 5: Commit Task 2**

```bash
git add scripts/release-bundle.py scripts/test-docker-release.py
git commit -m "feat: add release bundle validator, packager, and container smoke script"
```

---

### Task 3: GitHub Actions dual-architecture release workflow (`.github/workflows/release.yml`)

**Files:**
- Modify: `scripts/test-docker-release.py`
- Create: `.github/workflows/release.yml`

**Interfaces:**
- Consumes: `scripts/release-bundle.py` (`check`, `tags --tag ... --github-output "$GITHUB_OUTPUT"`, `package --tag ... --output-dir ...`, `smoke --image ...`) and `Dockerfile`.
- Produces: `.github/workflows/release.yml` with jobs `build-and-smoke` (`linux/amd64` on `ubuntu-24.04`, `linux/arm64` on `ubuntu-24.04-arm`), `publish-manifest`, and `create-release`.

- [ ] **Step 1: Add workflow contract tests to `scripts/test-docker-release.py`**

Add tests in `scripts/test-docker-release.py` that read `.github/workflows/release.yml` and assert:
- File exists and triggers on `push:` `tags:` `'v*'`.
- Top-level `permissions: {}` is present; `packages: write` and `contents: write` are scoped per job.
- Matrix includes both `ubuntu-24.04` (`linux/amd64`) and `ubuntu-24.04-arm` (`linux/arm64`).
- Workflow invokes `scripts/release-bundle.py check`, `scripts/release-bundle.py smoke`, `scripts/release-bundle.py tags`, and `scripts/release-bundle.py package`.
- Workflow pushes per-arch images by digest (`push-by-digest=true`), merges with `docker buildx imagetools create`, and publishes `chat-deploy-${GITHUB_REF_NAME}.tar.gz` and `SHA256SUMS.txt` via GitHub Release (using `prerelease` from `release-bundle.py tags`).

- [ ] **Step 2: Run tests to verify failure**

Run: `python3 scripts/test-docker-release.py -v`
Expected: FAIL because `.github/workflows/release.yml` does not exist yet.

- [ ] **Step 3: Create `.github/workflows/release.yml`**

Implement `.github/workflows/release.yml`:
- `on: push: tags: ['v*']`, `permissions: {}`.
- `concurrency: group: release-${{ github.ref }}`, `cancel-in-progress: false`.
- **Job 1: `build-and-smoke`** (`permissions: { contents: read, packages: write }`):
  - Matrix:
    - `{ platform: linux/amd64, arch: amd64, runner: ubuntu-24.04 }`
    - `{ platform: linux/arm64, arch: arm64, runner: ubuntu-24.04-arm }`
  - Steps:
    1. `actions/checkout@v4`
    2. Validate tag & repo templates/frontend: `python3 scripts/release-bundle.py tags --tag "${GITHUB_REF_NAME}"` and `python3 scripts/release-bundle.py check`
    3. `docker/setup-buildx-action@v3`
    4. `docker/login-action@v3` (`registry: ghcr.io`, `username: ${{ github.actor }}`, `password: ${{ secrets.GITHUB_TOKEN }}`)
    5. Build single-arch image for local smoke (`load: true`, `tags: chat:smoke-${{ matrix.arch }}`, `platforms: ${{ matrix.platform }}`, GHA cache `scope=chat-${{ matrix.arch }}`, OCI `version`/`revision`/`created` labels)
    6. Run `python3 scripts/release-bundle.py smoke --image "chat:smoke-${{ matrix.arch }}"`
    7. Push verified single-arch image by digest (`id: push`, `provenance: false`, `outputs: type=image,name=ghcr.io/furina1365/chat,push-by-digest=true,name-canonical=true,push=true`, reusing same GHA cache), save `${{ steps.push.outputs.digest }}` to `/tmp/digests/${{ matrix.arch }}.digest`, and upload with `actions/upload-artifact@v4`.
- **Job 2: `publish-manifest`** (`needs: build-and-smoke`, `runs-on: ubuntu-24.04`, `permissions: { contents: read, packages: write }`):
  - Steps: checkout, `python3 scripts/release-bundle.py tags --tag "${GITHUB_REF_NAME}" --github-output "$GITHUB_OUTPUT"`, `setup-buildx`, `login-action` (`ghcr.io`), `download-artifact` (`pattern: digest-*`, `merge-multiple: true`), run `docker buildx imagetools create` with all target tags from `steps.tags.outputs.image_tags` and both `ghcr.io/furina1365/chat@<digest>` refs, and inspect resulting manifest with `docker buildx imagetools inspect` verifying both `linux/amd64` and `linux/arm64` appear.
- **Job 3: `create-release`** (`needs: publish-manifest`, `runs-on: ubuntu-24.04`, `permissions: { contents: write }`):
  - Steps: checkout, compute tags (`release-bundle.py tags`), run `python3 scripts/release-bundle.py package --tag "${GITHUB_REF_NAME}" --output-dir dist`, generate concise release notes header (GHCR image pull ref `ghcr.io/furina1365/chat:<tag>`, dual-arch notice, host-DB & standalone quick-start pointers, DB migration reminder), and create release using preinstalled `gh release create` with `--generate-notes`, `--notes-file`, conditional `--prerelease` when `prerelease == true`, attaching `dist/chat-deploy-${GITHUB_REF_NAME}.tar.gz` and `dist/SHA256SUMS.txt`.

- [ ] **Step 4: Run tests to verify pass**

Run: `python3 scripts/test-docker-release.py -v`
Expected: PASS (all unit & workflow contract tests green).

- [ ] **Step 5: Commit Task 3**

```bash
git add .github/workflows/release.yml scripts/test-docker-release.py
git commit -m "ci: add dual-arch GHCR and GitHub Releases workflow"
```

---

### Task 4: Update deployment documentation (`docs/deployment.md` & `README.md`) and run full verification

**Files:**
- Modify: `docs/deployment.md:1-150`
- Modify: `README.md:1-30`, `README.md:185-205`, `README.md:115-125`

**Interfaces:**
- Consumes: exact filenames, image URL (`ghcr.io/furina1365/chat`), env vars (`CHAT_IMAGE_TAG`, `CHAT_LISTEN_ADDR`, `CHAT_PORT`, `MYSQL_*`), and deployment workflows established in Tasks 1–3.

- [ ] **Step 1: Update `docs/deployment.md`**

Restructure the Docker section of `docs/deployment.md`:
- **2. 方式一：Docker Compose（复用宿主机 MySQL/Redis，默认）**:
  - Downloading `chat-deploy-vX.Y.Z.tar.gz` from GitHub Releases (and verifying `SHA256SUMS.txt`), editing `config.json`, ensuring UID `10001` read permissions, running `docker compose pull && docker compose up -d`.
  - Updating to a new version (stop, apply required migrations, pull new image / update `CHAT_IMAGE_TAG`, `docker compose up -d`).
- **2.4 方式一（可选）：Docker Compose 全栈独立部署（自带 MySQL 8.4 与 Redis 8.0）**:
  - Emphasize zero host port conflict (MySQL/Redis stay on private bridge network, no `3306`/`6379` exposed; app maps `127.0.0.1:53411` by default).
  - Step-by-step: copy `.env.standalone.example` → `.env`, copy `config.standalone.json.example` → `config.json` (match `MYSQL_PASSWORD`, fill model API key; note setting `auth.secure_cookie: false` only for local HTTP evaluation), `docker compose -f compose.standalone.yaml up -d` (auto-initializes `schema.sql`), and standalone DB migration upgrade commands (`docker compose -f compose.standalone.yaml exec -T mysql ...`).
- **2.5 本地源码构建与离线打包（进阶）**:
  - Local source build via `docker compose -f compose.yaml -f compose.build.yaml up -d --build`.
  - Keep existing offline `docker save` workflow updated cleanly.
- Add a concise maintainer note (or callout) about first-release GHCR package visibility (`https://github.com/users/furina1365/packages?repo_name=chat` → Public) and tagging a release (`git tag vX.Y.Z && git push origin vX.Y.Z`).
- Ensure every example uses strictly placeholder names (`example_db`, `example_user`, `replace-with-your-*`, `example-model`).

- [ ] **Step 2: Update `README.md`**

- Update Docker badge / quick links (optional Releases & GHCR badge or link under title), directory tree (`Dockerfile / compose*.yaml`), and section `4. Docker 快速启动` to lead with pulling the prebuilt multi-arch GHCR image / GitHub Release bundle for both host-DB and standalone modes, linking to `docs/deployment.md`.

- [ ] **Step 3: Run full end-to-end verification & secret audit**

Run:
```bash
python3 scripts/test-docker-release.py -v
python3 scripts/release-bundle.py check
TMP_DIR=$(mktemp -d)
python3 scripts/release-bundle.py package --tag v0.0.0-test --output-dir "$TMP_DIR"
tar -tzf "$TMP_DIR/chat-deploy-v0.0.0-test.tar.gz"
(cd "$TMP_DIR" && sha256sum -c SHA256SUMS.txt)
rm -rf "$TMP_DIR"
docker build -t chat:verify-final .
python3 scripts/release-bundle.py smoke --image chat:verify-final
docker rmi chat:verify-final chat:dev-check 2>/dev/null || true
git status --short
```
Expected:
- All unit tests PASS, `check` PASS, `package` PASS with valid `SHA256SUMS.txt` and clean file list (zero real config/secrets), `docker build` + live `smoke` PASS, and `git diff` / `git status` confirms no secrets, internal names, or unrelated files staged.

- [ ] **Step 4: Commit Task 4 (and spec/plan docs if not yet committed)**

```bash
git add docs/deployment.md README.md
git commit -m "docs: document GHCR multi-arch releases and standalone compose"
```
