# 线上分级服务通知系统设计文档（飞书 Webhook + 周期汇总）

- **关联规格 / Issue**：`furina1365/chat#79`（原始需求 `#78`）
- **开发分支**：`feat/webhook-alerts`
- **状态**：已定稿（采用中性命名 `notifications` / `backend/notify/`，按 `#80` → `#81`∥`#82` → `#83` 实施）

---

## 1. 背景与目标（Intent & Why）

目前服务在线上遇到直接影响用户体验的异常（例如 MySQL / Redis 不可用、上游模型调用失败或超时、生成回复保存失败、线程池或模型队列满返回 `503 busy`、SMTP / Turnstile 不可用、全站 Token 额度耗尽、未捕获的 `500` 等）时，仅向客户端返回错误响应或向 `std::cerr` 打印零散日志。维护者既无法在故障发生时第一时间得知，也缺少周期性的异常复盘视角；排查时还要手动翻代码与核对线上部署的版本。

本设计在 C++17 后端内建一套轻量、异步、默认可关闭的线上分级告警系统，直接挂接现有用户可见异常路径，通过飞书自定义机器人 Webhook 投递实时告警与周期汇总，并在每条通知中标明**当前构建的版本 Tag**与**问题代码位置（相对仓库路径 `file:line` 与函数名）**。

---

## 2. 目标、非目标与反目标

### 目标（Goals）
- **聚焦用户体验受损事件**：仅在真实影响用户体验的服务端异常/依赖故障处触发，过滤普通 4xx（参数错误、密码错误、未登录、个人限流、个人额度耗尽、用户主动停止生成等）。
- **三级分类与独立飞书通道**：支持 `critical`、`warning`、`summary` 三个级别；各级别可独立配置不同的飞书机器人 Webhook（及可选加签 `secret`），也可配置为同一个机器人，任意级别留空即不发送；`alerts` 整段省略或全留空时功能完全关闭，不强制配置。
- **可定位的版本与代码位置**：每条告警和汇总都携带编译期注入的发布 Tag（及短 Commit）以及出错代码位置（相对仓库路径 `file:line` + 函数名），并尽量定位到原始出错点而非仅停留在最外层通用异常捕获处。
- **防刷屏与周期汇总**：实时告警具备按指纹冷却去重和折叠计数；定时汇总按周期汇报异常总数与 Top 故障分布。
- **渠道可扩展**：通道发送层保持抽象，v1 实现飞书自定义机器人，后续新增钉钉、企业微信或通用 Webhook 无需修改业务埋点。

### 非目标（Non-goals）
- 不做外部进程探活 / Watchdog / 宿主机 CPU 内存磁盘监控（进程崩溃或宿主机宕机属于外部监控职责，不在本需求范围内）。
- 不在 `/admin` 页面新增告警配置或告警历史管理 UI（配置统一沿用 `config.json`）。
- 不引入新的数据库表结构或外部第三方 C++ 依赖库（复用现有 `libcurl`、`nlohmann/json`、`OpenSSL::Crypto`）。
- 不做跨多实例的 Redis 集中聚合（见第 4 节方案对比）。

### 反目标（Anti-goals）
- **绝不阻塞主业务链路**：Webhook 超时、DNS 失败或飞书限流时，HTTP IO 线程、业务线程池、Turnstile 线程池和模型 Worker 均不得被拖慢或阻塞；进程退出时也不得因等待在途 Webhook 请求而卡死。
- **绝不泄露敏感数据**：任何告警或日志中严禁出现用户消息内容、模型回复内容、密码、邮箱地址、Cookie/Session Token、API Key、Turnstile 密钥或 Webhook URL/加签密钥。
- **绝不因告警自身异常导致二次故障**：告警队列满、序列化失败或网络错误只能静默丢弃/计入自监控计数并写脱敏诊断日志到 `std::cerr`，不能抛异常影响业务流程。

---

## 3. 约束条件（Constraints）

