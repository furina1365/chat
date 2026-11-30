# Docker Releases 与 GitHub Packages (GHCR) 发布设计

**日期**：2026-11-29  
**仓库**：`furina1365/chat`  
**状态**：已确认（Approved）

---

## 1. 背景与目标（Intent & Why）

当前仓库已具备单阶段前端产物提交（`frontend/`）与多阶段构建的 `Dockerfile`、`compose.yaml`，但尚未建立 GitHub Packages（GHCR）预构建镜像发布和 GitHub Releases 自动化流程。现阶段在目标服务器部署仍需要本地编译或手动 `docker save` / `tar` 打包上传，若走原生二进制则还需手工配置 `systemd` 守护进程。

本设计的目标是让仓库维护者与外部自托管用户都能以最小成本完成**拉镜像即部署、打 tag 即发版**：
- 利用 C++ `server` 单进程同时托管 API 与 `frontend/` 静态资源的特性，通过单一 Docker 镜像解决前后端打包与容器守护（`restart: unless-stopped`）。
- 一次兼顾两类真实部署环境，且互不干扰：
  1. **宿主机已有 MySQL/Redis（默认）**：继续复用宿主机数据库，不启动多余数据库容器。
  2. **空白机器 / 快速体验（独立全栈）**：提供独立编排文件，在容器内部网络启动 MySQL 8.4 + Redis 8.0，不占用宿主机 `3306`/`6379` 端口，避免与宿主机数据库冲突。

---

## 2. 范围定义（Goals / Non-Goals / Anti-Goals）

### Goals
1. **双架构 GHCR 镜像自动发布**：推送 `v*` 语义化版本 tag 时，通过 GitHub Actions 原生构建并推送 `linux/amd64` 与 `linux/arm64` 多架构镜像到 `ghcr.io/furina1365/chat`。
2. **发布前双架构容器冒烟验证**：在合并多架构 manifest 和创建 GitHub Release 之前，于 `amd64` 和 `arm64` 各自原生 runner 上拉起实际容器并验证应用启动与核心接口可用。
3. **GitHub Release 自动化与轻量部署包**：自动创建 Release（附带变更说明、拉取命令与数据库迁移提示），上传 `chat-deploy-<tag>.tar.gz` 和 `SHA256SUMS.txt`，让用户无需 `git clone` 即可拿到部署和建表/迁移所需的全部配套文件。
4. **双模式 Docker Compose 编排**：
   - `compose.yaml`（默认）：直接拉取 GHCR 镜像，复用宿主机 MySQL/Redis（`network_mode: host`）。
   - `compose.build.yaml`（本地构建覆盖）：保留本机从源码构建的开发者工作流。
   - `compose.standalone.yaml` + `config.standalone.json.example` + `.env.standalone.example`：独立全栈编排，自带 `mysql:8.4` 与 `redis:8.0-alpine`，自动导入 `schema.sql`，宿主机仅映射应用端口（默认 `127.0.0.1:53411`）。
5. **精简运行时镜像与元数据**：`Dockerfile` 仅打包 `Chat.cc` 实际托管的 `frontend/` 运行时资源，补充 OCI 镜像标签使 GHCR 自动关联仓库。
6. **配置漂移防护与文档同步**：提供可本地运行的校验与打包脚本，验证 `config.standalone.json.example` 与 `config.json.example` 的字段结构一致；同步更新 `README.md` 与 `docs/deployment.md`。

### Non-Goals
- 不在 GitHub Releases 分发预编译的裸机 Linux 二进制压缩包（本次交付介质明确为 Docker；现有裸机编译与 `systemd` 文档保留）。
- 不发布 `proactor`（`io_uring`）容器镜像（Docker 默认 seccomp 配置经常限制 `io_uring`，容器默认固定使用 `reactor` / `epoll`）。
- 不改造 C++ 后端去支持环境变量覆写 `config.json`（`config.json` 仍为应用唯一配置源）。
- 不为 `master` 分支的每次提交推送 `:edge` 或 nightly 镜像（仅由 `v*` tag 触发正式/预发布流程）。
- 不在容器入口脚本中自动执行 `ALTER TABLE` 类数据库迁移（维持“显式停服 + DBA 核对迁移脚本”的安全边界）。

