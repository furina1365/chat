# 生产部署指南

本服务设计为单进程轻量化部署，复用宿主机或独立部署的 MySQL 8、Redis 与 Nginx。支持 **Docker Compose** 与 **Linux 原生二进制** 两种标准方式。

> [!NOTE]
> 应用固定从**当前工作目录**读取 `config.json` 与 `frontend/` 静态资源。请确保运行目录包含这两项。

---

## 目录

- [1. 准备数据库与管理密码](#1-准备数据库与管理密码)
- [2. 方式一：Docker Compose 部署](#2-方式一docker-compose-部署)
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

启动新版前，先停止应用。由具备表结构变更权限的数据库管理员执行尚未应用的迁移，每个文件执行一次。新安装直接导入 `schema.sql`。

```bash
# 缺少用户管理字段时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261114-admin.sql
# 升级到支持回复续写的版本时执行
mysql -h 127.0.0.1 -u example_db_admin -p example_db < backend/db/migrations/20261128-continue-reply.sql
```

升级前的回复可查看、重放和重新生成。续写需要原模型信息，从升级后生成的回复开始记录。

### 1.3 配置 `/admin` 管理后台密码（可选）

用户管理入口位于 `/admin`，使用独立管理密码登录（不与普通用户共享会话）。在准备好的 `config.json` 目录下运行：

```bash
python3 scripts/set-admin-password.py
```

脚本会以 scrypt 哈希写入 `auth.admin_password_hash`，重启服务生效；字段留空时关闭管理后台登录。

---

## 2. 方式一：Docker Compose 部署

[`Dockerfile`](../Dockerfile) 基于 Ubuntu 24.04 多阶段构建，内置前端静态资源与 Reactor（`epoll`）后端二进制，以非 root 用户（UID `10001`）运行。[`compose.yaml`](../compose.yaml) 默认使用 Linux `host` 网络模式，直接访问宿主机 `127.0.0.1:3306`（MySQL）和 `127.0.0.1:6379`（Redis）。

应用在宿主机网络上默认监听 `127.0.0.1:53411`，同机 Nginx 可直接连接该地址。

### 2.1 在有源码的机器上直接构建启动

```bash
cp -n config.json.example config.json
# 编辑 config.json，填写 MySQL、Redis 与模型 API Key
docker compose up -d --build
```

### 2.2 本机打包镜像并离线部署到目标服务器

适合目标服务器不安装编译器、CMake 或 Node.js 的场景（要求本机与目标机 CPU 架构一致，目标机已安装 Docker Engine 与 Compose 插件）：

**本机构建并打包：**

```bash
mkdir -p deploy/docker
docker compose build server
docker save -o deploy/docker/chat-images.tar server:latest
tar -czf deploy/docker/chat-deploy.tar.gz \
  compose.yaml config.json.example nginx.conf.example \
  backend/db/schema.sql backend/db/migrations scripts/set-admin-password.py README.md \
  -C deploy/docker chat-images.tar
rm deploy/docker/chat-images.tar

ssh user@your-server 'mkdir -p ~/chat'
scp deploy/docker/chat-deploy.tar.gz user@your-server:~/chat/
```

**目标服务器首次部署：**

```bash
cd ~/chat
tar -xzf chat-deploy.tar.gz
docker load -i chat-images.tar
cp -n config.json.example config.json
nano config.json
```

> [!IMPORTANT]
> 容器进程以 UID `10001` 运行，请确保宿主机上的 `config.json` 允许该用户读取（例如 `chmod 644 config.json` 或将属组设为 `10001` 并设为 `640`）。

启动服务：

```bash
docker compose up -d --no-build --pull never
```

### 2.3 常用运维与更新

```bash
# 查看实时日志
docker compose logs -f server

# 仅修改 config.json 后重新加载
docker compose up -d --no-build --force-recreate server

# 停止并移除容器
docker compose down
```

将新版 `chat-deploy.tar.gz` 上传至目标机器。停止应用并解压，再按 [数据库升级步骤](#12-已有数据库升级迁移) 应用所需迁移。

```bash
cd ~/chat
docker compose stop server
tar -xzf chat-deploy.tar.gz
```

迁移完成后加载镜像并启动。

```bash
docker load -i chat-images.tar
docker compose up -d --no-build --pull never
```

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

目标机器仅需运行时共享库（`libcurl`、`OpenSSL`、`libmysqlclient`、`libstdc++` 及系统 CA 证书），无需编译器、Node.js 或 Python：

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

仓库提供开箱即用的 [`nginx.conf.example`](../nginx.conf.example)，已为 SSE 流式输出关闭代理缓冲（`proxy_buffering off`、`proxy_cache off`）并放宽读取超时（`proxy_read_timeout 300s`）：

```bash
cp -n nginx.conf.example nginx.conf
# 将 server_name 修改为你的域名，确认 proxy_pass 指向 http://127.0.0.1:53411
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

- **版本升级**：备份配置与数据库，停止应用并解压新版包，应用所需的数据库迁移后再启动新版。
- 已显式配置的 `server.host`（包括 `0.0.0.0`）在升级后继续生效。同机 Nginx 部署若要改为只监听本机，删除该字段或将其设为 `127.0.0.1`，然后重启应用。
- **水平扩展多实例**：
  - 多个 `server` 实例可部署在不同端口或主机上，前置 Nginx 做负载均衡。
  - 所有实例必须指向同一套 MySQL 与 Redis 逻辑主节点，并使用完全一致的 `auth.key_namespace`、`auth.session_namespace`、`email.key_namespace` 和 `auth.session_idle_seconds`。
  - 限流、设备会话、密码变更撤销与生成租约均基于 MySQL/Redis 共享状态，天然支持多实例一致。