- **语言与依赖**：C++17，零新增第三方依赖，直接复用 `libcurl`（`backend/common/Curl.hpp`）、`nlohmann/json` 和 `OpenSSL::Crypto`（`HMAC` + `EVP_EncodeBlock`）。
- **双网络后端一致**：Reactor（`epoll`）与 Proactor（`io_uring`）构建均须通过编译和回归测试。
- **配置与发版校验**：`ServerConfig` 采用严格字段白名单（`CheckFields`）；`config.json.example` 与 `config.standalone.json.example` 必须保持字段一致，且同步更新 `scripts/release-bundle.py` 的模板白名单校验，确保 `python3 scripts/release-bundle.py check` 通过。
- **部署兼容性**：既有用户的 `config.json`（不含 `alerts` 字段）升级后必须无缝启动。

---

## 4. 方案对比与决策（Approaches）

在架构阶段对比了三种实现方案：

1. **方案 A（已选定）：服务端内建异步告警模块（进程内聚合 + 飞书卡片）**
   - 新增独立 `backend/alert/` 模块，由单后台线程 + 有界队列承担指纹冷却、周期汇总统计与 `libcurl` 飞书卡片投递。
   - **优点**：零额外进程和运维负担；与当前单进程轻量化部署一致；**即使 MySQL 或 Redis 自身宕机也能正常发出 Critical 告警**。
   - **取舍**：多实例水平扩展时，冷却窗口与定时汇总按实例维度独立统计（通过告警中的 `instance` 字段区分）。
2. **方案 B：基于 Redis 跨实例共享聚合与总结**
   - **取舍**：强依赖 Redis；一旦 Redis 自身不可用或超时，聚合与冷却链路失效，必须再写一套进程内降级逻辑，状态复杂度显著增加，在当前以单机/轻量部署为主的场景下收益不足。
3. **方案 C：后端输出结构化日志 + 独立 Sidecar 守护进程发飞书**
   - **取舍**：需维护第二套进程与 Docker Compose / systemd / 发布包编排，违背“直接在现有异常路径轻量接入、不配置则无感关闭”的诉求。

**用户选择方案 A**，理由是贴合当前架构、零额外运维成本且能在数据库/缓存故障时可靠告警。

---

## 5. 详细设计

### 5.1 版本 Tag 与构建信息注入

新增轻量头文件 `backend/common/BuildInfo.hpp`，暴露编译期常量：
- `build::Tag()`：发布 Tag（例如 `v0.1.3`）
- `build::Commit()`：短 Commit SHA（例如 `a1b2c3d4`，可为空或 `"unknown"`）

**注入机制（我们的设计决策）：**
1. **`CMakeLists.txt`**：
   - 新增可选缓存变量 `CHAT_BUILD_TAG` 和 `CHAT_BUILD_COMMIT`（默认为空）。
   - 若构建时未显式传入，CMake 在配置阶段尝试执行 `git describe --tags --always --dirty` 获取 `CHAT_BUILD_TAG`、执行 `git rev-parse --short=8 HEAD` 获取 `CHAT_BUILD_COMMIT`；若无 `.git` 目录或 git 不可用，则分别回退为 `"dev"` 和 `"unknown"`。
   - 通过 `target_compile_definitions(server PRIVATE CHAT_BUILD_TAG="..." CHAT_BUILD_COMMIT="..." CHAT_SOURCE_ROOT="...")` 注入（`CHAT_SOURCE_ROOT` 用于在运行期/编译期把 `__FILE__` 规范化为相对仓库路径）。
2. **`Dockerfile` 与 `.github/workflows/release.yml`**：
   - `Dockerfile` 在 `build` 阶段新增 `ARG CHAT_BUILD_TAG=dev` 与 `ARG CHAT_BUILD_COMMIT=unknown`，透传给 `cmake -DCHAT_BUILD_TAG="${CHAT_BUILD_TAG}" -DCHAT_BUILD_COMMIT="${CHAT_BUILD_COMMIT}"`。
   - `.github/workflows/release.yml` 在构建镜像的 `build-args` 中传入 `CHAT_BUILD_TAG=${GITHUB_REF_NAME}`（即 `vX.Y.Z`）和 `CHAT_BUILD_COMMIT=${GITHUB_SHA}`（CMake 中截断至前 8 位）。
3. **CLI 探查辅助（我们的设计决策）**：
   - 在 `backend/main.cc` 中新增 `./build/server --version`（与既有 `--network-backend` 平行），输出 `tag (commit)` 后退出 0，便于部署验证与自动化测试确认二进制内嵌的 Tag。

---

### 5.2 问题代码定位（SourceLocation 与原始出错点传播）