### Anti-Goals
- **绝不在全栈编排中默认暴露 MySQL `3306` 或 Redis `6379` 到宿主机**，杜绝端口冲突与误暴露。
- **绝不让预发布 tag（如 `v0.1.0-rc.1`、`v0.1.0-beta.1`）覆盖 `latest` 或次版本标签（如 `0.1`）**。
- **绝不把真实密钥、密码、内部名称、域名、命名空间或任何真实/内部测试模型名称写入仓库、模板、文档、测试脚本、Docker 镜像、CI 日志或 Release 压缩包**；所有提交物与 Release 附件严格使用无害占位值（如 `example-provider`、`example-model`、`https://api.example.invalid/v1`、`replace-with-your-*`），且绝不从本机 `config.json` / `nginx.conf` / `.env` 读取或复制任何值。
- **绝不把真实 `config.json`、`.env`、`nginx.conf` 或开发期 `.ts`/`node_modules` 打进镜像或 Release 压缩包**。
- **绝不削弱既有安全默认值**：容器继续以非 root UID `10001` 运行，宿主机默认监听/端口绑定继续保持 `127.0.0.1:53411`，`auth.secure_cookie` 模板默认保持 `true`。
- **绝不在未经容器启动验证的情况下发布公开镜像和 Release**。

---

## 3. 备选方案对比（Approaches）

在确定实现路径前，评估了三种方案：

| 方案 | 内容摘要 | 主要权衡 |
| --- | --- | --- |
| **方案 A**：GHCR 双架构镜像 + Release 轻量部署包（仅宿主机 DB 编排） | 推 tag 构建 `amd64`/`arm64` 镜像到 GHCR，Release 附带 `compose.yaml`、配置模板与 SQL/脚本，不提供自带数据库的编排。 | 维护面最轻量，完全覆盖已有 MySQL/Redis 的服务器，但空白机器用户仍需自行安装和配置 MySQL/Redis。 |
| **方案 B**：仅推 GHCR 双架构镜像 + 纯文字 Release | 与方案 A 相同构建镜像，但 Release 不附带部署压缩包。 | Workflow 最短，但新机器部署仍需 `git clone` 或手动逐个下载 `compose.yaml`、`schema.sql` 与迁移脚本，快速部署体验打折。 |
| **方案 C（已选定）**：方案 A + 独立全栈 `compose.standalone.yaml` | 在方案 A 基础上额外提供独立全栈编排（容器内 MySQL 8.4 + Redis 8.0，仅内部网络互通，不占宿主机端口）与独立配置模板，配合自动化键一致性校验防止配置漂移。 | 一次覆盖“复用宿主机数据库”与“空白机器一键拉起”两类用户；额外维护一套全栈编排和配置模板，通过自动化校验控制同步成本。 |

**用户决定**：选择 **方案 C**（一步到位），同时确定 **`linux/amd64` + `linux/arm64` 双架构** 与 **推送 `v*` tag 触发发版**。

---

## 4. 关键约束与既有项目事实（Constraints）

- **单进程托管前端**：`backend/core/Chat.cc` 从工作目录的 `frontend/` 直接读取以下静态文件：
  - `index.html`、`admin.html`、`favicon.svg`
  - `src/app.js`、`src/styles.css`、`src/admin.js`、`src/admin.css`
  - `vendor/markdown.js`、`vendor/katex.css`、`vendor/fonts/KaTeX_*.woff2`（以及保留 `vendor/THIRD-PARTY-NOTICES.txt`）
  - 前端产物已随仓库提交，容器构建不需要 Node.js。
- **启动期强校验数据库**：`RunChatServer()` 启动时会检查 `users`、`conversations`、`messages`、`turn_requests` 表及历史迁移列；未建表或缺少迁移会直接报错退出。
- **配置严格校验**：`backend/ServerConfig.cc` 拒绝未知字段；`server.host` 支持 `127.0.0.1` 与 `0.0.0.0`。容器在 Docker bridge 网络下必须将 `server.host` 设为 `0.0.0.0`，否则宿主机映射端口无法连入容器。
- **MySQL 与 Redis 兼容版本**：仓库回归测试已验证 `mysql:8.4` 与 `redis:8.0-alpine` 可直接与 Ubuntu 24.04 的 `libmysqlclient21` / `SOCI` / `redis-plus-plus` 正常通信；`backend/db/schema.sql` 不包含 `CREATE DATABASE` / `USE`，可直接挂载到 `mysql:8.4` 的 `/docker-entrypoint-initdb.d/` 随 `MYSQL_DATABASE` 自动初始化。
- **非 root 权限约束**：容器运行用户固定为 UID/GID `10001`（`server`），挂载的宿主机 `config.json` 须对 UID `10001` 可读（如 `chmod 644` 或属组 `10001` 且 `640`）。
- **公开仓库状态（已核实）**：`furina1365/chat` 当前已是 GitHub Public 仓库，可直接使用 GitHub Actions 面向公开仓库提供的原生 `ubuntu-24.04-arm` runner 进行 `linux/arm64` 编译与冒烟测试，无需 QEMU 模拟。
- **鉴权约束**：`GET /api/models` 为已登录路由（`Access::Authenticated`），未登录返回 `401`；业务 `POST` 接口（如 `POST /api/auth/register`、`POST /api/auth/login`）要求 `Content-Type: application/json` 与 `X-Chat-Request: 1`。冒烟测试必须保持后端鉴权不变，通过真实注册/登录流程验证。
- **无根 `LICENSE` 文件**：当前仓库根目录不存在 `LICENSE` 文件，OCI 标签不虚构许可证字段。

