<div align="center">

# Chat

**自托管 AI 对话与资料库，支持 Web 和 Qt 桌面客户端**

[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)](CMakeLists.txt)
[![Linux](https://img.shields.io/badge/Network-io__uring%20%7C%20epoll-FCC624?logo=linux&logoColor=black)](#网络引擎切换)
[![TypeScript](https://img.shields.io/badge/Frontend-TypeScript%20(Zero%20Framework)-3178C6?logo=typescript&logoColor=white)](frontend/package.json)
[![MySQL & Redis](https://img.shields.io/badge/Storage-MySQL%208%20%2B%20Redis-4479A1?logo=mysql&logoColor=white)](docs/configuration.md)
[![Docker](https://img.shields.io/badge/Deploy-Docker%20%7C%20Binary-2496ED?logo=docker&logoColor=white)](docs/deployment.md)
[![GitHub Releases](https://img.shields.io/github/v/release/furina1365/chat?label=Release&logo=github)](https://github.com/furina1365/chat/releases)
[![GHCR](https://img.shields.io/badge/GHCR-amd64%20%7C%20arm64-2496ED?logo=docker&logoColor=white)](https://github.com/users/furina1365/packages?repo_name=chat)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[核心特性](#核心特性) · [界面预览](#界面预览) · [资料库](#使用资料库) · [架构概览](#架构概览) · [快速开始](#快速开始) · [模型协议](#支持的模型协议) · [文档导航](#文档导航) · [Releases](https://github.com/furina1365/chat/releases) · [License](LICENSE)

</div>

---

## 简介

**Chat** 是一个自托管 AI 对话应用。C++17 服务托管 Web 页面、账号鉴权、对话历史、资料库和 `/admin` 管理后台，并通过 OpenAI 兼容协议或 Anthropic Messages 调用上游模型。网络后端可在编译时选择 `io_uring` 或 `epoll`，浏览器界面使用 TypeScript 和原生 HTML/CSS。

---

## 界面预览

<div align="center">
  <img src="docs/assets/chat-desktop.png" alt="Chat 桌面端的 Markdown、KaTeX 公式和代码高亮" width="900" />
  <br />
  <sub>桌面端对话中的 Markdown、KaTeX 公式与代码高亮</sub>
</div>

<details>
<summary>查看更多界面截图（移动端 / 管理后台 / Qt 桌面端）</summary>
<br />
<table>
  <tr>
    <td align="center" width="32%">
      <img src="docs/assets/chat-mobile.png" alt="Chat 移动端深色主题下的对话界面" height="360" />
      <br />
      <sub>移动端深色主题</sub>
    </td>
    <td align="center" width="68%">
      <img src="docs/assets/admin-desktop.png" alt="Chat 用户管理后台 /admin" height="360" />
      <br />
      <sub>独立鉴权的 <code>/admin</code> 用户管理后台</sub>
    </td>
  </tr>
  <tr>
    <td align="center" colspan="2">
      <img src="docs/assets/chat-qt-desktop.png" alt="Chat Qt 桌面客户端的夜间首页" width="760" />
      <br />
      <sub>Qt WebEngine 桌面客户端</sub>
    </td>
  </tr>
</table>
</details>

---

## 核心特性

- **双模 Linux 网络引擎**通过 `chat_net` 在编译期选择 `io_uring`（Proactor）或 `epoll`（Reactor）。HTTP/1.1 由 `llhttp` 增量解析，单条 SSE 连接的跨线程待发送队列上限为 `1 MiB`。
- **多协议模型接入**支持 `openai-completions`、`openai-responses` 和 `anthropic-messages`。SSE 分开传输回复和可见的思考内容，服务检测到客户端断连后会取消上游请求。
- **可恢复生成与多版本历史**通过 `request_id` 去重，后台续期生成租约并保存进度快照。支持停止后保留已输出内容、重新生成和切换回复版本，兼容续写的模型可在原回复上继续生成。
- **滚动 Token 额度**由 Redis 记录个人和全站最近 24 小时的用量。达到任一额度后限制新的生成请求。[额度配置](docs/configuration.md#server服务与线程模型)
- **账号认证与管理后台**支持用户名或已验证邮箱登录、SMTP 验证码找回密码和设备会话管理。`/admin` 使用独立管理密码。可选的 Turnstile 验证覆盖注册、普通登录、管理登录与聊天生成。
- **资料库（Library）**支持临时保存和分享文件或文本，提供二维码、按条目设置的访问权限和浏览器本地 PDF 工具。[使用资料库](#使用资料库)
- **分级 Webhook 通知**支持通过飞书机器人发送启动告警、运行告警与周期汇总。`critical`、`warning` 和 `summary` 通道可独立配置。[通知配置](docs/configuration.md#notifications线上分级通知与周期汇总)
- **浏览器界面**支持浅色与深色主题、Markdown、KaTeX 公式、代码高亮、SVG 与沙箱内 HTML 预览。前端构建产物随仓库提交，可由 C++ 服务直接托管。
- **Qt WebEngine 桌面客户端**直接加载服务端的 Web 前端，首页、对话、资料库和主题与浏览器共用一套代码。GitHub Releases 提供 Ubuntu 24.04 的 `amd64` 与 `arm64` 安装包。[桌面客户端指南](qt-client/README.md)

---

## 使用资料库

登录网页版后，在对话侧栏打开 **Library**。可以拖入或选择文件，也可以粘贴文本。已保存的条目可以搜索或删除，还可以下载文件或复制文本。新条目默认保留 10 分钟。[大小、容量与保留配置](docs/configuration.md#library资料库)

新账号的默认分享权限为「仅自己」。可以在「权限设置」修改账号默认值，也可以为单个条目选择「知道链接的人」，让收件人匿名打开。点击条目上的「分享」，按需点击「生成链接」。跨设备访问可使用局域网地址或配置的分享域名，并复制链接或扫描二维码。[分享地址配置](docs/deployment.md#14-资料库存储与分享)

条目或链接到期时即停止分享，条目的有效权限变化时旧链接也立即失效。[分享权限和链接有效期](docs/api.md#资料库)

「图片转 PDF」和「合并 PDF」在浏览器内处理原始文件。生成的 PDF 可以直接下载，也可以保存到资料库。

---

## 架构概览

```mermaid
---
config:
  flowchart:
    nodeSpacing: 24
    rankSpacing: 36
    subGraphTitleMargin:
      bottom: 12
---
flowchart TB
    Client["浏览器 / Qt 桌面客户端 / API 客户端"]

    subgraph Server["Chat 服务 · C++17 单进程"]
        Net["chat_net<br/>io_uring Proactor<br/>epoll Reactor"]
        Http["HTTP/1.1 · llhttp<br/>路由 · JSON / SSE"]
        Web["frontend/ 静态文件<br/>对话与资料库（/）<br/>管理后台（/admin）"]
        Api["ApiHandler<br/>Origin / CSRF 校验"]
        BizPool["有界业务线程池<br/>会话鉴权 · 历史与管理<br/>准备生成任务"]
        VerifyPool["有界验证线程池"]
        Generation["generation<br/>准入 · 幂等回放 · 停止"]
        ModelPool["有界模型线程池<br/>模型调用 · 进度与终态"]
        Output["core · ChatOutput<br/>JSON / SSE 输出"]
        Lease["租约续期线程"]
        Auth["auth<br/>账号、会话与管理"]
        Library["library<br/>资料库条目、分享与清理"]
        Attachments["attachments<br/>聊天附件、提取与绑定"]
        Files["storage<br/>目录标识 · 文件读写与提交"]
        Adapter["ai · libcurl<br/>模型协议适配"]
        Storage["db<br/>MySQL / Redis 连接池"]
        Notify["notify · 可选通知服务<br/>有界队列 · 后台线程<br/>冷却去重 · 周期汇总"]
    end

    MySQL[("MySQL 8<br/>账号、对话、生成状态与条目元数据")]
    LibraryFiles[("资料库与聊天附件<br/>独立文件目录")]
    Redis[("Redis<br/>会话、限流、验证码<br/>聊天凭证与 Token 用量")]
    AuthServices["可选验证与邮件服务<br/>Cloudflare Turnstile<br/>SMTP"]
    LLM["上游模型 API<br/>OpenAI · Anthropic<br/>DeepSeek"]
    Feishu["飞书机器人 Webhook"]

    Client -->|HTTP 直连 / Nginx 代理| Server
    Net --> Http
    Http -->|页面与资源| Web
    Http -->|API| Api
    Api --> BizPool
    Api -->|Turnstile 验证请求| VerifyPool --> Auth
    BizPool -->|/api/chat| Generation
    Generation -->|runtime · 预留名额| ModelPool
    Generation -->|回放或拒绝| Output
    Generation --> Lease -->|history| Storage
    Generation -->|凭证| Auth
    Generation -->|加载本轮附件| Attachments
    ModelPool -->|增量与最终结果| Output
    BizPool --> Auth
    BizPool --> Library --> Storage
    BizPool --> Attachments --> Storage
    Attachments --> Files
    Library --> Files --> LibraryFiles
    BizPool -->|history / quota| Storage
    ModelPool -->|history / quota| Storage
    ModelPool --> Adapter --> LLM
    Auth --> Storage
    Auth --> AuthServices
    Storage --> MySQL
    Storage --> Redis
    Api -.->|运行异常事件| Notify
    ModelPool -.-> Notify
    Notify -->|分级通知与汇总| Feishu
```

一次生成从 [ChatRoutes.cc](backend/core/src/ChatRoutes.cc) 进入 [Generation::Start](backend/generation/src/Generation.cc)。历史事务先判断能否回放，只有新生成才需要准入。队列预留名额后再扣减凭证、开启事件流。[执行阶段](backend/generation/src/Execution.cc) 先保存首段有效输出，再推送给客户端，成功保存最终状态后才发送 `done`。

排查重试问题时，先用 `conversation_id` 和 `request_id` 核对历史记录。模型队列满时，启用凭证的请求会撤回占位，关闭凭证的请求通常会保留失败记录。前端由 [ConversationActivity](frontend/src/chat/activity.ts) 对照最新历史确认原请求，再由 [retryAction](frontend/src/chat/retry.ts) 统一决定按钮文案对应的操作。运行 `python3 -m tests.architecture` 可以检查后端模块间的直接依赖和私有头文件引用。

### 目录结构

```text
.
├── backend/
│   ├── main.cc                # 进程入口与信号优雅退出
│   ├── ServerConfig.*         # config.json 严格加载与校验
│   ├── net/                   # 双模网络库 chat_net（公共接口 + reactor/epoll + proactor/io_uring）
│   ├── http/                  # HTTP/1.1 服务、路由、llhttp 封装与 SSE 流式响应
│   ├── runtime/               # 有界队列、任务预留、取消与关停
│   ├── generation/            # 发送、重新生成、续写、租约与失败恢复
│   ├── ai/                    # 模型管理、增量 SSE 解析与多协议客户端
│   ├── auth/                  # 账号、scrypt、Redis 多设备会话、验证码与 SMTP 投递
│   ├── history/               # 归属校验、游标分页、多版本分支与幂等快照落盘
│   ├── attachments/           # 聊天附件上传、提取、选择校验与消息绑定
│   ├── library/               # 资料库条目、临时分享、容量与过期清理
│   ├── storage/               # 共享目录标识、安全文件读写与事务提交
│   ├── quota/                 # 个人与全站滚动 Token 配额与用量结算
│   ├── db/                    # SOCI MySQL / redis++ 连接池、schema.sql 与 migrations/
│   ├── notify/                # 分级通知、冷却去重、周期汇总与飞书 Webhook 投递
│   └── core/                  # 服务装配、API 路由、JSON / SSE 输出与静态资源
├── frontend/
│   ├── index.html / admin.html
│   ├── src/                   # TypeScript 源码、样式与编译产物
│   └── vendor/                # 本地打包的 Markdown / KaTeX / 高亮 / DOMPurify 资源
├── qt-client/                 # 独立构建的 Qt WebEngine 桌面客户端
├── scripts/                   # 管理员密码、迁移和打包工具
├── tests/                     # 按功能组织的 CTest 用例与测试设施
├── postman/                   # Postman 接口回归集合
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
# 分别构建两种后端
cmake -S . -B build-proactor -DNET_BACKEND=proactor
cmake --build build-proactor --parallel 4
cmake -S . -B build-reactor -DNET_BACKEND=reactor
cmake --build build-reactor --parallel 4

# 在已有构建目录中切换到所需后端
cmake --build build --target reactor
cmake --build build --target proactor
```

---

## 快速开始

从源码运行服务按第 1–3 步操作。使用发布镜像可直接查看 [Docker 快速启动](#4-docker-快速启动)。

### 1. 安装依赖

准备 **MySQL 8** 和 **Redis** 实例。源码构建需要 **C++17 编译器**和 **CMake 3.23+**。Ubuntu 24.04 的构建依赖如下。

```bash
sudo apt update
sudo apt install -y build-essential ca-certificates cmake pkg-config \
  libcurl4-openssl-dev libicu-dev libssl-dev libmysqlclient-dev liburing-dev mysql-client
```

> CMake 首次配置会自动通过 `FetchContent` 下载并校验 SHA-256，静态链接 `SOCI 4.1.4`、`redis-plus-plus 1.3.15`、`hiredis 1.3.0` 与 `fmt 11.2.0`；`llhttp 9.4.3` 与 `nlohmann/json 3.12.0` 已内嵌在 `backend/` 中，无需额外安装。

### 2. 准备配置与数据库

```bash
# 首次部署时复制模板，填写 MySQL、Redis 与模型配置
cp config.json.example config.json
```

首次部署时，由数据库管理员创建 MySQL 库与账号，导入 `backend/db/schema.sql`，并为应用账号授予日常读写权限。[初始化 MySQL](docs/deployment.md#11-初始化-mysql-数据库与最小权限账号)

本机通过 HTTP 访问时，将 `auth.secure_cookie` 设为 `false`。通过 HTTPS 部署时设为 `true`。

```bash
# 可选，设置 /admin 的独立管理密码
python3 scripts/set-admin-password.py
```

升级部署前，按需应用尚未执行的数据库迁移，并将旧的 Turnstile 配置迁移到 `auth.turnstile.enabled`。[数据库升级步骤](docs/deployment.md#12-已有数据库升级迁移) · [Turnstile 配置迁移](docs/configuration.md#turnstile-配置迁移)

### 3. 编译并启动

```bash
cmake -S . -B build
cmake --build build --parallel 4
./build/server --version
./build/server
```

从仓库根目录运行。服务启动时读取当前目录下的 `config.json`，并从 `frontend/` 提供页面。`--version` 显示构建标签与提交号，Web 首页和对话侧栏也显示该标签。`--network-backend` 显示网络后端。

在限制 `io_uring` 的环境中，配置构建时传入 `-DNET_BACKEND=reactor`。

应用默认监听 `127.0.0.1:53411`，管理后台位于 `/admin`。[打开本机 Chat](http://127.0.0.1:53411)

- 桌面浏览器用 `Enter` 发送，`Shift+Enter` 换行。触屏设备用 `Enter` 换行，点击发送按钮提交。点击停止按钮可取消生成并保留已输出内容。
- 按 `Ctrl+C` 或发送 `SIGTERM` 可关闭服务，并取消在途模型请求与 Webhook 投递。

### 4. Docker 快速启动

下载同一版本的 `chat-deploy-vX.Y.Z.tar.gz` 和 `SHA256SUMS.txt`，将下方命令中的 `vX.Y.Z` 换成下载的版本。发布包默认拉取对应版本的 `ghcr.io/furina1365/chat`，镜像使用 `epoll` Reactor，支持 `linux/amd64` 和 `linux/arm64`。[GitHub Releases](https://github.com/furina1365/chat/releases)

本机通过 HTTP 试跑时，在启动前将 `auth.secure_cookie` 设为 `false`。下列两种 Compose 部署都通过 `library_data` 卷保存资料库内容。[资料库存储与备份](docs/deployment.md#14-资料库存储与分享)

**方式 A：复用宿主机 MySQL 与 Redis（默认，`compose.yaml`）**

先在 Linux 宿主机上准备 MySQL、Redis 和表结构。Compose 使用宿主机网络。[宿主机部署步骤](docs/deployment.md#2-方式一docker-compose复用宿主机-mysqlredis默认)

```bash
sha256sum -c SHA256SUMS.txt
tar -xzf chat-deploy-vX.Y.Z.tar.gz
cp -n config.json.example config.json && chmod 644 config.json
# 编辑 config.json，填写 MySQL、Redis 与模型配置
docker compose pull && docker compose up -d
```

**方式 B：全栈独立部署（自带 MySQL 8.4 与 Redis 8.0，`compose.standalone.yaml`）**

MySQL 和 Redis 使用 Compose 内部网络。MySQL 数据卷为空时会自动导入 `backend/db/schema.sql`，应用默认通过宿主机的 `127.0.0.1:53411` 访问。

```bash
sha256sum -c SHA256SUMS.txt
tar -xzf chat-deploy-vX.Y.Z.tar.gz
cp -n .env.standalone.example .env && chmod 600 .env
cp -n config.standalone.json.example config.json && chmod 644 config.json
# 编辑 .env，设置 MYSQL_PASSWORD 与 MYSQL_ROOT_PASSWORD
# 编辑 config.json，同步 .env 中的 MySQL 库名、账号和应用密码，并填写上游 models
docker compose -f compose.standalone.yaml up -d
```

在源码仓库中可用 `docker compose -f compose.yaml -f compose.build.yaml up -d --build` 构建并启动本地镜像。离线打包、配置重载和 HTTPS 反代详见部署文档。[生产部署指南](docs/deployment.md)

### 5. 连接 Qt 桌面客户端

Qt 客户端连接提供完整 Web 页面的 Chat 服务。在 Ubuntu 24.04 上下载与系统架构对应的安装包，在下载目录运行以下命令，将 `vX.Y.Z` 换成下载的版本。[GitHub Releases](https://github.com/furina1365/chat/releases)

```bash
sudo apt install ./chat-qt-vX.Y.Z-linux-$(dpkg --print-architecture).deb
chat-qt
```

默认连接本机的 `http://127.0.0.1:53411`。连接其他服务器时，修改客户端配置中的 `server_url` 并重启客户端。[连接配置](qt-client/README.md#连接服务)

---

## 支持的模型协议

在 `config.json` 的 `models` 数组中按需添加一个或多个上游模型（支持 1–128 个），`GET /api/models` 返回 `provider`、`model` 和可用的思考强度。支持的 DeepSeek 模型可在输入区选择 High 或 Max，默认 High。

| `api` 类型 | 追加请求路径 | 说明 |
| --- | --- | --- |
| `openai-completions` | `{base_url}/chat/completions` | OpenAI 兼容协议，支持 DeepSeek 等思考模式 |
| `openai-responses` | `{base_url}/responses` | OpenAI Responses API，支持公开思考摘要 |
| `anthropic-messages` | `{base_url}/messages` | Anthropic Messages API，支持 `thinking` 块展示 |

在现有 `config.json` 中设置 `models` 字段，替换示例 URL、API Key 和模型名。[模型配置参考](docs/configuration.md#models模型协议与上游参数)

```json
{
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
}
```

---

## 开发与测试

### 前端开发（Node.js 22+）

前端入口是 `frontend/src/app.ts` 和 `frontend/src/admin.ts`。对话页由 `chat/workspace.ts` 组装，`chat/request.ts` 构造请求，`chat/events.ts` 解析 SSE，`chat/reply.ts` 更新消息，`chat/activity.ts` 根据历史恢复对话状态，`chat/retry.ts` 决定下一次重试的动作。账号、资料库和后台登录分别在 `auth/`、`library/` 和 `admin/` 下。

对话页样式在 `frontend/src/styles/` 中分模块维护，由 `frontend/scripts/build.cjs` 按层叠顺序合并为 `src/styles.css`。更新源码或依赖后，连同生成的脚本、样式和 HTML 中的资源版本一起提交。

```bash
cd frontend
npm ci
npm run typecheck   # 严格类型检查
npm test            # 在 Node.js 中测试流式回复、重试、草稿和会话隔离
npm run build       # 类型检查，打包脚本、样式和 vendor 资源，更新 HTML 引用
```

对话页和管理后台可直接通过 C++ 服务调试。单独调试对话页时，在仓库根目录运行 `python3 -m http.server 8000 --bind 127.0.0.1 --directory frontend`。浏览器访问 `http://127.0.0.1:8000`，API 仍由 `127.0.0.1:53411` 提供。将 `"http://127.0.0.1:8000"` 加入后端的 `auth.allowed_origins` 后重启服务。

### 自动化回归测试

启用测试构建后，CTest 提供 GoogleTest 单元测试、后端集成、浏览器、数据库隔离和发布检查的入口。Ubuntu 安装 `libgtest-dev` 和 Python 3，常规服务构建仍使用原命令。

```bash
cmake -S . -B build-reactor -DNET_BACKEND=reactor -DCHAT_BUILD_TESTS=ON \
  -DCHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT=ON
cmake --build build-reactor --parallel 4
ctest --test-dir build-reactor -L '^unit$' --output-on-failure
ctest --test-dir build-reactor -L '^integration$' --output-on-failure

cmake -S . -B build-proactor -DNET_BACKEND=proactor -DCHAT_BUILD_TESTS=ON \
  -DCHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT=ON
cmake --build build-proactor --parallel 4
ctest --test-dir build-proactor -L '^integration$' --output-on-failure
```

后端集成默认使用本机 MySQL 和 Redis。需要容器回退时，显式设置 `CHAT_TEST_DATABASES=auto`。发往 `master` 的 PR 会运行双后端单测与集成测试、数据库隔离、接口契约与 Postman 回归、前端构建与浏览器测试、Qt 桌面端与服务端联调、双架构 DEB 安装启动和发布脚本测试。[CTest 与浏览器回归](docs/testing.md#9-自动化组织与验收标准) · [测试数据库](docs/testing.md#测试数据库) · [Postman 回归](postman/README.md) · [仓库测试指南](docs/agents/testing.md)

---

## 文档导航

| 文档 | 内容说明 |
| --- | --- |
| [配置与运行时参考](docs/configuration.md) | `config.json` 字段和默认值、资料库容量和保留时间、编译选项与 HTTP 限制 |
| [生产部署指南](docs/deployment.md) | 数据库迁移、资料库持久卷、Docker 与二进制部署、Nginx HTTPS、版本发布与升级 |
| [HTTP / SSE 接口文档](docs/api.md) | 账号、设备、管理后台、资料库上传与分享、会话分支、幂等重试与 SSE 事件 |
| [Qt 桌面客户端](qt-client/README.md) | 安装包、源码构建和服务端连接配置 |
| [认证架构设计](docs/auth-architecture.md) | 认证模块调用图、职责边界与安全策略设计 |
| [测试计划与回归指南](docs/testing.md) | P0/P1/P2 测试矩阵、接口冒烟脚本与异常恢复验收 |
| [Postman 接口回归集合](postman/README.md) | 接口回归与本地隔离验收方法 |
| [领域术语表](GLOSSARY.md) | 对话、首段输出、继续生成与重新生成等统一术语定义 |

---

## 技术栈与第三方依赖

| 层次 | 组件 / 库 | 用途 |
| --- | --- | --- |
| 网络与 HTTP | 自研 `chat_net` (`epoll` / `io_uring`)、[llhttp 9.4.3](https://github.com/nodejs/llhttp) | 异步事件循环与严格 HTTP/1.1 增量解析 |
| 数据存储 | [SOCI 4.1.4](https://github.com/SOCI/soci)、[redis-plus-plus 1.3.15](https://github.com/sewenew/redis-plus-plus)、[hiredis 1.3.0](https://github.com/redis/hiredis) | MySQL 事务/参数绑定与 Redis 连接池 |
| 上游与基础 | libcurl、OpenSSL、[nlohmann/json 3.12.0](https://github.com/nlohmann/json)、[fmt 11.2.0](https://github.com/fmtlib/fmt) | 模型流式调用、Turnstile、SMTP、Webhook、scrypt 与 JSON 解析 |
| 前端渲染 | TypeScript 7、esbuild、[markdown-it](https://github.com/markdown-it/markdown-it)、[KaTeX](https://katex.org/)、[highlight.js](https://highlightjs.org/)、[DOMPurify](https://github.com/cure53/DOMPurify) | 严格类型前端、富文本公式渲染与 XSS 防护 |

---

## 许可证

本项目基于 [MIT License](LICENSE) 开源。