定义零开销源码位置结构（`backend/alert/Types.hpp`）：

```cpp
namespace alert
{
struct SourceLocation
{
  const char *file = "";
  int line = 0;
  const char *function = "";

  bool Empty() const noexcept { return !file || file[0] == '\0' || line <= 0; }
};
}
#define CHAT_ALERT_LOC ::alert::SourceLocation{__FILE__, __LINE__, __func__}
```

- **路径规范化**：格式化展示时去掉 `CHAT_SOURCE_ROOT` 前缀（兼容 `/src/` 等容器构建路径；若不匹配则截取 `backend/` 及之后部分，最差回退为文件名），最终统一显示为如 `backend/db/src/MySql.cc:269 (Commit)`。
- **原始出错点与根因类别传播（关键设计）**：
  - 现有 `db::Error`、`auth::Error`、`history::Error`、`ai::Error` 均通过结构体返回或抛出。为避免所有错误最终都报在 `HttpSupport.hpp` 统一转换处，或把底层 Redis 故障误归类为上层依赖错误，在这四个 `Error` 结构体尾部新增带默认值的可选字段：
    - `alert::SourceLocation location{};`（原始出错代码位置）
    - `alert::ErrorOrigin origin = alert::ErrorOrigin::None;`（可选根因类别，例如 `MySql`、`Redis`、`Turnstile`、`Smtp`、`Internal`；完全兼容既有聚合初始化）。
  - 在 `MySql.cc`、`Redis.cc`、`ModelClient.cc`、`Turnstile.cc`、`Mailer.cc`、`History.cc`、`Auth.cc` 等**实际出错/构造故障 Error 的位置**填充 `CHAT_ALERT_LOC` 与对应 `origin`；错误向上层转换（例如 `db::Error` -> `auth::Error` / `history::Error`，包括 `Turnstile.cc` 内部捕获 Redis `db::Error` 后抛出 `TurnstileUnavailable` / `ChatCredentialUnavailable` 的路径）时保留原始 `location` 与 `origin`。
  - 当路由层（`HttpSupport.hpp`、`ChatRoutes.cc`、`AuthRoutes.cc`、`Api.cc`）上报告警时，优先依据 `origin` 判定真实根因级别与事件码（例如来自 Redis 的故障按 Critical `redis_unavailable` 上报，真正来自 Cloudflare Siteverify 的故障按 Warning `turnstile_unavailable` 上报），并优先使用错误对象自带的原始 `location`，仅在未填充时回退到上报点自身的 `CHAT_ALERT_LOC`。

---

### 5.3 配置结构（`config.json`）

在 `config.json` 顶层新增完全可选的 `"alerts"` 配置段（`ServerConfig.cc` 顶层白名单加入 `"alerts"`）：

```json
"alerts": {
  "instance": "",
  "timeout_ms": 5000,
  "queue_size": 256,
  "critical_cooldown_seconds": 60,
  "warning_cooldown_seconds": 300,
  "summary_interval_seconds": 3600,
  "summary_send_when_empty": false,
  "channels": {
    "critical": {
      "type": "feishu",
      "webhook_url": "",
      "secret": ""
    },
    "warning": {
      "type": "feishu",
      "webhook_url": "",
      "secret": ""
    },
    "summary": {
      "type": "feishu",
      "webhook_url": "",
      "secret": ""
    }
  }
}
```

**字段语义与校验规则：**
- **可选与默认关闭**：
  - 省略 `alerts`、`alerts.channels` 或任意级别对象，均视为未配置。
  - 任意级别 `webhook_url` 为空字符串 `""` 时，仅禁用该级别发送；三个级别可填不同机器人 URL，也可填同一个 URL。
  - 若三个级别的 `webhook_url` 均为空，则整个告警服务处于**非激活态**（不创建后台线程，业务上报直接 O(1) 返回）。
  - 若**仅配置了 `summary`**（`critical` 与 `warning` 留空），后台服务仍激活：实时事件跳过立即推送，但照常计入周期汇总并按周期发送到 `summary` 通道。