---

## 5. 详细设计

### 5.1 已由用户确认的核心决策
- 发布介质：Docker 镜像（GitHub Packages / GHCR：`ghcr.io/furina1365/chat`）+ GitHub Releases。
- 目标架构：`linux/amd64` + `linux/arm64` 双架构。
- 触发方式：推送 `v*` git tag 自动构建并发布。
- 编排模式：保留默认复用宿主机 MySQL/Redis 的 `compose.yaml`，并新增独立全栈 `compose.standalone.yaml`（不向宿主机暴露 MySQL/Redis 端口）。

### 5.2 设计师建议与具体落点（供审核确认）

#### 1) 镜像与 `Dockerfile` / `.dockerignore`
- 继续使用 `ubuntu:24.04` 多阶段构建与 `-DNET_BACKEND=reactor`（Release 模式）。
- 运行时阶段仅拷贝 `frontend/` 实际托管的静态文件与 `THIRD-PARTY-NOTICES.txt`，不再将 `frontend/src/*.ts`、`package.json`、`package-lock.json`、`tsconfig.json`、`scripts/` 打入最终镜像。
- 添加 OCI 基础标签（`org.opencontainers.image.source=https://github.com/furina1365/chat`、`org.opencontainers.image.title=chat`、`org.opencontainers.image.description=...`），并在 CI 中补充 `version`、`revision`、`created` 标签，使 GHCR 包自动关联到仓库。
- **不**在 `Dockerfile` 内写死 `HEALTHCHECK`（因为 `server.port` 可在 `config.json` 中自定义，写死端口会导致自定义端口用户被误判 unhealthy）。

#### 2) 编排文件与配置模板
- **`compose.yaml`（默认：宿主机 MySQL/Redis）**：
  - `image: ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}`
  - 移除内联 `build: .`，避免仅有部署包（无 `Dockerfile`）的机器误触发构建；保留 `restart: unless-stopped`、`network_mode: host` 与 `./config.json:/app/config.json:ro`。
- **`compose.build.yaml`（仓库内开发者本地构建覆盖，不打进 Release 部署包）**：
  - 为 `server` 服务声明 `build: .`，开发者运行 `docker compose -f compose.yaml -f compose.build.yaml up -d --build` 即可保持原有本地源码构建体验。
- **`compose.standalone.yaml`（独立全栈：无宿主机 DB 冲突）**：
  - 使用默认内部 bridge 网络，包含三个服务：
    - `mysql`：`mysql:8.4`，`restart: unless-stopped`，**不配置 `ports:`**；通过 `.env` 读取 `MYSQL_DATABASE`（默认 `chat`）、`MYSQL_USER`（默认 `chat`）、`MYSQL_PASSWORD`（必填 `:?`）、`MYSQL_ROOT_PASSWORD`（必填 `:?`）；挂载命名卷 `mysql_data:/var/lib/mysql` 与只读 `./backend/db/schema.sql:/docker-entrypoint-initdb.d/01-schema.sql:ro`；配置 `mysqladmin ping` healthcheck。
    - `redis`：`redis:8.0-alpine`，`restart: unless-stopped`，**不配置 `ports:`**；仅在内部网络访问；配置 `redis-cli ping` healthcheck（Redis 仅存会话、限流与验证码，可按需挂载或保持轻量持久化）。
    - `server`：`ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-latest}`，`restart: unless-stopped`，`depends_on` 等待 `mysql` 和 `redis` 均 `service_healthy`；端口映射为 `"${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411"`；挂载 `./config.json:/app/config.json:ro`。
