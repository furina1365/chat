# 本地 Git 原生 Postman 与 OpenAPI 契约回归

本项目将 Postman 仅作为**完全本地、Git 原生（Native Git）的 API 开发与测试工具**使用，不依赖 Postman Cloud 账号、云端工作区、`POSTMAN_API_KEY` 或任何云端上报（见 [ADR-0004](../docs/adr/0004-local-git-native-postman-and-openapi.md)）。

## 目录结构

| 路径 | 职责 |
| --- | --- |
| [specs/chat.openapi.yaml](specs/chat.openapi.yaml) | 50 个生产 HTTP 接口的 OpenAPI 3.1 定义 |
| [collections/chat/](collections/chat/) | 常规全量 v3 集合（按请求拆分 YAML、代表性 Saved Examples、`pm.test` 断言） |
| [collections/chat-turnstile/](collections/chat-turnstile/) | 人机验证与短期访问凭证专项 v3 集合（`auth.turnstile.enabled=true`） |
| [environments/local.environment.yaml](environments/local.environment.yaml) | 开发者本机联调默认环境（不含任何密钥） |
| [environments/ci.environment.yaml](environments/ci.environment.yaml) | 隔离测试与 CI 模板环境（运行时通过 `--env-var` 注入临时地址与随机口令） |
| [../docs/api.md](../docs/api.md) | 面向人与 Agent 阅读的接口约定与协议说明文档 |

## 覆盖范围

两套 v3 集合覆盖 53 个 `/api/*` 路由，包括 50 个生产路由和 3 个由 `server.enable_test_routes` 开启的测试路由。

### `collections/chat/`（`auth.turnstile.enabled=false`）
| 文件夹 | 覆盖范围 |
| --- | --- |
| `01 公共路由与访问保护` | 问候/回显/内部错误测试路由、认证公开配置、首页与配置文件保护、CORS、匿名鉴权、CSRF |
| `02 注册登录与账号设置` | 用户名与密码边界、注册登录、改用户名、密码二次验证、找回统一受理、`X-Chat-Session` 冲突、`_renewal` 续期 Cookie、`recover_session` 恢复、关闭态聊天凭证状态与签发拒绝 |
| `03 对话与参数校验` | 模型列表与思考强度、个人与全站 Token 用量、对话增改查与分页、参数/JSON/旧字段校验 |
| `04 聊天持久化、幂等与回复版本` | JSON、SSE、默认流式、幂等重放、重新生成、分支切换、思考按需加载、消息分页与上下文、`reasoning_effort`、截断后继续生成、主动停止在途与不存在生成、Token 用量累计 |
| `05 账号隔离与设备会话` | 跨账号读写隔离、多设备列表与单设备撤销 |
| `06 邮箱绑定与找回（需测试收件桥）` | 发送验证码、绑定邮箱、邮箱登录、二次验证隔离、重置密码、解绑（未传 `test_mail_url` 时手工模式优雅跳过；隔离/CI 模式要求零跳过） |
| `07 修改密码、清理与退出全部设备` | 删除对话、改密撤销全部会话、退出全部设备、账号隔离与退出当前设备 |
| `08 管理端接口与会话隔离` | 全部 6 个管理接口（登录/状态/退出/用户搜索分页/启停用户/强制下线）及管理 Cookie 与普通用户 Cookie 隔离 |
| `09 资料库` | 账号隔离、文件与文本上传和下载、上传幂等、搜索与游标、条目保留期限、分享权限继承、访客读取与链接撤销 |
| `10 聊天附件` | 私有文件上传、读取和丢弃，文本模式与图片模式、正文和原图上游校验、历史追问、跨账号隔离 |

### `collections/chat-turnstile/`（`auth.turnstile.enabled=true` + 模拟 Siteverify）
| 文件夹 | 覆盖范围 |
| --- | --- |
| `01 人机验证与短期访问凭证` | 开启态 `/api/auth/config`、带人机验证的注册/普通登录/管理登录（含缺令牌、无效令牌与重复令牌拦截）、短期访问凭证查询和签发、次数耗尽拦截与续签 |

## 同步维护规范（开发者与 Agent 必读）

每次新增、修改或删除任意后端 HTTP 接口，必须在同一变更中同步更新以下四处并通过校验：
1. 后端路由实现；
2. [specs/chat.openapi.yaml](specs/chat.openapi.yaml)（50 个生产接口的 Schema 与状态码）；
3. [collections/chat/](collections/chat/) 或 [collections/chat-turnstile/](collections/chat-turnstile/)（请求 YAML、`pm.test` 断言、以及该生产接口的代表性 Saved Example）；
4. [../docs/api.md](../docs/api.md)。

## 本地校验与运行

所有命令均需独立的官方 **Postman CLI**（不是 Postman 桌面客户端）。若本机未安装，可执行：

```bash
npm install -g postman-cli
```

若本机 `PATH` 中的 `postman` 指向 Postman 桌面客户端，可将 Postman CLI 安装为独立命令 `postman-cli` 或通过 `POSTMAN_CLI=/path/to/postman-cli` / `--postman` 指定；仓库脚本会自动拦截桌面客户端二进制，避免误拉起 GUI。

### 1. 静态契约门禁（零数据库、零云端）

需要 Python 3、PyYAML 和支持 JSON Schema 2020-12 的 jsonschema 4.x。在 Ubuntu 24.04 上可运行 `sudo apt-get install python3-yaml python3-jsonschema`。

```bash
python3 scripts/check-api-contract.py
python3 tests/core/test_api_contract.py
```

首条命令执行 Postman CLI 集合和环境 lint、离线 OpenAPI 3.1 语法与本地 `$ref` 校验，以及后端、OpenAPI、Postman 和 `docs/api.md` 的路由一致性检查。它按请求方法、路径和响应状态码匹配 Saved Example，按 OpenAPI 的 `application/json` schema 检查响应正文。SSE 和文件下载示例按响应的 Content-Type 区分。第二条命令用临时集合副本回归检查错误定位。

### 2. 隔离实时接口回归（复用本机 MySQL/Redis 或专用 Docker 容器）

先构建带测试 Siteverify 端点的服务端二进制（支持同时验证 Reactor 与 Proactor）：

```bash
cmake -S . -B build-reactor -DNET_BACKEND=reactor -DCHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT=ON
cmake --build build-reactor --target server --parallel 4

cmake -S . -B build-proactor -DNET_BACKEND=proactor -DCHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT=ON
cmake --build build-proactor --target server --parallel 4
```

默认连接本机 MySQL 和 Redis。按[测试数据库配置](../docs/testing.md#测试数据库)准备回归账号和连接信息。需要在本机服务不可用时回退到专用 Docker 容器，可显式设置 `CHAT_TEST_DATABASES=auto`。

运行两套集合。脚本为本轮创建单独的 MySQL 测试库和 Redis 键前缀，启动模拟模型、TLS SMTP 收件桥和 Siteverify，并校验请求、断言及上游调用次数。

```bash
python3 scripts/test-postman.py \
  --reactor build-reactor/server \
  --proactor build-proactor/server \
  --suite all
```

可选验证手工无收件桥的优雅跳过模式：

```bash
python3 scripts/test-postman.py --reactor build-reactor/server --suite chat --no-mail
```

### 3. 直接对运行中的本机服务手工执行

```bash
postman collection run postman/collections/chat \
  -e postman/environments/local.environment.yaml \
  --env-var base_url=http://localhost:53411 \
  --env-var admin_password='your-local-test-admin-password' \
  --no-report-events
```