- **字段校验**：
  - `instance`：字符串（允许为空；运行时为空则自动取 `<hostname>:<port>`，hostname 获取失败回退 `server.host`）。
  - `timeout_ms`：整数，`500`..`30000`，默认 `5000`（单次 Webhook HTTP 请求总超时，连接超时取 `min(timeout_ms, 3000)`）。
  - `queue_size`：整数，`16`..`4096`，默认 `256`。
  - `critical_cooldown_seconds`：整数，`0`..`86400`，默认 `60`（`0` 表示不冷却）。
  - `warning_cooldown_seconds`：整数，`0`..`86400`，默认 `300`（`0` 表示不冷却）。
  - `summary_interval_seconds`：整数，`1`..`86400`，默认 `3600`（允许下限 1 秒方便自动化回归测试）。
  - `summary_send_when_empty`：布尔值，默认 `false`（周期内 0 异常时默认静默；设为 `true` 则发送“周期内无异常”巡检卡片）。
  - `channels.<level>.type`：字符串，默认 `"feishu"`；v1 仅接受 `"feishu"`，未知值启动报错（为后续扩展保留字段）。
  - `channels.<level>.webhook_url`：允许为空；非空时使用 `curl_url()` 校验为合法 `http://` 或 `https://` URL，禁止包含内嵌用户名/密码或控制字符（与 `models[].base_url` 一致；文档明确提示线上飞书机器人使用 `https://`，`http://` 仅用于本地测试或内网转发）。
  - `channels.<level>.secret`：允许为空；非空时启用飞书自定义机器人签名校验（若 `webhook_url` 为空而 `secret` 非空，也允许存在但不会发送）。
- **同步模板文件**：`config.json.example`、`config.standalone.json.example`（全留空默认关闭）、`scripts/release-bundle.py` 的 `_check_config_sanitization` 白名单、`docs/configuration.md`。

---

### 5.4 告警分级与事件覆盖清单

仅在**影响用户体验**的异常路径触发告警：

#### Critical（紧急，默认冷却 60 秒）
| 事件码 (`event_code`) | 所属模块 | 触发条件 | 典型原始位置 |
|---|---|---|---|
| `startup_failed` | `core` | 配置加载成功后启动阶段失败（MySQL/Redis 不可达、schema/migration 校验失败等） | `backend/main.cc` / `backend/core/Chat.cc` |
| `mysql_unavailable` | `db` | MySQL 建连/查询/提交失败（`Unavailable`、`PoolExhausted`、`Timeout`、`OutcomeUnknown`、`Query`、`Internal`）导致请求失败 | `backend/db/src/MySql.cc` |
| `redis_unavailable` | `db` | Redis 建连/命令失败（`Unavailable`、`PoolExhausted`、`Timeout`、`OutcomeUnknown`、`Internal`）导致请求或额度不可用 | `backend/db/src/Redis.cc` |
| `reply_save_failed` | `chat` | 生成过程中间保存、最终保存或中断落库失败 | `backend/core/src/ChatRoutes.cc` |
| `generation_lease_lost` | `chat` | 生成租约意外丢失导致回复无法正常完成 | `backend/core/src/ChatRoutes.cc` |
| `site_token_quota_exceeded` | `quota` | 全站 Token 额度耗尽，所有用户均无法继续对话 | `backend/core/src/ChatRoutes.cc` |
| `unhandled_internal_error` | `http` | `Safely()` 捕获未预期异常返回 `500`，或 `AuthError` / `HistoryError` 返回 `Internal` | `backend/core/src/HttpSupport.hpp` 等 |

