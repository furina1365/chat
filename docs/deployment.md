# 生产部署指南

本服务设计为单进程轻量化部署，复用宿主机或独立部署的 MySQL 8、Redis 与 Nginx。支持 **Docker Compose** 与 **Linux 原生二进制** 两种标准方式。

> [!NOTE]
> 应用固定从**当前工作目录**读取 `config.json` 与 `frontend/` 静态资源。请确保运行目录包含这两项。
>
> Release 等定义了 `NDEBUG` 的构建在启动时预加载前端资源，正文总预算为 8 MiB。更新前端文件后请重启服务以刷新缓存。启动时缺失或超出预算的资源仍按请求读取。未定义 `NDEBUG` 的开发构建保留按请求读盘的行为。

---

## 目录

- [1. 准备数据库与管理密码](#1-准备数据库与管理密码)
  - [1.2 已有数据库升级迁移](#12-已有数据库升级迁移)
  - [1.4 资料库存储与分享](#14-资料库存储与分享)
  - [1.5 聊天附件存储与识别](#15-聊天附件存储与识别)
- [2. 方式一：Docker Compose（复用宿主机 MySQL/Redis，默认）](#2-方式一docker-compose复用宿主机-mysqlredis默认)
  - [2.1 从 GitHub Releases 部署预构建镜像（推荐）](#21-从-github-releases-部署预构建镜像推荐)
  - [2.2 常用运维与配置重载](#22-常用运维与配置重载)
  - [2.3 升级到新版本](#23-升级到新版本)
  - [2.4 方式一（可选）：Docker Compose 全栈独立部署（自带 MySQL 8.4 与 Redis 8.0）](#24-方式一可选docker-compose-全栈独立部署自带-mysql-84-与-redis-80)
  - [2.5 本地源码构建与离线打包（进阶）](#25-本地源码构建与离线打包进阶)
  - [2.6 GitHub Actions 自动部署](#26-github-actions-自动部署)
- [3. 方式二：Linux 二进制部署](#3-方式二linux-二进制部署)
- [4. Nginx 反向代理与 HTTPS](#4-nginx-反向代理与-https)
- [5. 升级与多实例部署](#5-升级与多实例部署)

---

## 1. 准备数据库与管理密码

### 1.1 初始化 MySQL 数据库与最小权限账号

登录 MySQL（例如 `sudo mysql`），将示例中的 `example_db`、`example_user` 和密码替换为 `config.json` 中的实际值：

```sql
CREATE DATABASE IF NOT EXISTS example_db CHARACTER SET utf8mb4;
CREATE USER IF NOT EXISTS 'example_user'@'127.0.0.1' IDENTIFIED BY 'replace-with-your-mysql-password';
USE example_db;
SOURCE backend/db/schema.sql;
GRANT SELECT, INSERT, UPDATE, DELETE ON example_db.* TO 'example_user'@'127.0.0.1';
```

> 仅在首次建表或执行迁移时需要 `CREATE` / `REFERENCES` / `ALTER` 权限；日常运行账号只需表的 `SELECT, INSERT, UPDATE, DELETE` 权限。

### 1.2 已有数据库升级迁移

启动新版前，先停止使用该数据库的所有应用实例，并备份 MySQL 和已有的资料库目录。由具备表结构变更权限的数据库管理员执行尚未应用的迁移，每个文件执行一次。新安装直接导入 `schema.sql`。从 `v0.1.7` 升级到 `v0.1.8` 时，按顺序执行下面四个资料库迁移。

```bash
# 缺少用户管理字段时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261114-admin.sql
# 升级到支持回复续写的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261128-continue-reply.sql
# 升级到支持 Library 的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261206-library.sql
# 升级到支持 Library 分享权限的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261206-share-permissions.sql
# 升级到支持 Library 默认权限和条目倒计时的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261206-share-settings.sql
# 升级到 Library 磁盘存储版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261206-storage.sql
# 升级到支持聊天附件的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261206-chat-attachments.sql
```

升级前的回复可查看、重放和重新生成。续写需要原模型信息，从升级后生成的回复开始记录。

已有早期资料库数据时，新版首次启动会补记旧条目的清理时间，沿用启动配置中显式设置的 `retention_seconds`。省略该字段时，旧条目长期保留。服务把未到期的旧文件与文本写入存储目录，校验写入结果后清空相应的 BLOB。回退到使用 BLOB 的旧版本时，需要恢复迁移前的数据库备份。

### 1.3 配置 `/admin` 管理后台密码（可选）

用户管理入口位于 `/admin`，使用独立管理密码登录（不与普通用户共享会话）。在准备好的 `config.json` 目录下运行：

```bash
python3 scripts/set-admin-password.py
```

脚本会以 scrypt 哈希写入 `auth.admin_password_hash`，重启服务生效；字段留空时关闭管理后台登录。

### 1.4 资料库存储与分享

文件和文本正文写入 `library.storage_dir` 下按数据库区分的子目录，MySQL 保存元数据和存储键。默认路径为服务工作目录下的 `data/library`，服务账号需能读写。备份和恢复均包含 MySQL 与对应的资料库目录。容量、保留时间和链接有效期见配置参考。[资料库配置](configuration.md#library资料库)

分享默认沿用浏览器访问 Chat 时使用的来源。反向代理或固定分享入口可用 `library.share_base_url` 指定 HTTP(S) 源，例如 `https://chat.example.com`，可带端口。局域网 HTTP 直连时，将 `server.host` 设为局域网 IP 或 `0.0.0.0`。从本机回环地址打开时，分享窗口可切换到服务提供的局域网地址。

反向代理需允许资料库上传的 8 MiB 请求体。[Nginx 配置示例](../nginx.conf.example)

### 1.5 聊天附件存储与识别

原文件保存在 `library.storage_dir/chat-attachments/` 下按数据库区分的子目录，随持久卷一起备份。反向代理需允许 `POST /api/chat/attachments` 的 5 MiB 请求体。

Docker 镜像内置 PDF 和 OCR 工具。直接运行二进制时，安装 `poppler-utils`、`tesseract-ocr`、`tesseract-ocr-eng`、`tesseract-ocr-chi-sim` 和 `util-linux`，并确保服务进程能写入临时目录。

---

## 2. 方式一：Docker Compose（复用宿主机 MySQL/Redis，默认）

[`Dockerfile`](../Dockerfile) 基于 Ubuntu 24.04 多阶段构建，内置前端静态资源与 Reactor（`epoll`）后端二进制，以非 root 用户（UID `10001`）运行。多架构预构建镜像（`linux/amd64` 与 `linux/arm64`）发布在 GHCR（`ghcr.io/furina1365/chat`），配套部署包（`chat-deploy-vX.Y.Z.tar.gz` 与 `SHA256SUMS.txt`）发布在 [GitHub Releases](https://github.com/furina1365/chat/releases)。

[`compose.yaml`](../compose.yaml) 默认使用 Linux `host` 网络模式，直接访问宿主机 `127.0.0.1:3306`（MySQL）和 `127.0.0.1:6379`（Redis）。应用在宿主机网络上默认监听 `127.0.0.1:53411`，同机 Nginx 可直接连接该地址。

两种 Compose 编排都将命名卷 `library_data` 挂载到 `/app/data/library`。该目录允许容器服务账号 UID `10001` 写入。自定义 `library.storage_dir` 时，将持久化存储挂载到相应容器路径并授予该账号读写权限。

### 2.1 从 GitHub Releases 部署预构建镜像（推荐）

开始前请先完成 [第 1 节](#1-准备数据库与管理密码) 的宿主机 MySQL 初始化（创建 `example_db`、`example_user` 并导入 `backend/db/schema.sql`），并确保宿主机 Redis 已在 `127.0.0.1:6379` 运行。

**1) 下载并校验发布包：**

前往 [GitHub Releases](https://github.com/furina1365/chat/releases) 下载目标版本的 `chat-deploy-vX.Y.Z.tar.gz` 与 `SHA256SUMS.txt`（将 `vX.Y.Z` 替换为实际版本标签）：

```bash
mkdir -p ~/chat && cd ~/chat
sha256sum -c SHA256SUMS.txt
tar -xzf chat-deploy-vX.Y.Z.tar.gz
```

**2) 准备配置文件：**

```bash
cp -n config.json.example config.json
# 编辑 config.json：填写 mysql（example_db / example_user）、redis 与 models（example-model / replace-with-your-model-api-key）
nano config.json
```

> [!IMPORTANT]
> 容器进程以 UID `10001` 运行，请确保宿主机上的 `config.json` 允许该用户读取（例如 `chmod 644 config.json`，或将属组设为 `10001` 并设为 `640`）。`auth.secure_cookie` 默认为 `true`（适用于 HTTPS 反代）；仅在纯本机 HTTP 试跑时临时改为 `false`。

**3) 拉取镜像并启动：**

发布包内的 `compose.yaml` 已将默认镜像标签固定为对应发布版本（`ghcr.io/furina1365/chat:${CHAT_IMAGE_TAG:-vX.Y.Z}`），也可通过环境变量 `CHAT_IMAGE_TAG` 覆盖：

```bash
docker compose pull
docker compose up -d
```

### 2.2 常用运维与配置重载

```bash
# 查看实时日志
docker compose logs -f server

# 仅修改 config.json 后重新加载
docker compose up -d --force-recreate server

# 停止并移除容器
docker compose down
```

### 2.3 升级到新版本

下载新版 `chat-deploy-vX.Y.Z.tar.gz` 与 `SHA256SUMS.txt` 后，先校验、停止应用并解压（不会覆盖已有 `config.json`），再按 [数据库升级步骤](#12-已有数据库升级迁移) 执行尚未应用的迁移，最后拉取新版镜像并启动：

```bash
cd ~/chat
sha256sum -c SHA256SUMS.txt
docker compose stop server
tar -xzf chat-deploy-vX.Y.Z.tar.gz

# 若有新增迁移，先由管理员执行 backend/db/migrations/ 下对应 SQL 文件
# 若此前通过环境变量或 .env 固定了 CHAT_IMAGE_TAG，请同步更新为新版本标签
docker compose pull
docker compose up -d
```

### 2.4 方式一（可选）：Docker Compose 全栈独立部署（自带 MySQL 8.4 与 Redis 8.0）

如果目标机器未安装 MySQL / Redis，或希望与宿主机已有数据库完全隔离，可使用 [`compose.standalone.yaml`](../compose.standalone.yaml) 一键拉起 `mysql:8.4`、`redis:8.0-alpine` 与 `server` 三个容器。

- **零宿主机端口冲突**：`mysql` 与 `redis` 仅存在于 Compose 私有桥接网络内，**不向宿主机暴露 `3306` 或 `6379` 端口**。
- **默认本机回环映射**：仅 `server` 通过 `${CHAT_LISTEN_ADDR:-127.0.0.1}:${CHAT_PORT:-53411}:53411` 默认监听 `127.0.0.1:53411`。

**1) 准备环境变量与配置文件：**

```bash
cd ~/chat
cp -n .env.standalone.example .env
chmod 600 .env
# 编辑 .env，设置 MYSQL_PASSWORD 与 MYSQL_ROOT_PASSWORD（也可按需调整 CHAT_IMAGE_TAG / CHAT_LISTEN_ADDR / CHAT_PORT）
nano .env

cp -n config.standalone.json.example config.json
chmod 644 config.json
# 编辑 config.json：确保 mysql.password 与 .env 中的 MYSQL_PASSWORD 一致，并填写 models（example-model / replace-with-your-model-api-key）
nano config.json
```

> [!TIP]
> [`config.standalone.json.example`](../config.standalone.json.example) 已预设桥接网络所需的 `server.host: "0.0.0.0"`、`mysql.host: "mysql"`、`mysql.database: "chat"`、`mysql.username: "chat"` 与 `redis.host: "redis"`。其中 `auth.secure_cookie` 默认仍为 `true`（HTTPS 生产环境推荐）；仅在本地纯 HTTP（如 `http://127.0.0.1:53411`）评估试跑时将其改为 `false`。

**2) 启动全栈服务：**

```bash
docker compose -f compose.standalone.yaml up -d
```

首次启动（`mysql_data` 卷为空）时，MySQL 容器会自动导入 `./backend/db/schema.sql`，`server` 会等待 `mysql` 与 `redis` 均通过健康检查后再启动。如需配置 `/admin` 管理密码，可在当前目录运行 `python3 scripts/set-admin-password.py`，再执行 `docker compose -f compose.standalone.yaml up -d --force-recreate server`。

**3) 全栈模式升级与数据库迁移：**

升级前先停止 `server` 容器并备份数据库，解压新版发布包后直接在 `mysql` 容器内应用新增迁移脚本，再拉取新版镜像启动：

```bash
cd ~/chat
sha256sum -c SHA256SUMS.txt
docker compose -f compose.standalone.yaml stop server
tar -xzf chat-deploy-vX.Y.Z.tar.gz

# 仅执行尚未应用的新增迁移（示例，请按版本按需执行）
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261128-continue-reply.sql
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261206-library.sql
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261206-share-permissions.sql
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261206-share-settings.sql
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261206-storage.sql
docker compose -f compose.standalone.yaml exec -T mysql \
  sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql -u root "$MYSQL_DATABASE"' \
  < backend/db/migrations/20261206-chat-attachments.sql

# 若此前在 .env 中固定了 CHAT_IMAGE_TAG，请同步更新为新版本标签
docker compose -f compose.standalone.yaml pull server
docker compose -f compose.standalone.yaml up -d
```

### 2.5 本地源码构建与离线打包（进阶）

**本地源码构建（需要源码仓库与 [`compose.build.yaml`](../compose.build.yaml)）：**

```bash
cp -n config.json.example config.json
chmod 644 config.json
# 编辑 config.json，填写 MySQL、Redis 与模型 API Key
docker compose -f compose.yaml -f compose.build.yaml up -d --build
```

**本机离线打包镜像并部署到无外网服务器：**

要求本机与目标机 CPU 架构一致，目标机已安装 Docker Engine 与 Compose 插件：

```bash
# 1) 本机构建、导出镜像并打包配置文件
mkdir -p deploy/docker
docker compose -f compose.yaml -f compose.build.yaml build server
docker save -o deploy/docker/chat-images.tar ghcr.io/furina1365/chat:latest
tar -czf deploy/docker/chat-deploy-offline.tar.gz \
  compose.yaml compose.standalone.yaml \
  config.json.example config.standalone.json.example .env.standalone.example \
  nginx.conf.example backend/db/schema.sql backend/db/migrations \
  scripts/set-admin-password.py README.md \
  -C deploy/docker chat-images.tar
rm deploy/docker/chat-images.tar

ssh user@your-server 'mkdir -p ~/chat'
scp deploy/docker/chat-deploy-offline.tar.gz user@your-server:~/chat/
```

```bash
# 2) 目标服务器首次部署（或升级时先停止容器、解压并执行迁移后再 load 与 up）
cd ~/chat
tar -xzf chat-deploy-offline.tar.gz
docker load -i chat-images.tar
cp -n config.json.example config.json
chmod 644 config.json
nano config.json
docker compose up -d --pull never
```

### 2.6 GitHub Actions 自动部署

维护者推送语义化版本标签后，Release 工作流为 `linux/amd64` 和 `linux/arm64` 构建服务镜像，并发布部署包、SHA-256 校验清单和 Qt 安装包。[Release 工作流](../.github/workflows/release.yml)

```bash
git tag vX.Y.Z
git push origin vX.Y.Z
```

稳定版本发布后，Deploy 工作流通过 SSH 更新 `production` 环境的宿主机 Compose 部署。该环境需配置 `DEPLOY_HOST`、`DEPLOY_USER`、`DEPLOY_DIR`、`DEPLOY_SSH_KEY` 和 `DEPLOY_SSH_KNOWN_HOSTS`，可用 `DEPLOY_PORT` 覆盖默认端口 22。[Deploy 工作流](../.github/workflows/deploy.yml)

部署脚本先校验发布包的 SHA-256，再对照目标部署目录检查 SQL 迁移文件。检测到新增或内容变更时，默认在更新服务前停止。数据库管理员按升级步骤应用 SQL 后，在 Actions 中手动运行 Deploy，填写同一版本的 `tag` 并启用 `allow_new_migrations`。[数据库升级步骤](#12-已有数据库升级迁移)

通过检查后，脚本备份 Compose 文件、更新镜像与编排，并检查首页及匿名访问模型列表的响应。部署后检查失败且有上一版 Compose 备份时，脚本会尝试恢复上一版服务。[部署脚本](../scripts/deploy.py)

允许匿名拉取镜像时，将 `chat` 镜像包设为 **Public**。[GHCR 包管理](https://github.com/users/furina1365/packages?repo_name=chat)

---

## 3. 方式二：Linux 二进制部署

### 3.1 编译并打包

在与目标服务器相同架构和发行版版本的 Linux 环境中构建 Release 版本（推荐 Reactor 版本以消除运行期 `liburing` 依赖；若目标内核支持 `io_uring` 且已安装 `liburing`，可改为 `-DNET_BACKEND=proactor`）：

```bash
cmake -S . -B build-binary -DCMAKE_BUILD_TYPE=Release -DNET_BACKEND=reactor
cmake --build build-binary --target server -j

mkdir -p deploy/binary
tar --exclude=frontend/node_modules -czf deploy/binary/chat-binary.tar.gz \
  frontend config.json.example nginx.conf.example \
  backend/db/schema.sql backend/db/migrations scripts/set-admin-password.py README.md \
  -C build-binary server

ssh user@your-server 'mkdir -p ~/chat'
scp deploy/binary/chat-binary.tar.gz user@your-server:~/chat/
```

### 3.2 目标服务器运行

目标机器仅需运行时共享库（`libcurl`、`OpenSSL`、`libmysqlclient`、`libstdc++`、ICU 及系统 CA 证书），无需编译器、Node.js 或 Python。ICU 版本需与构建时链接的共享库匹配：

```bash
cd ~/chat
tar -xzf chat-binary.tar.gz
cp -n config.json.example config.json
chmod 600 config.json
nano config.json

# 检查动态库依赖，补装标记为 not found 的运行库
ldd ./server

# 从工作目录启动（读取当前目录的 config.json 和 frontend/）
./server
```

### 3.3 使用 systemd 托管（推荐）

创建 `/etc/systemd/system/chat.service`（按需修改 `User` 与 `WorkingDirectory`）：

```ini
[Unit]
Description=Chat AI Web Server
After=network-online.target mysql.service redis-server.service
Wants=network-online.target

[Service]
Type=simple
User=chat
WorkingDirectory=/home/chat/chat
ExecStart=/home/chat/chat/server
Restart=on-failure
RestartSec=3
LimitNOFILE=65535

[Install]
WantedBy=multi-user.target
```

启用并启动：

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now chat.service
sudo systemctl status chat.service
```

---

## 4. Nginx 反向代理与 HTTPS

同机 Nginx 部署可省略 `server.host`，或显式设置为 `127.0.0.1`。生产部署保持 `server.enable_test_routes` 关闭。

仓库提供开箱即用的 [`nginx.conf.example`](../nginx.conf.example)，通过 `upstream chat_backend` 开启到后端的 HTTP/1.1 Keep-Alive 长连接池（`keepalive 64;`、`keepalive_timeout 50s;`，短于后端 Release 默认的 60 秒空闲超时以规避并发复用的竞态；配合 `proxy_http_version 1.1` 与 `proxy_set_header Connection ""`），已为 SSE 流式输出关闭代理缓冲（`proxy_buffering off`、`proxy_cache off`）并放宽读取超时（`proxy_read_timeout 300s`），同时默认开启面向前端静态资源与 JSON 响应的 Gzip 压缩（`gzip_proxied any`、`gzip_comp_level 2`、`gzip_min_length 256`；`gzip_types` 不包含 `text/event-stream`，不影响 SSE 实时推送）：

```bash
cp -n nginx.conf.example nginx.conf
# 将 server_name 修改为你的域名，确认 upstream chat_backend 指向 127.0.0.1:53411
nano nginx.conf

sudo cp nginx.conf /etc/nginx/conf.d/chat.conf
sudo nginx -t && sudo systemctl reload nginx
```

**HTTPS 安全检查清单：**
1. 在 Nginx 站点块中配置 TLS 证书（如 Certbot / Let's Encrypt）并强制 HTTPS 跳转。
2. 确认 `config.json` 中的 `auth.secure_cookie` 为 `true`。
3. 同源反向代理部署时，`auth.allowed_origins` 保持为空数组 `[]` 即可；后端支持结合 `Sec-Fetch-Site: same-origin` 处理反代 TLS 终止场景。

---

## 5. 升级与多实例部署

- **版本升级**：备份配置、数据库和 Library 内容目录，停止应用并解压新版包，应用所需的数据库迁移后再启动新版。
- **Turnstile 配置升级**：启动新版前删除旧 `auth.turnstile.chat.enabled`，并设置 `auth.turnstile.enabled`。[Turnstile 配置迁移](configuration.md#turnstile-配置迁移)
- 已显式配置的 `server.host`（包括 `0.0.0.0`）在升级后继续生效。同机 Nginx 部署若要改为只监听本机，删除该字段或将其设为 `127.0.0.1`，然后重启应用。
- **水平扩展多实例**：
  - 多个 `server` 实例可部署在不同端口或主机上，前置 Nginx 做负载均衡。
  - 所有实例必须指向同一套 MySQL 与 Redis 逻辑主节点，并使用完全一致的 `auth.key_namespace`、`auth.session_namespace`、`email.key_namespace` 和 `auth.session_idle_seconds`。
  - 使用同一 MySQL 数据库的实例需将各自的 `library.storage_dir` 指向同一可读写的共享目录，并以相同的有效 UID 运行。跨主机部署时，将同一份共享存储挂载到各主机。
  - 限流、设备会话、密码变更撤销与生成租约均基于 MySQL/Redis 共享状态，天然支持多实例一致。
  - 生成任务的取消信号保存在执行任务的进程内，停止生成请求需到达该实例。
