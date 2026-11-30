<div align="center">

# Chat

**基于 C++17 双模网络引擎（`io_uring` / `epoll`）与原生 TypeScript 构建的自托管全栈 AI 对话服务**

[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)](CMakeLists.txt)
[![Linux](https://img.shields.io/badge/Network-io__uring%20%7C%20epoll-FCC624?logo=linux&logoColor=black)](#网络引擎切换)
[![TypeScript](https://img.shields.io/badge/Frontend-TypeScript%20(Zero%20Framework)-3178C6?logo=typescript&logoColor=white)](frontend/package.json)
[![MySQL & Redis](https://img.shields.io/badge/Storage-MySQL%208%20%2B%20Redis-4479A1?logo=mysql&logoColor=white)](docs/configuration.md)
[![Docker](https://img.shields.io/badge/Deploy-Docker%20%7C%20Binary-2496ED?logo=docker&logoColor=white)](docs/deployment.md)
[![GitHub Releases](https://img.shields.io/github/v/release/furina1365/chat?label=Release&logo=github)](https://github.com/furina1365/chat/releases)
[![GHCR](https://img.shields.io/badge/GHCR-amd64%20%7C%20arm64-2496ED?logo=docker&logoColor=white)](https://github.com/users/furina1365/packages?repo_name=chat)

[核心特性](#核心特性) · [界面预览](#界面预览) · [架构概览](#架构概览) · [快速开始](#快速开始) · [模型协议](#支持的模型协议) · [文档导航](#文档导航) · [Releases](https://github.com/furina1365/chat/releases)

</div>

---

## 简介

**Chat** 是一个从底层网络运行时到前端交互完全自主构建的全栈 AI 对话应用：后端使用 **C++17** 实现，自带可在编译期切换的 **Linux `io_uring` Proactor / `epoll` Reactor** 网络库、`llhttp` HTTP/1.1 解析器、SSE 流式网关与多级有界线程池；前端采用 **严格 TypeScript + 原生 HTML/CSS**，无重型前端框架与运行时 CDN 依赖。

同一可执行文件同时托管 Web 页面、账号鉴权、对话历史、`/admin` 管理后台以及 OpenAI / Anthropic 多协议上游模型调用，适用于个人自托管、团队内部 AI 门户以及高性能 C++ 网络编程工程参考。

---

## 界面预览

<div align="center">
  <img src="docs/assets/chat-desktop.png" alt="Chat 桌面端对话与 Markdown / KaTeX 公式渲染界面" width="900" />
  <br />
  <sub>桌面端主界面：流式对话、Markdown 排版与 KaTeX 数学公式渲染</sub>
</div>

<details>
<summary>查看更多界面截图（移动端自适应 / 管理后台）</summary>
<br />
<table>
  <tr>
    <td align="center" width="32%">
      <img src="docs/assets/chat-mobile.png" alt="Chat 移动端自适应界面" height="360" />
      <br />
      <sub>移动端自适应布局</sub>
    </td>
    <td align="center" width="68%">
      <img src="docs/assets/admin-desktop.png" alt="Chat 用户管理后台 /admin" height="360" />
      <br />
      <sub>独立鉴权的 <code>/admin</code> 用户管理后台</sub>
    </td>
  </tr>
</table>
</details>

---

## 核心特性

- **双模 Linux 网络引擎**：自研 `chat_net` 静态库封装公共网络抽象，支持编译期一键切换 **`io_uring`（Proactor）** 与 **`epoll`（Reactor）**，保留异步完成模型与就绪模型的真实语义；搭配 `llhttp` 严格增量解析、连接有界缓冲与 `1 MiB` 单连接流式背压保护。
- **多协议 LLM 网关与流式可靠性**：统一适配 `openai-completions`、`openai-responses`、`anthropic-messages` 三大协议；原生支持 SSE 流式输出、正文与思考过程（Reasoning / Thinking）分离展示、客户端断连即时取消上游请求。
- **可恢复生成与多版本历史分支**：基于 `request_id` 的请求幂等去重、生成租约（Lease）后台自动续期、定时/定量进度快照落盘；支持停止后保存已输出内容、在原回复续写、重新生成和切换回复版本。新对话在零输出时失败，刷新后可对原问题重新生成。
- **生产级认证体系与管理后台**：账号密码使用随机盐 + scrypt（OWASP 参数）哈希，Redis 管理多设备会话与共享限流；支持用户名/邮箱登录、SMTP 验证码绑定与找回密码、敏感操作二次复验、单台/全设备强制下线，以及独立密码登录的 `/admin` 用户管理后台。
- **零框架轻量前端**：严格 TypeScript + 原生 CSS，内置 `markdown-it`、KaTeX 公式、`highlight.js` 代码高亮、DOMPurify 清理、**SVG 安全预览与沙箱化 HTML 实时预览**；构建产物随仓库提交，部署无需 Node.js 或外部 CDN。

---

## 架构概览

```mermaid
flowchart LR
    Client["Web 浏览器 / API 客户端"]
    Proxy["Nginx 反向代理 (可选 TLS)"]

    subgraph Server["C++17 单进程服务 (build/server)"]
        Net["chat_net：io_uring Proactor / epoll Reactor"]
        Http["HTTP/1.1 (llhttp) · 路由 · SSE 编码"]
        Api["ApiHandler：Origin/CSRF 校验 · 鉴权 · 限流"]
        BizPool["有界业务线程池：Auth / History / Admin"]
        ModelPool["有界模型线程池：ModelManager + libcurl"]
        Lease["后台租约续期线程"]
    end

    MySQL[("MySQL 8：账号 · 对话 · 消息分支")]
    Redis[("Redis：多设备会话 · 限流 · 验证码")]
    SMTP["SMTP 邮件服务"]
    LLM["上游 LLM API：OpenAI / Anthropic / DeepSeek"]

    Client --> Proxy --> Net
    Net --> Http --> Api
    Api --> BizPool
    Api --> ModelPool
    BizPool --> MySQL
    BizPool --> Redis
    BizPool --> SMTP
    ModelPool --> LLM
    ModelPool --> MySQL
    Lease -.-> MySQL
```

### 目录结构

```text
.
├── backend/
│   ├── main.cc                # 进程入口与信号优雅退出
│   ├── ServerConfig.*         # config.json 严格加载与校验
│   ├── net/                   # 双模网络库 chat_net（公共接口 + reactor/epoll + proactor/io_uring）
│   ├── http/                  # HTTP/1.1 服务、路由、llhttp 封装与 SSE 流式响应
│   ├── ai/                    # 模型管理、增量 SSE 解析与多协议客户端
│   ├── auth/                  # 账号、scrypt、Redis 多设备会话、验证码与 SMTP 投递
│   ├── history/               # 归属校验、游标分页、多版本分支与幂等快照落盘
│   ├── db/                    # SOCI MySQL / redis++ 连接池、schema.sql 与 migrations/
│   └── core/                  # 服务装配、业务/模型线程池与 API 路由实现
├── frontend/
│   ├── index.html / admin.html
│   ├── src/                   # TypeScript 源码、样式与编译产物
│   └── vendor/                # 本地打包的 Markdown / KaTeX / 高亮 / DOMPurify 资源
├── scripts/                   # 管理员密码设置脚本与 Python 回归测试套件
├── postman/                   # 145 用例 Postman 接口回归集合
├── docs/                      # 配置、部署、API、认证架构与测试文档
├── CMakeLists.txt             # C++17 构建与 FetchContent 依赖校验
├── Dockerfile / compose*.yaml # 多架构容器镜像与默认/独立全栈/本地构建编排
└── config*.json.example / .env.standalone.example  # 配置与独立全栈环境变量模板
```

### 网络引擎切换

| 后端 | `NET_BACKEND` 值 | 内核/系统依赖 | 适用场景 |
| --- | --- | --- | --- |
| **Proactor（默认）** | `proactor` | Linux 内核启用 `io_uring` + `liburing-dev` | 现代 Linux 主机体验异步完成模型 |
| **Reactor** | `reactor` | 通用 Linux（无需 `liburing`） | 容器、受限沙箱或旧内核生产部署 |

```bash
# 方式一：独立构建目录（推荐，方便双后端并行对比验证）
cmake -S . -B build-proactor -DNET_BACKEND=proactor && cmake --build build-proactor -j
cmake -S . -B build-reactor  -DNET_BACKEND=reactor  && cmake --build build-reactor  -j

# 方式二：在已有 build 目录中快捷切换
cd build && make reactor   # 切换为 epoll Reactor
cd build && make proactor  # 切换回 io_uring Proactor
```

---

## 快速开始

### 1. 安装依赖

需要 **C++17 编译器**、**CMake 3.23+**、**MySQL 8** 和 **Redis**。在 Ubuntu / Debian 上安装编译与运行依赖：

```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config \
  libcurl4-openssl-dev libssl-dev libmysqlclient-dev liburing-dev mysql-client
```

> CMake 首次配置会自动通过 `FetchContent` 下载并校验 SHA-256，静态链接 `SOCI 4.1.4`、`redis-plus-plus 1.3.15`、`hiredis 1.3.0` 与 `fmt 11.2.0`；`llhttp 9.4.3` 与 `nlohmann/json 3.12.0` 已内嵌在 `backend/` 中，无需额外安装。

### 2. 准备配置与数据库

```bash
# 1) 复制配置模板并填写 MySQL、Redis 与模型 API Key
cp config.json.example config.json
```

> [!TIP]
> 本机通过 HTTP（`http://localhost:53411`）访问时，请将 `config.json` 中的 `auth.secure_cookie` 设为 `false`；上线 HTTPS 后再改回 `true`。SMTP 字段留空时自动禁用邮件功能，不影响用户名注册与登录。

```bash
# 2) 导入初始表结构（将 example_user / example_db 替换为你的实际值）
mysql -h 127.0.0.1 -u example_user -p example_db < backend/db/schema.sql

# 3) （可选）设置 /admin 用户管理后台独立密码
python3 scripts/set-admin-password.py
```

已有数据库须在启动新版前由数据库管理员执行尚未应用的迁移。升级到支持回复续写的版本时执行 `20261128-continue-reply.sql`。[数据库升级步骤](docs/deployment.md#12-已有数据库升级迁移)

### 3. 编译并启动

```bash
cmake -S . -B build
cmake --build build -j
./build/server
```

应用默认监听 `127.0.0.1:53411`。启动后访问 **[http://localhost:53411](http://localhost:53411)**（管理后台为 `/admin`）。

- `Enter` 发送消息，`Shift+Enter` 换行；生成过程中点击停止按钮可立即中断上游调用并保留已接收内容。
- 按 `Ctrl+C` 或发送 `SIGTERM` 可优雅关闭服务并取消在途模型请求。

### 4. Docker 快速启动

升级到使用 Turnstile 总开关的版本时，从现有配置中删除 `auth.turnstile.chat.enabled` 并设置 `auth.turnstile.enabled`。`true` 同时开启注册、普通登录、管理登录和聊天生成的人机验证，并要求配置站点密钥、服务端密钥和域名。`false` 关闭这四处验证。`auth.turnstile.chat` 下的 `credential_ttl_seconds` 和 `credential_max_generations` 可继续保留。[Turnstile 配置迁移](docs/configuration.md#turnstile-配置迁移)

直接从 [GitHub Releases](https://github.com/furina1365/chat/releases) 下载 `chat-deploy-vX.Y.Z.tar.gz` 与 `SHA256SUMS.txt` 并拉取预构建双架构镜像（`ghcr.io/furina1365/chat`，支持 `linux/amd64` 与 `linux/arm64`）。提供两种开箱即用的运行方式（升级迁移、本地源码构建 `compose.build.yaml`、离线打包与 Nginx HTTPS 见 [生产部署指南](docs/deployment.md)）：

**方式 A：复用宿主机 MySQL 与 Redis（默认，`compose.yaml`）**

```bash
sha256sum -c SHA256SUMS.txt
tar -xzf chat-deploy-vX.Y.Z.tar.gz
cp -n config.json.example config.json && chmod 644 config.json
# 编辑 config.json，填写 MySQL、Redis 与模型配置
docker compose pull && docker compose up -d
```

**方式 B：全栈独立部署（自带 MySQL 8.4 与 Redis 8.0，`compose.standalone.yaml`）**

MySQL 与 Redis 仅在内部网络运行，不向宿主机暴露 `3306` / `6379` 端口；应用默认监听 `127.0.0.1:53411`：

```bash
sha256sum -c SHA256SUMS.txt
tar -xzf chat-deploy-vX.Y.Z.tar.gz
cp -n .env.standalone.example .env && chmod 600 .env
cp -n config.standalone.json.example config.json && chmod 644 config.json
# 编辑 .env 与 config.json（使 mysql.password 与 MYSQL_PASSWORD 一致；本地 HTTP 试跑时将 auth.secure_cookie 设为 false）
docker compose -f compose.standalone.yaml up -d
```

> 在源码仓库中需从本地源码构建镜像时，可使用 `docker compose -f compose.yaml -f compose.build.yaml up -d --build`。

---

## 支持的模型协议

在 `config.json` 的 `models` 数组中按需添加一个或多个上游模型（支持 1–128 个），`GET /api/models` 返回 `provider`、`model` 和可用的思考强度。支持的 DeepSeek 模型可在输入区选择 High 或 Max，默认 High。

| `api` 类型 | 追加请求路径 | 说明 |
| --- | --- | --- |
| `openai-completions` | `{base_url}/chat/completions` | OpenAI 兼容协议，支持 DeepSeek 等思考模式 |
| `openai-responses` | `{base_url}/responses` | OpenAI Responses API，支持公开思考摘要 |
| `anthropic-messages` | `{base_url}/messages` | Anthropic Messages API，支持 `thinking` 块展示 |

最小配置示例（完整字段与限制见 [配置参考](docs/configuration.md)）：

```json
"models": [
  {
    "provider": "openai",
    "api": "openai-completions",
    "base_url": "https://api.example.invalid/v1",
    "api_key": "replace-with-your-model-api-key",
    "model": "example-model",
    "max_output_tokens": 4096
  }
]
```

---

## 开发与测试

### 前端开发（Node.js 22+）

前端源码位于 `frontend/src/*.ts`，编译产物随仓库提交以便零依赖部署。修改 TypeScript 后需重新构建：

```bash
cd frontend
npm ci
npm run typecheck   # 严格类型检查
npm run build       # 类型检查 + 打包浏览器脚本与 vendor 资源
```

> 若单独启动前端静态服务调试（如 `python3 -m http.server 8000 --directory frontend`），请在 `config.json` 的 `auth.allowed_origins` 中添加 `"http://localhost:8000"`。

### 自动化回归测试

仓库提供覆盖监听地址、测试路由开关、HTTP 分帧、SSE 空闲超时、断连取消、生成租约续期和回复续写的 Python 回归脚本，以及包含 145 个请求的 Postman 接口回归集合。

```bash
# HTTP 分块 / SSE 分帧单元测试
python3 scripts/test-sse-http-framing.py -v

# 双后端（Reactor + Proactor）隔离容器集成回归（需 Docker）
python3 scripts/test-server-safe-defaults.py \
  --reactor ./build-reactor/server \
  --proactor ./build-proactor/server

python3 scripts/test-sse-idle-timeout.py \
  --reactor ./build-reactor/server \
  --proactor ./build-proactor/server

python3 scripts/test-client-disconnect-cancel.py \
  --reactor ./build-reactor/server \
  --proactor ./build-proactor/server

python3 scripts/test-generation-lease.py \
  --reactor ./build-reactor/server \
  --proactor ./build-proactor/server

python3 scripts/test-continue-reply.py \
  --reactor ./build-reactor/server \
  --proactor ./build-proactor/server
```

完整测试矩阵、冒烟命令与故障验收步骤见 [测试文档](docs/testing.md) 与 [Postman 回归说明](postman/README.md)。

---

## 文档导航

| 文档 | 内容说明 |
| --- | --- |
| [配置与运行时参考](docs/configuration.md) | `config.json` 全部字段、默认值、范围校验、编译期选项与 HTTP/网络边界 |
| [生产部署指南](docs/deployment.md) | MySQL 初始化与迁移、Docker Compose、Linux 二进制 + systemd、Nginx HTTPS 与多实例部署 |
| [HTTP / SSE 接口文档](docs/api.md) | 账号、设备、管理后台、会话分支、幂等重试与 SSE 事件契约 |
| [认证架构设计](docs/auth-architecture.md) | 认证模块调用图、职责边界与安全策略设计 |
| [测试计划与回归指南](docs/testing.md) | P0/P1/P2 测试矩阵、接口冒烟脚本与异常恢复验收 |
| [Postman 接口回归集合](postman/README.md) | 145 请求自动化接口回归与本地隔离验收方法 |
| [领域术语表](GLOSSARY.md) | 对话、首段输出、继续生成与重新生成等统一术语定义 |

---

## 技术栈与第三方依赖

| 层次 | 组件 / 库 | 用途 |
| --- | --- | --- |
| 网络与 HTTP | 自研 `chat_net` (`epoll` / `io_uring`)、[llhttp 9.4.3](https://github.com/nodejs/llhttp) | 异步事件循环与严格 HTTP/1.1 增量解析 |
| 数据存储 | [SOCI 4.1.4](https://github.com/SOCI/soci)、[redis-plus-plus 1.3.15](https://github.com/sewenew/redis-plus-plus)、[hiredis 1.3.0](https://github.com/redis/hiredis) | MySQL 事务/参数绑定与 Redis 连接池 |
| 上游与基础 | libcurl、OpenSSL、[nlohmann/json 3.12.0](https://github.com/nlohmann/json)、[fmt 11.2.0](https://github.com/fmtlib/fmt) | HTTPS 模型流式调用、SMTP/TLS、scrypt 与 JSON 解析 |
| 前端渲染 | TypeScript 7、esbuild、[markdown-it](https://github.com/markdown-it/markdown-it)、[KaTeX](https://katex.org/)、[highlight.js](https://highlightjs.org/)、[DOMPurify](https://github.com/cure53/DOMPurify) | 严格类型前端、富文本公式渲染与 XSS 防护 |