#### Warning（警告，默认冷却 300 秒）
| 事件码 (`event_code`) | 所属模块 | 触发条件 | 典型原始位置 |
|---|---|---|---|
| `upstream_model_failed` | `ai` | 上游模型返回非取消类错误（`Upstream`、`Transport`、`Authentication`、`RateLimited`、`InvalidResponse`、`ResourceLimit`、`Internal` 等，不含用户 `Cancelled`、不含 `ContextLengthExceeded` 与可自动回退的 `UnsupportedReasoningPrefix`） | `backend/ai/src/ModelClient.cc` |
| `upstream_model_timeout` | `ai` | 上游模型总超时、建连超时或流式空闲超时（`Timeout`、`ConnectTimeout`、`StreamIdleTimeout`） | `backend/ai/src/ModelClient.cc` |
| `worker_queue_full` | `http` | 业务线程池、Turnstile 线程池或模型任务队列满拒绝请求（返回 `503 busy`） | `backend/core/src/Api.cc` / `ChatRoutes.cc` |
| `turnstile_unavailable` | `auth` | Cloudflare Turnstile 校验接口网络失败、超时或返回异常（仅当根因为 Turnstile 自身而非 Redis 故障时；`Turnstile.cc` 内部捕获的 Redis `db::Error` 按 `origin=Redis` 归为 Critical `redis_unavailable`） | `backend/auth/src/Turnstile.cc` |
| `email_delivery_failed` | `auth` | **已配置 `email.smtp.host` 时** SMTP 邮件发送失败（注册验证邮件、找回密码邮件、绑定邮箱验证码、改密通知失败）；若 `email.smtp.host` 刻意留空（未启用 SMTP）则不触发告警（我们的设计决策，避免未配置 SMTP 的部署被公网接口误报刷屏） | `backend/auth/src/Mailer.cc` / `Auth.cc` |
| `quota_settlement_pending` | `quota` | 运行期 Token 账本结算失败/挂起（`Ledger.cc` 实时触发；进程优雅退出时 `Ledger::~Ledger()` 仅保留既有 `std::cerr` 日志，不在退出路径发阻塞 Webhook，确保 `SIGTERM` 不被慢 Webhook 拖慢——我们的设计决策） | `backend/quota/Ledger.cc` |

#### 明确不告警的正常业务情况（排除清单）
- 所有正常客户端 4xx：`400 invalid_request`、`401 unauthenticated/invalid_credentials`、`403 forbidden/turnstile_failed/registration_closed/csrf_rejected/origin_rejected`、`404 not_found`、`409 conflict/session_changed`、`429 rate_limited`、`429 personal_token_quota_exceeded`。
- 模型对话中：`ai::ErrorCode::Cancelled`（用户主动停止或断开）、`ai::ErrorCode::ContextLengthExceeded`（长对话超出上下文窗口，属用户输入限制）、`ai::ErrorCode::UnsupportedReasoningPrefix`（服务端会自动回退处理）。
- 注：如果某一次 DB 故障在 `db` 层产生并在 `AuthError`/`HistoryError`/`ChatRoutes` 被统一映射为 HTTP 503/504，**只在请求/业务边界上报一次**（携带 `db::Error` 记录的原始 `location`），避免同一请求在底层和顶层重复报两次！

---

### 5.5 飞书 Webhook 协议、签名与卡片格式

#### 传输与安全
- 独立 `FeishuChannel` 实现 `alert::Channel` 接口：
  ```cpp
  class Channel {
  public:
    virtual ~Channel() = default;
    virtual bool SendAlert(const AlertEnvelope &alert, const std::atomic<bool> &cancel) = 0;
    virtual bool SendSummary(const SummaryEnvelope &summary, const std::atomic<bool> &cancel) = 0;
  };
  ```
- 使用 `libcurl` 向 `webhook_url` 发送 `POST`，`Content-Type: application/json; charset=utf-8`；显式设置 `CURLOPT_NOSIGNAL = 1L`、`CURLOPT_FOLLOWLOCATION = 0L`、`CURLOPT_TIMEOUT_MS`、`CURLOPT_CONNECTTIMEOUT_MS`，并通过 `CURLOPT_XFERINFOFUNCTION` 检查 `cancel` 标志以支持优雅退出时立即中断在途请求。
- **飞书自定义机器人加签（当 `secret` 非空）**：
  - `timestamp`：当前 Unix 秒级时间戳字符串（如 `"1733151000"`）。
  - 按飞书官方文档规范：以 `timestamp + "\n" + secret` 作为 HMAC-SHA256 的 **Key**，对**空消息体**计算 HMAC-SHA256，再做标准 Base64 编码得到 `sign`。
  - 请求 JSON 顶层附带 `"timestamp": timestamp` 与 `"sign": sign`。
- **响应判断**：HTTP 状态码 2xx 且响应 JSON 中 `code == 0`（或兼容字段 `StatusCode == 0`）视为成功；否则向 `std::cerr` 打印脱敏错误（仅含通道级别、HTTP 状态码/curl 错误码、飞书错误码，绝不打印 URL 或 secret）。

