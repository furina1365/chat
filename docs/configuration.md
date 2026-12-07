# 配置与运行时参考

服务启动时固定读取当前工作目录下的 `config.json`（不接受命令行端口参数），修改配置后重启生效。请从仓库根目录的 [config.json.example](../config.json.example) 复制生成本地 `config.json`；该文件已被 `.gitignore` 和 `.dockerignore` 忽略，请勿将真实密钥提交到代码仓库。

配置加载采用严格校验：缺失文件、非法 JSON、**未知字段、重复字段**、端口越界或非法数值都会在启动时明确报错退出。

---

## 目录

- [server（服务与线程模型）](#server服务与线程模型)
- [mysql（持久化存储）](#mysql持久化存储)
- [redis（会话、限流与验证码）](#redis会话限流与验证码)
- [auth（认证、Cookie 与管理密码）](#auth认证cookie-与管理密码)
- [email（验证码与 SMTP）](#email验证码与-smtp)
- [library（资料库）](#library资料库)
- [notifications（线上分级通知与周期汇总）](#notifications线上分级通知与周期汇总)
- [models（模型协议与上游参数）](#models模型协议与上游参数)
- [编译期选项与运行时边界](#编译期选项与运行时边界)

---

## `server`（服务与线程模型）

可省略整个对象或仅覆盖部分字段，未填写项使用后端默认值。

| 字段 | 代码默认值 | 示例模板值 | 约束与说明 |
| --- | --- | --- | --- |
| `host` | `"127.0.0.1"` | `"127.0.0.1"` | `127.0.0.1` 监听本机 IPv4，`0.0.0.0` 监听全部 IPv4，`::1` 监听本机 IPv6（通过 `http://[::1]:53411` 访问）。本机主机名绑定解析出的首个 IPv4/IPv6 地址。 |
| `port` | `53411` | `53411` | 整数 `1`–`65535` |
| `enable_test_routes` | `false` | `false` | 布尔值。仅在隔离回归环境中设为 `true`，以启用 `GET /api/hello`、`POST /api/echo` 和 `GET /api/test/error`。 |
| `io_threads` | `0` | `14` | `>= 0`；`0` 表示按 CPU 逻辑核数自动配置，正整数指定连接 IO 线程数（不含主接入线程） |
| `worker_threads` | `2` | `16` | `>= 1`；上游 LLM 模型调用工作线程数 |
| `business_threads` | `4` | `4` | `1`–`128`；账号、scrypt 密码哈希、邮件与历史查询业务线程数 |
| `business_queue_size` | `64` | `64` | `1`–`4096`；业务有界队列容量，队列满时返回 `503` |
| `model_queue_size` | `8` | `8` | `1`–`4096`；模型有界队列容量，队列满时返回 `503` |
| `personal_token_quota` | `1000000` | `1000000` | `>= 1`；每个账号的滚动 24 小时 Token 上限 |
| `site_token_quota` | `2000000` | `2000000` | `>= 1`；所有账号合计的滚动 24 小时 Token 上限 |
| `generation_lease_ms` | `300000` | `300000` | `>= 1000`（毫秒）；单次生成任务的租约时长（默认 5 分钟），排队、生成及进度落盘期间自动续期 |

同一个站点的服务实例使用相同的 Redis 实例、`auth.key_namespace` 和两项 Token 上限。

> [!NOTE]
> 两种网络后端都使用一个主接入线程，以及配置的 I/O、模型和业务工作线程。服务还会启动模型任务取消处理、资料库清理和聊天附件清理线程，并按需启动租约续期与通知线程。启用 Turnstile 时增加两个验证工作线程。

---

## `mysql`（持久化存储）

保存账号、对话、消息分支、`request_id` 幂等记录、资料库条目与聊天附件的元数据。资料库正文和聊天附件原文件保存在磁盘。服务通过 SOCI 的 MySQL 后端连接。[SOCI 4.1.4](https://github.com/SOCI/soci/tree/v4.1.4)

| 字段 | 示例值 | 约束与说明 |
| --- | --- | --- |
| `host` | `"127.0.0.1"` | Linux 上 `localhost` 走 Unix socket，`127.0.0.1` 走 TCP；本机 `auth_socket` 账号请填 `localhost` 并以对应系统用户启动 |
| `port` | `3306` | `1`–`65535` |
| `database` | `"example_db"` | 非空字符串；需提前建库并导入 [`backend/db/schema.sql`](../backend/db/schema.sql) |
| `username` | `"example_user"` | 非空字符串；运行账号需具备表的 `SELECT, INSERT, UPDATE, DELETE` 权限 |
| `password` | `""` | 允许空字符串（不提供密码） |
| `pool_size` | `8` | `>= 1`；单实例连接池上限，按需扩展 |
| `acquire_timeout_ms` | `1000` | `>= 1`（毫秒）；等待借用连接的超时时间 |
| `connect_timeout_seconds` | `5` | `>= 1`（秒）；MySQL 连接超时 |
| `io_timeout_seconds` | `5` | `>= 1`（秒）；MySQL 读写超时 |

**行为说明：**
- 启动时会建立并检查真实连接以及账号/历史表是否就绪；运行期遇到故障会丢弃坏连接并由后续请求重建，写入结果未知时不自动重放。
- 参数通过 SOCI `use()` 绑定，建立会话时仅在当前会话移除不兼容的 `NO_BACKSLASH_ESCAPES` 模式。
- 适配层硬限制单次查询最多返回 `2000` 行、累计 `16 MiB`；历史列表采用索引与游标分页。

---

## `redis`（会话、限流与验证码）

保存设备会话、多设备索引、共享限流计数、邮箱验证码与敏感操作二次复验证明。使用 [redis-plus-plus 1.3.15](https://github.com/sewenew/redis-plus-plus/tree/1.3.15) 与 `hiredis 1.3.0`。

| 字段 | 示例值 | 约束与说明 |
| --- | --- | --- |
| `host` | `"127.0.0.1"` | 非空字符串 |
| `port` | `6379` | `1`–`65535` |
| `username` | `""` | 未启用 ACL 时可留空 |
| `password` | `""` | 未启用认证时可留空 |
| `database` | `0` | `>= 0`；Redis 逻辑库编号 |
| `pool_size` | `8` | `>= 1`；单实例连接池上限 |
| `acquire_timeout_ms` | `1000` | `>= 1`（毫秒） |
| `connect_timeout_ms` | `3000` | `>= 1`（毫秒） |
| `io_timeout_ms` | `3000` | `>= 1`（毫秒） |

> [!TIP]
> 多实例部署时，所有实例必须连接同一套 MySQL 与 Redis 逻辑主节点，并保持相同的业务 `namespace` 与会话有效期配置。

---

## `auth`（认证、Cookie 与管理密码）

| 字段 | 示例值 | 约束与说明 |
| --- | --- | --- |
| `admin_password_hash` | `""` | `/admin` 独立管理密码的 scrypt 哈希；留空关闭管理后台登录，使用 `python3 scripts/set-admin-password.py` 生成 |
| `registration_enabled` | `true` | 是否开放新用户注册 |
| `turnstile` | 见下表 | 可选的注册和模型生成人机验证 |
| `min_password_length` | `8` | `8`–`128`（Unicode 字符数） |
| `max_password_length` | `128` | `min_password_length`–`128` |
| `key_namespace` | `"example:auth:account"` | 账号与限流键前缀 |
| `login_attempts` | `10` | `>= 1`；窗口内单登录标识最大尝试次数（全局同窗口上限为 `login_attempts × 100`） |
| `login_window_seconds` | `300` | `>= 1`（秒）；登录限流窗口 |
| `operation_attempts` | `20` | `>= 1`；账号操作限流次数 |
| `operation_window_seconds` | `60` | `>= 1`（秒）；账号操作限流窗口 |
| `password_verification_seconds` | `300` | `1`–`3600`（秒）；邮箱绑定/更换/解绑前的密码复验有效期，仅对当前会话有效 |
| `session_namespace` | `"example:auth:session"` | Redis 会话键前缀 |
| `session_idle_seconds` | `86400` | `>= 1`（秒）；普通会话闲置过期时间，有效请求自动滑动续期 |
| `cookie_name` | `"example_chat_session"` | 普通主 Cookie 名，`1`–`64` 位 `[A-Za-z0-9_-]`。普通续期 Cookie 名追加 `_renewal`，管理后台 Cookie 名追加 `_admin`（闲置 1 小时过期） |
| `secure_cookie` | `true` | 是否设置 Cookie `Secure` 属性；**本机 HTTP 调试请设为 `false`**，HTTPS 生产环境保持 `true` |
| `allowed_origins` | `[]` | 跨域白名单数组，填写完整来源（如 `"http://localhost:8000"`），不含路径或通配符；同源部署保持 `[]` |

### `auth.turnstile`

| 字段 | 默认值 | 约束与说明 |
| --- | --- | --- |
| `enabled` | `false` | 同时启用注册、普通用户登录、管理后台登录和聊天生成的人机验证 |
| `site_key` | `""` | 启用时填写 Cloudflare Managed Widget 的公开站点密钥 |
| `secret_key` | `""` | 启用时填写 Widget 的服务端密钥，仅留在部署配置中 |
| `expected_hostnames` | `[]` | 启用时至少填写一个实际域名，比如 `["chat.example.com"]`。使用小写域名，逐项精确匹配，支持 ASCII 国际化域名形式 |
| `timeout_ms` | `10000` | Siteverify 的连接与请求总时限，范围 `1000`–`30000` 毫秒 |
| `chat.credential_ttl_seconds` | `1800` | 短期访问凭证从签发起的有效期，单位为秒，须为正整数 |
| `chat.credential_max_generations` | `10` | 单张短期访问凭证最多能放行的新生成次数，须为正整数 |

将站点域名添加到 Cloudflare Widget 的域名列表。Turnstile 支持 DNS-only 部署。服务端向 Cloudflare HTTPS Siteverify 发出验证，并在校验通过后核销令牌。

启用后，注册和普通登录验证通过即为新会话签发短期访问凭证。同一登录会话的所有页面共用有效期和剩余次数。有效期到期或耗尽次数后，下一次新生成前需要重新验证。`auth.registration_enabled` 单独控制注册是否开放，关闭人机验证时仍可配置凭证有效期和次数。

#### Turnstile 配置迁移

1. 从实际部署使用的 JSON 配置中删除 `auth.turnstile.chat.enabled`，无论旧值为 `true` 或 `false`。新版在检测到该字段时会退出，并在启动日志中提示迁移。
2. 设置 `auth.turnstile.enabled`。设为 `true` 时四个入口同时开启人机验证，并须填写 `site_key`、`secret_key` 和 `expected_hostnames`。设为 `false` 时四个入口均关闭人机验证。保留 `auth.registration_enabled` 和 `auth.turnstile.chat` 下的有效期、次数设置。
3. 使用修改后的配置启动新版。已有普通会话和管理会话可继续使用。旧版页面持有的短期访问凭证在升级后失效。启用人机验证时，已有普通会话在下一次需要凭证的新生成时验证，管理员在下一次提交登录时验证。

**安全设计要点：**
- 用户密码采用随机盐 + scrypt 存储（`N=32768, r=8, p=3`，参照 [OWASP Password Storage Cheat Sheet](https://cheatsheetseries.owasp.org/cheatsheets/Password_Storage_Cheat_Sheet.html)）。
- Cookie 固定启用 `HttpOnly`、`SameSite=Lax`；前端不在 `localStorage` 中保存密码、会话凭据或聊天记录。
- 密码变更与重置会先撤销 Redis 全设备会话再提交 MySQL 事务，详细流程见 [认证架构设计](auth-architecture.md)。

---

## `email`（验证码与 SMTP）

`email.smtp.host` 留空时自动关闭邮件功能，用户名注册与登录不受影响。

| 字段 | 示例值 | 约束与说明 |
| --- | --- | --- |
| `key_namespace` | `"example:auth:email"` | 验证码 Redis 键前缀 |
| `code_timeout_seconds` | `600` | `>= 1`（秒）；6 位数字验证码有效期 |
| `resend_interval_seconds` | `60` | `>= 1`（秒）；验证码重发冷却时间 |
| `max_code_attempts` | `5` | `1`–`20`；单个验证码最大输错次数 |
| `smtp.host` | `""` | SMTP 服务器主机名；留空关闭邮件能力 |
| `smtp.port` | `465` | `1`–`65535`（通常 TLS 用 `465`，STARTTLS 用 `587`） |
| `smtp.security` | `"tls"` | `"tls"` 或 `"starttls"` |
| `smtp.username` | `""` | SMTP 登录账号 |
| `smtp.password` | `""` | SMTP 密码或授权码 |
| `smtp.from_address` | `""` | 发件人邮箱地址 |
| `smtp.from_name` | `""` | 发件人展示名称 |
| `smtp.ca_file` | `""` | 自定义 CA 证书路径；留空使用系统证书，始终开启 TLS 证书验证 |
| `smtp.timeout_ms` | `10000` | `1`–`60000`（毫秒）；SMTP 投递超时 |

---

## `library`（资料库）

可省略整个对象或仅覆盖部分字段。文件与文本正文存放在磁盘，MySQL 保存条目元数据和存储键。

| 字段 | 默认值 | 约束与说明 |
| --- | --- | --- |
| `storage_dir` | `"data/library"` | 非空路径。相对路径从服务工作目录解析，运行账号需有读写权限。 |
| `account_quota_mib` | `256` | 正整数。单账号所有条目的容量上限，单位为 MiB。 |
| `site_quota_mib` | `2048` | 正整数。全站所有账号合计的容量上限，单位为 MiB。 |
| `retention_seconds` | `600` | 非负整数。新条目从保存时开始计时，到期后停止访问并由后台清理。设为 `0` 时条目保留到手动删除。 |
| `share_ttl_seconds` | `600` | 正整数。分享链接的最长有效时间，单位为秒。条目先到期时，链接同时失效。 |
| `share_base_url` | `""` | 可填 HTTP(S) 源，例如 `https://chat.example.com:8443`。留空时沿用非本机页面的来源，从本机访问时可选服务提供的局域网地址。 |

文件每个最多 8 MiB，UTF-8 文本每条最多 1 MiB，每个账号最多 1000 条。条目的清理时间在保存时确定。磁盘目录的持久化、备份、旧数据迁移和局域网分享设置见[部署指南](deployment.md#14-资料库存储与分享)。

---

## `notifications`（线上分级通知与周期汇总）

完全可选配置段。省略 `notifications` 或将三个级别的 `webhook_url` 均留空时，通知功能完全关闭，不启动后台线程也不发起任何 Webhook 请求。

三个级别（`critical`、`warning`、`summary`）各自独立配置飞书自定义机器人 Webhook 与可选签名校验密钥：可以指向不同群机器人、复用同一机器人地址，或仅开启其中一两个级别（例如仅开启 `summary` 时，实时事件静默跳过但照常计入周期汇总）。

| 字段 | 代码默认值 | 示例模板值 | 约束与说明 |
| --- | --- | --- | --- |
| `instance` | `""` | `""` | 实例标识（最长 128 个可打印字符）；留空时自动取 `<hostname>:<port>` |
| `timeout_ms` | `5000` | `5000` | `500`–`30000`（毫秒）；单次 Webhook 请求总超时，建连超时取 `min(timeout_ms, 3000)` |
| `queue_size` | `256` | `256` | `16`–`4096`；异步通知有界队列容量，队列满时静默丢弃并计入统计，绝不阻塞主业务链路 |
| `critical_cooldown_seconds` | `60` | `60` | `0`–`86400`（秒）；`critical` 级别同指纹冷却去重窗口，`0` 表示不冷却 |
| `warning_cooldown_seconds` | `300` | `300` | `0`–`86400`（秒）；`warning` 级别同指纹冷却去重窗口，`0` 表示不冷却 |
| `summary_interval_seconds` | `3600` | `3600` | `1`–`86400`（秒）；周期汇总卡片发送间隔 |
| `summary_send_when_empty` | `false` | `false` | 布尔值；窗口内 0 异常时默认静默，设为 `true` 则发送无异常巡检卡片 |
| `channels.<level>.type` | `"feishu"` | `"feishu"` | `<level>` 为 `critical`、`warning` 或 `summary`；当前支持 `"feishu"` |
| `channels.<level>.webhook_url` | `""` | `""` | 留空关闭该级别；非空时须为合法 `http://` 或 `https://` URL，禁止内嵌凭据、fragment 或控制字符。生产环境飞书机器人请使用 `https://`，`http://` 仅用于本地测试或内网转发 |
| `channels.<level>.secret` | `""` | `""` | 可选的飞书自定义机器人「签名校验」密钥；非空时自动按飞书规范附带 `timestamp` 与 HMAC-SHA256 Base64 `sign` |

**汇总与非阻塞说明：**
- `summary` 卡片按 `summary_interval_seconds` 定期输出 UTC 统计窗口、版本 Tag、实例标识、Critical / Warning 总数、实际推送数、冷却折叠数、队列满丢弃数、Webhook 投递失败数以及按次数降序排列的 Top 10 异常代码位置明细（超出上限归入溢出汇总）；卡片颜色按窗口结果自动选用红色（含 Critical）、橙色（仅 Warning 或存在队列丢弃）或绿色（0 异常巡检）。
- 通知投递在独立后台线程异步执行，队列满时丢弃并计数，绝不阻塞主业务请求；收到 `SIGTERM` / `SIGINT` 时立即中断在途 Webhook 传输并快速退出。

> [!TIP]
> 每条通知卡片均携带编译期注入的版本 Tag 与短 Commit（可通过 `./build/server --version` 查看）以及规范化的仓库相对路径 `file:line` 与函数名；通知载荷经过严格脱敏，不包含对话正文、用户凭据、邮箱、Cookie、Session、Turnstile Token、模型 API Key 或 Webhook 密钥。

---

## `models`（模型协议与上游参数）

`models` 为必填数组，允许配置 `1`–`128` 个模型，`(provider, model)` 组合必须唯一。

### 支持的协议类型

| `api` 值 | 实际请求路径（追加到 `base_url` 末尾） | 思考 / 推理字段支持 |
| --- | --- | --- |
| `openai-completions` | `/chat/completions` | 支持思考模式（如 DeepSeek reasoning），正文与思考分离 |
| `openai-responses` | `/responses` | 接收公开思考摘要 |
| `anthropic-messages` | `/messages` | 接收 `thinking` 文本，不展示签名或加密字段 |

思考内容单独持久化，界面可展开查看。发给模型的历史只包含对话正文和本轮引用的附件。

### 模型条目字段

```json
{
  "provider": "example-provider",
  "api": "openai-completions",
  "base_url": "https://api.example.invalid/v1",
  "api_key": "replace-with-your-model-api-key",
  "model": "example-model",
  "max_output_tokens": 4096,
  "temperature": null,
  "top_p": null,
  "timeout_ms": 60000,
  "connect_timeout_ms": 10000,
  "stream_idle_timeout_ms": 60000,
  "max_response_bytes": 4194304,
  "max_stream_bytes": 67108864,
  "max_sse_event_bytes": 262144
}
```

| 字段 | 必填 | 默认值 | 约束与说明 |
| --- | --- | --- | --- |
| `provider` | 是 | — | 服务商标识（不可含控制字符） |
| `model` | 是 | — | 上游模型名称 |
| `api` | 是 | — | `openai-completions` / `openai-responses` / `anthropic-messages` |
| `base_url` | 是 | — | HTTP/HTTPS 根地址（含 `/v1` 等前缀，不可包含凭据、query 或 fragment） |
| `api_key` | 是 | — | 上游认证密钥，仅保存在服务端 |
| `supports_image_input` | 否 | 自动 | DeepSeek 官方地址上的 `deepseek-flash` 和两个兼容 Flash 名称默认支持图片。其他端点应在确认模型与协议支持图像输入后设置为 `true`。 |
| `max_output_tokens` | 否 | `null`（Messages 默认 `4096`） | 正整数；`null` 或缺省时不发送（Anthropic Messages 协议必传，未设时自动用 `4096`） |
| `temperature` | 否 | `null` | `0`–`2`（`anthropic-messages` 为 `0`–`1`，且不可与 `top_p` 同时设置） |
| `top_p` | 否 | `null` | `0`–`1`；生成参数均由服务端托管，浏览器请求无法覆盖 |
| `timeout_ms` | 否 | `60000` | 正整数（毫秒），限制单次上游调用总时长 |
| `connect_timeout_ms` | 否 | `10000` | 正整数（毫秒），限制上游 DNS 和连接建立 |
| `stream_idle_timeout_ms` | 否 | 省略时关闭 | 正整数（毫秒），限制建连到首个响应体字节及相邻响应体字节之间的等待 |
| `max_response_bytes` | 否 | `4194304`（4 MiB） | 非 SSE 响应体的字节上限，最大 64 MiB |
| `max_stream_bytes` | 否 | `67108864`（64 MiB） | 原始 SSE 响应体的累计字节上限，含元数据和心跳，最大 256 MiB |
| `max_sse_event_bytes` | 否 | `262144`（256 KiB） | 单条上游 SSE 事件的缓冲上限，最大 512 KiB |

上游 SSE 心跳重置空闲计时，总时限继续计算。服务端发给浏览器的心跳用于维持下游连接。正文与思考解包后合计最多 4 MiB，超限前的合规增量可从历史查看。原先用 `max_response_bytes` 限制 SSE 的配置可改用 `max_stream_bytes`。

DeepSeek 长回复可在 `models` 数组中配置 10 分钟总时限和 60 秒流式空闲时限。

```json
{
  "provider": "deepseek",
  "api": "openai-completions",
  "base_url": "https://api.deepseek.com",
  "model": "deepseek-flash",
  "api_key": "replace-with-your-deepseek-api-key",
  "timeout_ms": 600000,
  "connect_timeout_ms": 10000,
  "stream_idle_timeout_ms": 60000
}
```

---

## 编译期选项与运行时边界

### CMake 编译期选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `NET_BACKEND` | `proactor` | `proactor`（Linux `io_uring`）或 `reactor`（Linux `epoll`），缓存在构建目录中 |
| `CHAT_BUILD_TAG` / `CHAT_BUILD_COMMIT` | 从 Git 获取版本描述和短提交号，无法获取时使用 `dev` / `unknown` | 注入二进制版本标识。Web 首页和对话侧栏显示标签，`--version` 显示标签和提交号。 |
| `CHAT_LOGGING`（`CMakeLists.txt`） | `OFF` | `OFF` 编译为 `LOGGING_RELEASE`（零日志开销，连接空闲超时 **60 秒**）；改为 `ON` 编译为 `LOGGING_DEBUG`（打印调试日志，连接空闲超时 **30 秒**） |

> [!IMPORTANT]
> 连接空闲超时以最近一次收/发活动计时；两套网络后端均在达到空闲上限后主动断开连接。

### HTTP 解析与网络资源上限

- **HTTP 协议**：仅接受 HTTP/1.1 普通请求（不支持协议升级与 chunked 请求体）；普通请求默认开启 Keep-Alive 长连接复用并按顺序串行处理流水线请求，请求携带 `Connection: close`、发生解析/帧错误或进入 SSE 流式输出时返回 `Connection: close` 后关闭连接；由 [llhttp 9.4.3](https://github.com/nodejs/llhttp/releases/tag/release/v9.4.3) 严格解析，拒绝非法请求头与重复 `Content-Length`。
- 请求行和请求头合计上限为 `16 KiB`，不含末尾 CRLF 分隔符，超限返回 `431`。普通请求体上限为 `256 KiB`。资料库上传上限为 `8 MiB`，其中纯文本上限为 `1 MiB`。聊天附件上传上限为 `5 MiB`。超出请求体上限返回 `413`。POST 缺少 `Content-Length` 返回 `411`，格式错误或提前断流返回 `400`。
- HTML 和未带版本参数的脚本及样式使用 `no-cache`。构建用内容哈希为脚本及样式添加 `?v=` 参数，服务对这些 URL 返回一年 `immutable` 缓存。KaTeX 字体缓存七天。
- **连接缓冲与背压**：每条 TCP 连接的输入/输出 Buffer 各限 `64 KiB`；每条流式 SSE 连接的跨线程待发送队列上限 `1 MiB`，下游接收过慢时主动取消上游生成。
- **EventLoop 与 Proactor 边界**：每个事件循环跨线程任务队列上限 `65535` 项；Proactor 每循环最多 `4096` 个普通在途操作（另保留取消请求槽位），严格遵循 [liburing 取消语义](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)（等待原操作 CQE 全部回收后才销毁连接）。
- **优雅退出**：收到 `Ctrl+C`（SIGINT）或 `SIGTERM` 后停止接入、取消运行中的上游模型调用、回收连接并安全退出。