- **`.env.standalone.example` 与 `.gitignore`**：
  - 示例环境变量文件，包含 `MYSQL_DATABASE=chat`、`MYSQL_USER=chat`、`MYSQL_PASSWORD=replace-with-your-mysql-password`、`MYSQL_ROOT_PASSWORD=replace-with-your-mysql-root-password`，以及可选注释项 `CHAT_IMAGE_TAG`、`CHAT_LISTEN_ADDR`、`CHAT_PORT`；全部使用通用占位符，不出现任何真实密码或内部名称。
  - 在 `.gitignore` 中补充 `!.env.standalone.example`（现有规则会忽略 `.env.*`）并确保本地 `.env`、`config.json`、`config.standalone.json`、`nginx.conf` 继续被严格忽略。
- **`config.standalone.json.example`**：
  - 与 `config.json.example` 保持完全相同的键结构，仅预设桥接网络所需的 5 处差异：`server.host: "0.0.0.0"`、`mysql.host: "mysql"`、`mysql.database: "chat"`、`mysql.username: "chat"`、`redis.host: "redis"`（`auth.secure_cookie` 仍保持 `true`，文档注明本地 HTTP 试跑时改为 `false`）。模型配置、命名空间、Cookie 名与密码字段全部沿用 `config.json.example` 的无害占位值（`example-provider`、`example-model`、`https://api.example.invalid/v1`、`replace-with-your-*`、`example:auth:*`、`example_chat_session`），不混入任何内部名称或测试模型名。

#### 3) 校验与部署打包脚本（`scripts/`）
- 新增一个本地与 CI 共用的打包/校验脚本（如 `scripts/release-bundle.py` 或 `scripts/package-release-bundle.py`）：
  - **配置一致性与脱敏校验**：
    - 对比 `config.json.example` 与 `config.standalone.json.example`，验证字段集合完全一致，只允许预期的 5 个值差异，防止后续新增配置项时全栈模板漏改。
    - 强制校验两个配置模板与 `.env.standalone.example` 仅包含占位敏感值与占位模型信息（如 `mysql.password`、`models[*].api_key` 为 `replace-with-your-*`，`models[*].base_url` 使用 `.invalid` 保留域，`models[*].provider`/`model` 为 `example-*`，`admin_password_hash`、`redis.password`、`email.smtp.password` 为空，`.env.standalone.example` 密码字段为 `replace-with-your-*`），一旦误填入真实密钥、内部域名或真实/内部测试模型名则校验直接失败。
  - **严格白名单打包 Release 部署包**：产出 `chat-deploy-<tag>.tar.gz` 与 `SHA256SUMS.txt`。严格按白名单逐文件打包（绝不对目录做通配打包），并断言最终 tar 包内不存在 `config.json`、`.env`、`nginx.conf` 等真实配置文件。打包时自动将压缩包内 `compose.yaml` 与 `compose.standalone.yaml` 的镜像默认 tag 固定为当前版本（`${CHAT_IMAGE_TAG:-<tag>}`），保证下载某个 Release 包默认运行的就是该版本镜像，同时仍允许通过 `CHAT_IMAGE_TAG` 覆盖。
  - **压缩包内容清单**：
    - `compose.yaml`
    - `compose.standalone.yaml`
    - `config.json.example`
    - `config.standalone.json.example`
    - `.env.standalone.example`
    - `nginx.conf.example`
    - `backend/db/schema.sql`
    - `backend/db/migrations/`
    - `scripts/set-admin-password.py`
    - `README.md`

#### 4) GitHub Actions 工作流（`.github/workflows/release.yml`）
- **触发条件**：`on.push.tags: ['v*']`。
- **标签格式与预发布判定**：
  - 校验 tag 符合语义化版本正则 `^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$`，不符合则立即失败。
  - 若 tag 不含 `-`（正式版，例如 `v1.2.3`）：推送 GHCR 标签 `v1.2.3`、`1.2.3`、`1.2`、`latest`，GitHub Release 标记为正式版（`prerelease: false`）。
  - 若 tag 含 `-`（预发布，例如 `v1.2.3-rc.1`）：仅推送 GHCR 标签 `v1.2.3-rc.1`、`1.2.3-rc.1`，**不更新** `latest` 与 `1.2`，GitHub Release 标记为预发布（`prerelease: true`）。