#### 飞书交互卡片（`msg_type: "interactive"`）
1. **实时告警卡片**：
   - 标题栏颜色：`critical` 用 `red`，`warning` 用 `orange`。
   - 标题格式：`[CRITICAL] mysql_unavailable` / `[WARNING] upstream_model_timeout`。
   - 正文 Markdown（飞书 `lark_md`）包含结构化字段：
     - **版本 Tag**：`v0.1.3`（附短 Commit，如 `v0.1.3 (a1b2c3d4)`）
     - **实例**：`<instance>`
     - **时间 (UTC)**：`2026-12-02T14:30:05Z`
     - **代码位置**：`` `backend/db/src/MySql.cc:269` (`Commit`) ``
     - **模块 / 事件**：`db / mysql_unavailable`
     - **详情摘要**：脱敏错误说明 + 可选脱敏元信息（如 `route=POST /api/chat`、`model=provider/model`、`http_status=503`、`upstream_status=502`、`sql_state=08S01`）
     - **折叠计数**（若有）：`距上次通知期间已折叠 N 次同类告警`
2. **周期汇总卡片（`summary`）**：
   - 标题栏颜色：有 `critical` 用 `red`，仅有 `warning` 用 `orange`，0 异常巡检用 `green`。
   - 标题格式：`[SUMMARY] 线上异常周期汇总`
   - 正文包含：
     - **统计窗口 (UTC)**：`<window_start> ~ <window_end>`
     - **版本 Tag / 实例**：`v0.1.3 (a1b2c3d4)` / `<instance>`
     - **总览**：Critical `X` 次、Warning `Y` 次（实际推送 `A` 条、冷却折叠 `B` 次、队列满丢弃 `C` 次、Webhook 投递失败 `D` 次）
     - **Top 异常明细（最多前 10 项）**：按发生次数降序，每项列出 `[级别] event_code ×次数 | 代码位置 file:line (func) | 附加维度（如 provider/model 或 route）`；若超过 10 项注明其余项汇总数。

---

### 5.6 异步引擎、去重冷却与生命周期

新增 `backend/alert/Alert.hpp`（对外门面）与 `backend/alert/src/`（内部实现）：

1. **注入与调用方式**：
   - 在 `RunChatServer(const ServerConfig &config)` 中构造 `alert::Service alerts(config.alerts)`，并通过引用/指针传给路由与依赖组件（或注册为轻量进程级 `alert::Service` 依赖注入到 `HttpSupport`、`ChatRoutes`、`AuthRoutes`、`AdminRoutes`、`Quota`、`Auth`）。
   - 启动阶段异常（`RunChatServer` 抛出到 `main.cc` 时）：若 `LoadServerConfig()` 已成功且配置了 `critical` 通道，在退出前执行一次同步单次投递 `alert::SendStartupFailure(config.alerts, ...)`（受 `timeout_ms` 上限约束），确保启动期数据库/配置依赖故障也能告警。
2. **后台线程与有界队列**：
   - 仅当至少有一个级别配置了非空 `webhook_url` 时启动 1 个后台工作线程。
   - 请求/Worker 线程调用 `alerts.Report(Event)`：
     - 若服务未激活，立即返回（单次原子/bool 检查）。
     - 加短锁压入有界 `std::deque<Event>`（容量 `queue_size`）；队列满时丢弃新事件并递增 `dropped_count_`（不阻塞调用线程），通过 `cv_.notify_one()` 唤醒后台线程。
   - 后台线程循环等待「队列非空 / 到达下次 Summary 触发时间 / 收到停止信号」：
     - 取出事件，先更新周期汇总聚合表（无论该级别的实时通道是否配置）。
     - 计算指纹：`fingerprint = (severity, event_code, normalized_file, line, extra_key)`（例如模型异常以 `provider + "/" + model` 为 `extra_key`，HTTP 过载/500 以 `method + " " + path` 为 `extra_key`）。
     - 若该级别实时通道已配置：
       - 若指纹不存在或 `now >= entry.next_allowed_at`：拼装包含 `entry.suppressed` 的告警卡片，解锁后通过 `Channel::SendAlert` 发送；更新 `next_allowed_at = now + cooldown`，清零 `suppressed`。
       - 否则：`++entry.suppressed`（不发送）。
     - 到达 `next_summary_at` 时：若配置了 `summary` 通道，且（窗口内异常总数 > 0 或 `summary_send_when_empty == true`），拷贝并重置当前窗口统计，解锁后发送 Summary 卡片；更新 `next_summary_at`。
3. **内存有界保证（我们的设计决策）**：
   - 冷却表与汇总表各自设置条目上限（如 1024 条）：冷却表定期清理已过期且 `suppressed == 0` 的条目；汇总表超过上限时归并到 `other_events` 溢出桶，避免异常路径造成内存无限增长。
4. **优雅退出**：
   - 在 `RunChatServer` 中，位于 `workers.Stop(); turnstile.Stop(); business.Stop();` 之后调用 `alerts.Stop()`：置 `stopping_ = true` 与 `cancel_ = true`，唤醒线程，中断在途 `libcurl` 请求并 `join` 线程。

---

### 5.7 隐私与脱敏规则

`alert::Event` 字段采用严格白名单，业务埋点禁止把用户输入、模型回复、认证凭据拼入 `summary` 或元信息：
- 允许字段：`severity`、`event_code`、`component`、`location`（`file`、`line`、`function`）、`summary`（固定脱敏描述或受控系统错误类别）、`http_method`、`http_path`（仅路径不含 query string）、`http_status`、`provider`、`model`、`upstream_status`、`db_code`、`sql_state`。
- 禁止字段：请求体、对话内容、邮箱地址、用户名/密码、Cookie、Session ID/Token、Turnstile Token、API Key、Webhook URL/Secret。

---

### 5.8 验证与回归测试设计

新增自动化回归脚本 `scripts/test-webhook-alerts.py`（复用现有隔离 MySQL/Redis + Mock 模型 + 新增本地 Mock 飞书 Webhook HTTP 服务），覆盖：
1. **默认关闭行为**：不配 `alerts` 或三个通道全空时正常启动且 Mock 飞书零请求。
2. **分级独立/复用/部分配置**：
   - 三个级别指向三个不同路径（`/hook/critical`、`/hook/warning`、`/hook/summary`），验证路由隔离。
   - 三个级别指向同一路径，验证复用正常。
   - 仅配置 `summary`、不配实时通道时，实时不发但周期汇总包含发生过的异常。
3. **飞书签名与卡片字段校验**：
   - 校验 `timestamp` + `sign` 的 HMAC-SHA256 Base64 签名完全符合飞书规范。
   - 校验卡片 JSON 中包含构建 Tag（与 `--version` 一致）、级别、相对仓库路径 `backend/...:line` 及函数名，且不含测试账号密码/邮箱/聊天正文/API Key。
4. **触发与过滤准确性**：
   - 触发：`503 busy`（小队列并发压测）、上游模型 502 与超时、全站额度耗尽、SMTP 失败或 Turnstile 不可用、数据库异常（或通过隔离故障模拟）。
   - 不触发：400 参数错、401 密码错、用户主动取消流式生成、个人额度耗尽。
5. **冷却去重与周期汇总**：
   - 短时间连续触发同类错误，只收到 1 条实时告警；冷却过后再触发或定时汇总中准确显示折叠次数与总次数。
   - 验证 `summary_send_when_empty: false` 静默与 `true` 发送巡检卡片。
6. **非阻塞与优雅退出**：
   - Mock Webhook 刻意延迟或挂起时，正常聊天与接口响应时间不受影响，且 `SIGTERM` 退出能快速结束不卡死。
7. **构建与发版检查**：
   - Reactor 与 Proactor 双后端编译与上述回归全绿；`python3 scripts/release-bundle.py check` 通过。

---

## 6. 交由实现者决定的事项（What's Left to the Builder）

以下细节留给实现阶段结合代码结构自行定夺：
- `backend/alert/` 内部文件拆分方式（例如 `Types.hpp`、`Config.hpp`、`Alert.hpp`、`src/Service.cc`、`src/FeishuChannel.cc`、`src/Format.cc` 等）及具体类名细节。
- 飞书卡片 JSON 的具体元素排版（只要包含 5.5 节列出的全部核心字段、级别颜色区分清晰且在飞书移动端/桌面端易读）。
- `alert::Service` 是通过构造参数显式传入各模块还是部分辅以轻量回调接口（需避免引入循环依赖，保持测试友好）。
- 各模块内部每个具体错误构造点补充 `CHAT_ALERT_LOC` 的精准行位和脱敏描述文案。
- 单元测试与 Python 集成测试的组织拆分方式。