- **权限最小化**：顶层 `permissions: {}`，按 job 分别授予最小权限（构建与合并 `contents: read` + `packages: write`，创建 Release `contents: write`）。
- **三阶段流水线**：
  1. **`build-and-smoke`（双架构并行矩阵：`linux/amd64` on `ubuntu-24.04`，`linux/arm64` on `ubuntu-24.04-arm`）**：
     - 运行配置一致性校验与静态前端产物存在性检查（设计师决定：CI 保持无 Node.js 依赖，仅校验 `Chat.cc` 托管的全部前端静态文件及 `vendor/THIRD-PARTY-NOTICES.txt` 存在且非空，不在发版流水线中重跑 `npm ci && npm run build`）。
     - 用 Docker Buildx 启用分架构 GHA 缓存（`scope=chat-amd64` / `chat-arm64`）原生编译镜像。
     - 在本机 runner 上加载构建出的单架构镜像并做两项验证：
       - **镜像卫生检查**：校验运行用户为 UID `10001`，镜像内包含全部前端运行时资源，且不含 `.ts`、`package.json`、`package-lock.json`、`tsconfig.json`、`node_modules`、`config.json`、`.env`、`nginx.conf`。
       - **端到端容器冒烟测试（设计师决定：保持后端鉴权不变，验证完整写库与会话链路）**：在隔离临时目录生成测试用 `.env` 与 `config.json`（基于 `config.standalone.json.example`，保留 `example-provider` / `example-model` / `https://api.example.invalid/v1` 占位模型，仅将 `auth.secure_cookie` 设为 `false` 并填入随机临时测试密码，绝不写入仓库目录、不打印敏感值、不上传为工件），配合 `compose.standalone.yaml` 启动 `mysql:8.4`（自动导入 `schema.sql`）+ `redis:8.0-alpine` + `server`，依次验证：`GET /` 返回 `200` HTML、未登录 `GET /api/models` 返回 `401` JSON、`POST /api/auth/register` 与 `POST /api/auth/login`（带 `X-Chat-Request: 1`）成功拿到会话 Cookie、携 Cookie 访问 `GET /api/models` 返回 `200` JSON。
     - 冒烟通过后，按 digest 推送该架构镜像到 `ghcr.io/furina1365/chat`（不打最终版本 tag），并上传 digest 工件。
  2. **`publish-manifest`（依赖 `build-and-smoke` 全部成功）**：
     - 下载双架构 digest，使用 `docker buildx imagetools create` 合并并发布上述最终多架构镜像标签。
  3. **`create-release`（依赖 `publish-manifest`）**：
     - 运行打包脚本生成 `chat-deploy-<tag>.tar.gz` 与 `SHA256SUMS.txt`。
     - 创建 GitHub Release：启用自动生成变更日志，并在说明中附带镜像地址、双模式快速启动命令以及升级时的数据库迁移提示；上传压缩包与校验文件。

#### 5) 首次发布后的一次性人工核对项
- 个人账号名下的 GHCR Package 首次推送后，GitHub 可能默认设为 Private。首次发版完成后需在 `https://github.com/users/furina1365/packages?repo_name=chat` 检查一次包可见性，将其设为 **Public**（之后后续版本会自动保持 Public）。

#### 6) 文档更新
- 更新 `docs/deployment.md`：重构 Docker 部署章节，清晰区分“默认（复用宿主机 MySQL/Redis）”与“独立全栈（自带 MySQL/Redis）”两种 GHCR 拉取部署与升级/迁移步骤，将本地源码构建（`compose.build.yaml`）和离线 `docker save` 归为进阶/离线方式。
- 更新 `README.md`：更新快速开始中的 Docker 章节，引导直接从 GitHub Releases / GHCR 部署，并补充 Releases / Docker 徽章或链接。

---

## 6. 留给实施者决定的细节（Left to the Builder）

以下实现细节不影响整体行为，由实施者在编写计划和代码时自行敲定：
- GitHub Actions 第三方 Action 的具体版本/SHA 固定策略（如 `actions/checkout`、`docker/setup-buildx-action`、`docker/login-action`、`docker/build-push-action`、`softprops/action-gh-release` 或直接用预装的 `gh` CLI）。
- `Dockerfile` 运行时阶段是否移除 CLI 工具 `curl`（保留 `libcurl4t64` 动态库）以及 `COPY` 语句的组织方式。
- `compose.standalone.yaml` 中 Redis 是否挂载命名卷做 AOF/RDB 持久化，以及 `mysql` healthcheck 的具体间隔与重试次数。
- 本地回归验证脚本的组织形式（独立 `scripts/test-docker-release.py` 或并入打包脚本的 `--verify` 子命令），以及 CI 冒烟测试临时配置的具体生成方式。
- 首个发版版本号的建议与发版操作说明（不会在未经用户明确要求前自动 `git tag` 或推送远程）。
