# 自动化回归迁移与覆盖

本表对应议题 #101。运行新入口时用 `ctest --test-dir <构建目录> -R '^<用例名>$' --output-on-failure`。两个后端分别使用各自的构建目录。

## 旧入口

旧 Python 和浏览器入口位于 `scripts/`。同一行列出的入口原先共用启动脚本。

| 旧入口 | CTest |
| --- | --- |
| `test-sse-http-framing.py` | `integration.http.sse_framing` |
| `test-server-safe-defaults.py` | `integration.http.safe_defaults` |
| `test-sse-idle-timeout.py` | `integration.net.sse_idle` |
| `test-http-keepalive.py` | `integration.http.keepalive`；空闲关闭由 `integration.http.keepalive_idle` 验证 |
| `test-client-disconnect-cancel.py` | `integration.net.disconnect` |
| `test-generation-lease.py` | `integration.history.generation_lease` |
| `test-first-stream-output.py` | `integration.chat.first_output` |
| `test-continue-reply.py` | `integration.chat.continue_reply` |
| `test-stream-size-limits.py`、`stream-size-limits-browser.cjs` | `integration.chat.stream_limits`、`browser.stream_limits` |
| `test-conversation-model-restore.py`、`conversation-model-restore-browser.cjs` | `integration.chat.model_restore`、`browser.model_restore` |
| `test-landing-page.py`、`landing-page-browser.cjs` | `browser.landing_page` |
| `test-conversation-rename.py`、`conversation-rename-browser.cjs` | `browser.conversation_rename` |
| `test-scroll-top-anchor.py`、`scroll-top-anchor-browser.cjs` | `browser.scroll_top_anchor` |
| `test-thinking-toggle.py`、`thinking-toggle-browser.cjs` | `browser.thinking_toggle` |
| `test-context-length-exceeded.py` | `integration.ai.context_limit` |
| `test-thinking-effort.py` | `integration.ai.thinking_effort` |
| `test-personal-token-quota.py` | `integration.quota.personal` |
| `test-site-token-quota.py` | `integration.quota.site` |
| `test-responses-token-quota.py` | `integration.quota.responses` |
| `test-messages-token-usage.py` | `integration.quota.messages` |
| `test-register-turnstile.py` | `integration.auth.registration` |
| `test-admin-turnstile.py`、`admin-turnstile-browser.cjs` | `integration.auth.admin_login`、`browser.admin_turnstile` |
| `test-user-login-turnstile.py`、`user-login-turnstile-browser.cjs` | `integration.auth.login`、`browser.user_turnstile` |
| `test-chat-credential.py` | `integration.auth.credential` |
| `test-chat-credential-browser.py`、`chat-credential-browser.cjs` | `browser.chat_credential` |
| `test-account-switch.py`、`account-switch-browser.cjs` | `integration.auth.account_switch`、`browser.account_switch` |
| `test-webhook-notifications.py` | `integration.notify.webhook` |
| `test-webhook-notifications-infra.py` | `integration.notify.infra` |
| `test-webhook-notifications-chat.py` | `integration.notify.chat`、`integration.notify.chat_save_failure` |
| `test-webhook-notifications-summary.py` | `integration.notify.summary` |
| `test-mysql-idle-timeout.py` | `integration.db.mysql_idle` |
| `test-regression-databases.py`、`regression_databases.py` | `database.isolation`；容器清理用 `python3 -m tests.support.databases cleanup` |
| `test-docker-release.py` | `release.docker` |

`scripts/test-postman.py` 是 API 契约门禁的独立入口，按[仓库 API 契约](api.md)和 [Postman 回归说明](../postman/README.md)执行。

## 测试计划编号

覆盖一行中的部分场景时，剩余验证在最后一列说明。

| 编号 | 自动化入口 | 补充验证或待覆盖 |
| --- | --- | --- |
| AUTH-01–04 | 新增 `integration.core.api` 验证注册与登录，`integration.auth.email` 验证邮箱登录 | |
| AUTH-05 | 新增 `integration.core.api` 验证 HTTP Cookie，`browser.account_switch` 验证刷新，`browser.proxy_origin` 验证 Nginx HTTPS 与 Secure Cookie | |
| AUTH-06–07 | `integration.auth.registration`、`integration.auth.login`、`browser.user_turnstile` 和新增 `integration.auth.login_window` | |
| AUTH-08–10 | 新增 `integration.core.api` 验证单台退出、列出设备、跨账号拒绝、当前和其他设备撤销 | |
| AUTH-11–12 | 新增 `integration.core.api` 验证全部退出、改密和旧会话失效，`integration.core.multi_instance` 验证两个实例共享退出结果 | |
| AUTH-13 | `browser.account_switch` 验证旧 Cookie 到期与续期，新增 `integration.auth.session_expiry` 验证空闲过期和设备列表 | |
| MAIL-01–02 | 新增 `integration.core.api` 验证会话级重新验证，`integration.auth.email` 验证投递、绑定及邮箱登录 | |
| MAIL-03–04 | 新增 `integration.core.api` 验证改密后必须再验证，`integration.auth.email` 验证期限与验证码限额 | |
| MAIL-05–07 | 新增 `integration.auth.email` 覆盖更换、占用冲突、解绑和找回 | |
| MAIL-08 | `integration.auth.registration`、`integration.notify.infra`、`integration.auth.email_tls`、`integration.auth.email_starttls` 和 `integration.auth.email_ipv6` | |
| CHAT-01–03 | 新增 `integration.core.api` 验证匿名、模型公开字段、CRUD 和所有权；新增 `integration.history.progress` 验证历史和分页 |  |
| CHAT-04–05 | `integration.chat.model_restore`、`integration.chat.first_output`、`integration.chat.continue_reply`、新增 `integration.protocol.*` | 各协议真实供应商联调 |
| CHAT-06–08 | `integration.auth.credential`、`integration.chat.continue_reply`、`integration.net.disconnect`；新增 `integration.history.progress` | `integration.chat.model_restore` 验证跨流式与非流式模式重放及上游调用次数 |
| CHAT-09–10 | `integration.chat.first_output`、`integration.chat.continue_reply`、`browser.model_restore`；新增 `integration.history.progress` | `integration.chat.model_restore` 验证无效消息角色与跨会话消息 |
| CHAT-11–13 | `integration.net.disconnect`、`integration.chat.continue_reply`、`integration.history.generation_lease`。续写完成后两个实例读取同一轮的消息、正文和终态 | |
| CHAT-14 | 新增 `integration.history.progress` 验证分页和排序。`integration.chat.model_restore` 验证消息 HTTP 接口的默认页和 `before` 游标，`browser.conversation_rename` 验证加载重叠的下一页时按 ID 去重 | |
| CHAT-15–17 | 新增 `integration.core.api` 验证标题、会话 ID、分页、聊天输入及动作互斥，`integration.chat.continue_reply` 验证续写版本，`integration.chat.model_restore` 验证 80000 字节的 UTF-8 正文可以生成，80001 字节被拒绝 | |
| CHAT-18 | 新增 `integration.chat.model_restore` 验证 240 KiB 用户正文、4 MiB 助手正文和 200 条分支边界，`integration.ai.context_limit` 验证上游上下文错误 | |
| CHAT-19 | 新增 `integration.history.progress` 直接调 History 验证 2、1、3、终态、租约过期及新任务接管 | |
| AI-01–02 | 新增 `unit.SseParserTest.*`，覆盖拆包、换行、UTF-8、BOM、多行与注释 | |
| AI-03–05 | 新增 `integration.protocol.*`；`integration.chat.first_output`、`integration.chat.stream_limits`、`integration.net.sse_idle` | |
| HTTP-01–04 | 新增 `unit.HttpParser.*`、`integration.http.transport`；`integration.http.sse_framing` | |
| HTTP-05 | `unit.HttpParser.LeavesTheNextRequestForParsingAfterReset` 与 `integration.http.keepalive` 验证流水线、两端缓冲背压、连接关闭条件及同连接复用。响应恰好填满 64 KiB 发送缓冲后，验证同连接上的下一条请求仍能应答。`integration.http.keepalive_idle` 验证空闲回收 | |
| SEC-01–03 | 新增 `integration.core.api` 验证请求保护、预检、JSON 字段和 no-store；`browser.proxy_origin` 使用已登录浏览器验证允许来源的带 Cookie 请求 | |
| SEC-04–05 | `integration.http.transport` 发送原样静态路径并验证配置与源码不可读，`integration.core.api`、`integration.auth.email`、`integration.chat.model_restore` 验证含引号和反斜线的字段边界，`integration.notify.*` 验证脱敏。`browser.chat_rendering` 检查 `localStorage` 中无聊天正文与会话凭据 | 匿名本地旧数据及部署产物里的敏感字段 |
| SEC-06 | 新增 `integration.core.api` 验证同源提示、显式允许来源与跨源拒绝 | `browser.proxy_origin` 验证真实 Nginx 上的 HTTP、HTTPS、Host 重写及跨源拒绝 |
| CFG-01、CFG-03 | 新增 `unit.ServerConfigTest.*`、`unit.ModelManagerTest.*`；`integration.auth.registration` | |
| CFG-02、CFG-04 | 新增 `integration.config.startup`，进程启动、绑定、MySQL、Redis、表结构和 io_uring | |
| UI-01、UI-03–05 | `browser.account_switch`、`browser.chat_credential`、`browser.model_restore` | 部分手工交互、其他标签页 |
| UI-02、UI-06–11 | `browser.chat_rendering` 验证 Enter、模拟输入法事件、流式与加载渲染、Markdown 净化、拒绝 `data:` 和 `file:` 图片、窄屏宽内容及断网后重试。`browser.account_switch` 覆盖邮箱验证页面和设备撤销，其他入口覆盖错误反馈、草稿和会话失效 | 操作系统输入法实测、窄屏全部控件的键盘导航 |
| FAIL-01–03 | `integration.notify.infra`、`integration.notify.chat`、`integration.notify.chat_save_failure`、`integration.net.disconnect`、`integration.auth.account_switch`、`integration.db.mysql_idle` | 更广泛的数据库故障与恢复操作 |
| FAIL-04–05 | `integration.net.sse_idle`、`integration.net.disconnect`、`integration.history.generation_lease`、`integration.notify.webhook` | `integration.history.generation_lease` 验证两个在途生成收到 SIGTERM 并在重启后保留已保存内容 |
| FAIL-06 | `integration.net.disconnect`、`integration.http.transport`。后一组用 4 轮每轮 48 个并发连接覆盖空连接断开、请求中重置和响应中重置，检查服务还能应答、文件描述符回收、线程数及热身后的 RSS | |
| 部署与性能 | `release.docker` 检查打包、Compose 和工作流合约 | Nginx、真实部署、外部依赖和性能记录 |

## 需要真实依赖的路径

| 模块 | 行为与自动化入口 |
| --- | --- |
| `http`、`net` | `integration.http.transport` 使用套接字验证请求分块、EOF、半关闭和连接回收。截断的注册请求返回 HTTP 400，补齐正文后可用同一用户名注册。 |
| `net` | `integration.net.ConnectionLifecycle.*` 使用真实 epoll 或 io_uring 和本地套接字验证对端半关闭后先发完输出再回收连接、对端停止读取后的发送失败，重复停止时取消和回收待处理操作，以及业务恢复后继续读取暂停期间到达的数据。延迟消费填满的输入缓冲，验证恢复后能收完剩余字节。Proactor 的环在数据操作配额耗尽时拒绝提交读或写，验证对端观察到连接关闭。`integration.net.TcpServerIntegration.*` 验证主循环接收连接并交给工作线程。`integration.net.EventLoopIntegration.*` 验证循环外任务延后执行、循环内嵌套任务立即执行、关停后拒绝新任务。`integration.net.LoopStartupDeathTest.*` 验证事件循环创建唤醒描述符失败后释放内核资源，也验证第二个工作线程准备失败后释放监听器和已准备的工作线程资源，恢复描述符容量后可以重新启动。`integration.net.UringCapacity.*` 在 Proactor 达到 IO 操作上限后验证还能取消请求并接收新操作。`integration.net.AcceptorDeathTest.*` 在子进程耗尽文件描述符，验证恢复描述符容量后接收此前等待的连接。 |
| `net` | `integration.net.UringFaultDeathTest.*` 在隔离子进程拒绝内核的 `io_uring_enter`，分别验证提交和等待错误。 |
| `http`、`net`、`core` | `integration.net.sse_idle` 验证内核发送队列、背压和停滞超时。`integration.net.disconnect` 通过 FIN、RST 和浏览器式流取消触发上游释放及工作队列恢复。首条请求仍在生成时收到后续半包和 FIN，验证先交付完整回复，再返回 HTTP 400 并关闭连接。 |
| `main`、`net` | `integration.config.startup` 检查命令行错误、地址绑定、端口占用、启动依赖及 io_uring 初始化。单独验证后台管理和续写迁移缺失时，进程提示执行对应 SQL。`integration.http.safe_defaults` 检查测试路由开关和进程报告的网络后端。 |
| `ai` | `integration.protocol.*` 使用回环上游验证 libcurl HTTP 状态、超时、传输回调和协议收尾。验证续写保留网关路径、截断的错误响应不关闭续写能力、流中断后保留已确认用量，以及取消或消费者异常后停止交付。流式响应分两块发送时，验证收到第一块后取消只保留第一块已确认的正文和用量。`integration.ai.context_limit` 和 `integration.ai.thinking_effort` 检查真实 HTTP 请求流转到上游及失败历史。 |
| `core` | `integration.chat.*` 用真实 HTTP、模拟上游与数据库验证首段、截断、停止、重放与续写结果。 |
| `auth`、`core` | `integration.core.api` 验证账户写入、改名后保留设备会话、密码变更、会话失效、设备撤销及同更新时间的对话列表分页。验证用户在鉴权后被删除时拒绝密码校验。旧会话标识与当前 Cookie 不一致时返回 HTTP 409。业务队列拒绝请求时，验证 HTTP 503 及告警中去掉查询参数的路径。流响应唤醒抛异常时，验证失败状态写入 MySQL，并产生脱敏告警。在额度读取时取消请求，验证模型任务没有入队、历史标记为中断且清理活动生成状态。`integration.core.multi_instance` 验证两进程使用同一 MySQL 和 Redis。 |
| `auth`、`core` | `integration.auth.admin_accounts` 验证管理会话隔离、用户搜索与分页、账号停用与恢复、改名及全设备退出。管理操作重新核验账号类型及管理会话有效性。 |
| `auth` | `integration.auth.login_window`、`integration.auth.session_expiry`、`integration.auth.account_switch` 验证 Redis 限流、续期、过期和原子会话切换。`integration.auth.registration` 验证注册达到上限后在调用 Siteverify 前拒绝，以及测试用 Siteverify 端口配置无效时退出并给出诊断。会话切换用例还验证首次写入生效但响应丢失时，Redis 脚本重放返回同一到期时间，以及重试无法确认首次结果时的显式恢复。 |
| `auth` | `integration.auth.registration`、`integration.auth.admin_login`、`integration.auth.login`、`integration.auth.credential` 连接模拟 Siteverify 和真实 Redis，验证单次核销、短期许可、扣次和账号绑定。凭证预检期间断开连接或入队授权前收到停止请求时，验证保留额度、回滚临时历史，并允许用同一请求标识重试。扣次已执行但 Redis 回包丢失时，服务重试同一次扣次，后续仍可用足原有次数，已完成请求可免费重放。 |
| `auth`、`notify` | `integration.auth.email`、`integration.auth.email_tls` 运行 SMTP 测试服务器，验证身份认证、发件人名称编码、投递、TLS 信任、绑定与验证码到期。`integration.auth.registration` 在 TLS SMTP 确认收信前提交账号停用或密码凭据变更，验证注册请求拒绝自动登录且不签发会话。 |
| `db` | `integration.history.progress` 下的 `StorageIntegration` 验证实际 SQL 绑定、SQL 模式限制、事务回滚和结果大小。主动关闭测试连接验证开始事务、提交及回滚时的断连处理和连接池恢复。另验证客户端参数绑定失败后在原事务内继续写入和提交，以及行锁等待超时后复用原连接。Redis 用例验证二进制参数、启动超时、收到不支持的响应类型后恢复执行，移动连接时归还旧租约，以及连接池重连被拒绝后恢复执行。 |
| `db` | `StorageIntegration.MySqlReportsThreadInitializationFailuresBeforeAcquireAndBegin` 在实际 MySQL 连接池上验证借用和开始事务时的线程初始化失败，随后确认连接可继续使用。`StorageIntegration.MySqlDiscardsTheLeaseWhenCommitCannotInitializeTheClientThread` 验证提交返回结果未知、故障连接被淘汰、未提交写入被回滚以及新连接可正常提交。 |
| `db`、`auth`、`core` | `integration.db.mysql_idle` 在独立 MySQL 8.4 上验证服务端关闭空闲连接后的事务、查询和写入恢复、连接池主动淘汰，以及服务端杀掉连接后最多一次 HTTP 503。本机模式下，该用例和 `integration.notify.chat_save_failure` 都使用 APT 或系统安装的 `mysqld` 创建隔离实例。 |
| `history` | `integration.history.progress` 下的 `HistoryIntegration` 直接写入真实 MySQL，验证序列、版本、回放、租约时长校验、过期拒绝及撤销准入后的重试。包含重新生成撤销后保留原问题与原回复、未准入的续写撤销后复用请求标识、停在原问题时只允许重试、续写拒绝错误的父消息，以及拒绝切换到形成环的回复链。 |
| `history`、`core` | `integration.history.generation_lease` 验证长时间无输出、断开取消、跨进程接管与进程关停后保留已提交进度。 |
| `quota` | `integration.quota.ledger` 在 Redis 执行滚动窗口 Lua，验证两级额度去重、清理、恢复时间和写入失败重试。各协议额度用例验证从模拟模型用量到额度再到 API 拒绝。 |
| `core`、`history`、`notify` | `integration.notify.chat` 用隔离 MySQL 测试库的约束验证首段进度写入、生成途中写入、额度拒绝后的终态写入、续写状态恢复失败、排队取消后的终态写入失败，以及进度和终态同时写入失败。断言 SSE、通知、上游行为和最终历史。 |
| `auth`、`quota`、`notify` | `integration.notify.infra` 使用命令级 Redis ACL 验证续期与设备列表读取失败、撤销失败及部分生效、退出全部设备失败，以及已通过鉴权后的额度读取失败。SMTP 拒收密码重置确认邮件时，验证密码重置仍然生效、旧会话失效，以及通知脱敏。 |
| `notify` | `integration.delivery.*` 验证实际 HTTP 投递、响应体大小边界、远端提前断开、投递前和投递途中取消，以及无法编码的告警。`integration.notify.*` 检查生产进程内触发、依赖故障、投递超时、周期汇总及最终历史失败。 |
| 浏览器 | `browser.*` 验证真实 DOM、Cookie、Nginx 预检、网络中断、存储及响应渲染。 |

## 可独立运行的单测入口

| 模块 | 行为与 GoogleTest 套件 |
| --- | --- |
| 配置 | `ServerConfigTest` 校验服务器和依赖配置，`ModelManagerTest` 校验模型和协议配置。两组单测均验证 libcurl 解析 URL 后读取协议失败的诊断，通知配置还验证读取主机失败。 |
| 模型 | `SseParserTest` 校验解析缓冲和事件边界。`ChatCompletionsProtocol`、`MessagesProtocol`、`ResponsesProtocol` 直接验证 JSON 序列化、回复解析、结束状态和用量合并。`ModelClientTest` 验证上游调用前拒绝的输入，以及协议构造抛出异常时返回脱敏的内部错误。`ModelClientDeathTest` 通过 libcurl 分配回调验证请求句柄、认证头和传输句柄分配失败，并检查上游调用标记。`ModelHttpError` 验证上游状态码、上下文上限和不支持思考续写的分类。 |
| 鉴权 | `AuthInput`、`AuthPassword`、`AuthResults`、`AuthUser`、`AuthMailer` 验证鉴权配置、密码、标识、游标、验证码、存储字段及错误。`AuthRateLimit` 验证允许最后一次操作、超过上限后的重试提示、登录 TTL 未知和 Redis 返回非整数时的错误。`AuthPasswordDeathTest` 验证 OpenSSL 无法提供 scrypt 时密码派生会报错。`Siteverify` 验证挑战长度、来源、动作和上游响应分类。`ChatGrant` 验证 Redis 短期凭证和准入状态。`AuthSession` 验证普通会话参数、替换结果和原样重试。 |
| 公共组件 | `CryptoDeathTest` 验证 OpenSSL 无法计算摘要或生成随机字节时返回错误。`CurlRuntimeDeathTest` 验证 libcurl 初始化失败后可以重试。`BuildInfo` 验证正常、未知和空提交号的版本显示。 |
| HTTP | `HttpParser`、`HttpRouter`、`HttpResponse` 验证 HTTP 解析和分发、固定长度回复、SSE 分块、队列限额、心跳和取消。 |
| 路由与响应 | `ApiInput`、`ApiOutput`、`ApiSessionToken`、`ApiRequestPolicy`、`ApiErrors` 验证请求字段和头部、Cookie、跨源策略、业务状态映射、错误脱敏和通知分类。`ChatGenerationResult` 验证生成完成和失败、保存错误优先级、取消、终止事件，以及进度与终态均写入失败时通知采用的错误来源。`ChatRequest` 和 `ChatRequestModels` 验证动作、模型参数、上下文长度和续写资格。`ChatQuota` 验证额度优先级、恢复时间查询失败、Redis 不可用的安全响应和站点额度通知。`ChatReplay` 验证历史回复的 JSON 与 SSE 输出、UTF-8 分块、续写快照与发送队列已满。`ChatWorkers` 验证任务预留、授权失败归还名额、流式初始化、队列取消、关停以及线程创建失败后回收已启动的线程。 |
| 页面与启动诊断 | `FrontendTest` 验证页面与文件路由、内容类型和 404 区分。`AdminPayload` 验证搜索解码、账户状态和时间戳。`StartupFailure` 验证通知采用的启动摘要。 |
| 进度与续租 | `ChatProgress`、`ChatLeasePolicy`、`LeaseRenewer` 验证首次保存、时间与字节阈值、临时错误重试、租约失效取消、保存进度延后续租、提前剔除已断开的任务、清空任务后重新续租与线程退出。 |
| 历史 | `HistoryRequestId`、`HistoryMessage`、`HistoryValidation`、`HistoryStorage`、`HistoryAdmission`、`HistoryResults` 验证请求 ID、消息与分页边界、行映射、准入回调和错误转换。`GenerationStateTest` 和 `GenerationReplay` 验证租约边界、旧快照拒绝覆盖、终态幂等、续写资格、回滚条件和原快照恢复。 |
| 数据库 | `ConnectionPool` 使用内存连接验证借出、归还、超时、空闲淘汰、探测失败与创建失败。`DatabaseResult`、`DatabaseError`、`MySqlArguments`、`MySqlErrors`、`RedisResults`、`RedisPool` 验证 SQL 占位、客户端选项、嵌套回包及驱动错误。非法 MySQL 连接超时值在建立连接前报告不可用。 |
| 网络 | `Buffer`、`NetworkCodec`、`InetAddress`、`TimerQueue`、`LoopTasks`、`LoopThreads` 验证缓冲、地址、定时器、异步任务顺序、容量及线程退出。`SocketTest` 验证描述符所有权、阻塞与非阻塞回环连接、连接被拒绝及读写描述符标志失败。`SocketDeathTest` 在独立子进程验证描述符耗尽、端口复用选项不可用时继续监听，以及非阻塞设置、监听和连接失败时的处理。`TcpServerTest` 验证拒绝负数工作线程和端口冲突。`RuntimeDeathTest` 验证无法修改描述符上限时，进程仍忽略 SIGPIPE 并处理退出信号。 |
| 通知 | `NotificationTypesTest` 验证路径、URL、时间和级别。`NotificationTypesDeathTest` 验证读取主机名失败后的实例名回退。`NotificationServiceTest` 验证通道、冷却、队列限额、汇总分组、缺少模型或路由字段时的脱敏，以及慢投递后的汇总间隔。`FeishuPayload` 和 `FeishuPayloadDeathTest` 验证卡片内容、签名、响应码，以及 HMAC 或 Base64 失败时的处理。`NotificationDeliveryDeathTest` 验证日志流损坏时投递失败仍可正常返回。 |
| 额度 | `QuotaUsage` 验证 Redis 返回计数格式、额度和恢复时间。`QuotaLedger` 验证额度命令参数、并发结算失败、按原参数重试、重试期间拒绝读取与丢弃过期读取结果。 |

## 单测覆盖记录

两套 GCC 15.2 覆盖构建分别串行运行 CTest 的 `unit` 组，各 274 项。统计采用项目自有后端源码，分母含运行时路径，排除 llhttp、nlohmann 和 gcovr 识别的异常或不可达分支。Proactor 构建同时启用了 Siteverify 测试端点与 GCC 条件覆盖。

| 模块 | Reactor 行 | Reactor 分支 | Proactor 行 | Proactor 分支 |
| --- | ---: | ---: | ---: | ---: |
| ServerConfig | 274/274 (100.0%) | 530/542 (97.8%) | 274/274 (100.0%) | 530/542 (97.8%) |
| ai | 767/900 (85.2%) | 1387/1688 (82.2%) | 767/900 (85.2%) | 1387/1688 (82.2%) |
| auth | 255/814 (31.3%) | 472/1843 (25.6%) | 255/822 (31.0%) | 472/1858 (25.4%) |
| common | 59/60 (98.3%) | 54/61 (88.5%) | 59/60 (98.3%) | 54/61 (88.5%) |
| core | 858/1490 (57.6%) | 1139/3098 (36.8%) | 858/1490 (57.6%) | 1138/3098 (36.7%) |
| db | 190/393 (48.3%) | 229/477 (48.0%) | 190/393 (48.3%) | 229/477 (48.0%) |
| history | 106/497 (21.3%) | 237/1116 (21.2%) | 106/497 (21.3%) | 237/1116 (21.2%) |
| http | 244/415 (58.8%) | 213/444 (48.0%) | 244/415 (58.8%) | 213/444 (48.0%) |
| net | 491/857 (57.3%) | 321/584 (55.0%) | 491/825 (59.5%) | 321/636 (50.5%) |
| notify | 458/519 (88.2%) | 585/720 (81.2%) | 458/519 (88.2%) | 585/720 (81.2%) |
| quota | 107/112 (95.5%) | 136/158 (86.1%) | 107/112 (95.5%) | 136/158 (86.1%) |

[集成用例覆盖归属命令](testing.md#集成用例覆盖归属)逐项运行 Proactor 集成入口，为单测未命中的源码行列出命中的集成用例，并汇总两类测试均未命中的行。

在 `42e4761` 逐例运行 93 个 Proactor 集成入口，2454 条单测未命中行关联到集成入口。余下 44 条源码行记录中，28 条有行为断言，15 条有源码前置约束，1 条在替代编译配置单独验证。

同一快照使用 GCC 15.2 的条件覆盖记录 Proactor 每个集成入口的源码条件，命中 2019 个单测未记录的条件结果。编译器还记录逻辑表达式的独立子条件、异常处理和模板实例。下表和后续说明记录业务分支的行为证据及源码前置约束。

| 对应条件 | 回归证据 |
| --- | --- |
| 账户密码哈希变更后再次使用旧验证状态 | `integration.core.api` 验证旧状态返回 403。同一账号用新密码验证后允许继续操作。 |
| 准入读额度时断开、模型队列拒绝时断开、模型工作线程读额度时断开 | `integration.core.api` 的 `ChatHttp.RecordsInterruptionWhenTheClientCancelsDuringAdmissionOrWhileCheckingWorkerQuota` 检查历史中断及活动状态清理。 |
| Chat Completions 只提供缓存命中或未命中计数。Responses 只提供一种输出明细 | `ChatCompletionsProtocol.UsesEitherStandaloneCacheCounter` 和 `ResponsesProtocol.UsesRecognizedOutputDetailsWithoutAParentCount` 验证各自的用量下限。 |
| SSE 收到显式错误或没有正文的失败事件 | `MessagesProtocol.RejectsMalformedToolAndPrematureTerminalEvents` 与 `ResponsesProtocol.MapsExplicitErrorEventsToAnUpstreamFailure` 验证错误分类，前者同时核对用量。 |
| 选择 500 条消息的回复链，或者在同一链尾多一轮时重新选择 | `integration.history.progress` 的 `HistoryIntegration.SelectingAReplyRejectsAnOverlongBranchWithoutChangingTheCurrentTip` 验证 500 条可读取，过长时当前回复保持不变。 |
| 对未知邮箱提交密码重置，或对管理账户操作传入格式错误的会话标识 | `integration.auth.email` 返回无效验证码，`integration.auth.admin_accounts` 拒绝管理操作。 |
| Redis 丢失凭证预检、已扣次续写的授权回包，或首次扣次及唯一一次内部重试的回包 | `integration.auth.credential` 验证返回 503，保留正确的扣次与历史状态。已扣次请求可以重试，模型只调用一次。 |
| 连接成功后上游一直未应答 | `UpstreamProtocolTest.ReportsTheTotalDeadlineAfterConnectingToTheUpstream` 核对流式和非流式调用都报告总时限。 |
| 默认 I/O 线程数 | `TcpServerIntegration.UsesTheHardwareThreadCountWhenNoWorkerCountIsConfigured` 在两个后端初始化实际线程并验证数量。 |
| SMTP 和 Siteverify 的 libcurl 请求准备失败，验证码随机源失败或返回拒绝区间内的值 | `AuthMailer.ReportsSmtpUnavailableWhenCurlCannotCreateARequest`、`Siteverify.ReportsUnavailableIfCurlCannotPrepareTheRequest` 和 `AuthEmailCode` 分别核对错误分类、重新抽取以及前导零。 |
| IPv6 SMTP 主机 | `integration.auth.email_ipv6` 在 `::1` 上建立 TLS 连接并检查身份认证与邮件投递。 |
| Redis 保存验证码失败且 SMTP 正常 | `integration.notify.infra` 核对账号注册与登录会话有效，邮件标记为发送失败，既没有邮件也没有 SMTP 告警。恢复 Redis 命令权限后，正常发送验证码。 |
| 历史查询请求标识时旧生成租约到期 | `integration.history.progress` 保留旧回复的正文和思考内容，将旧回复标记为中断，只让新回复保有活动状态。旧任务无法续租。 |

### 行覆盖和业务分支证据

- `FrontendTest.ServesOnlyRecognizedAssetsAndNumericConversationPaths` 逐项验证静态资源表中的 URL、响应类型和内容。GCC 将部分静态初始化的计数归到构造表达式，表内多行仍显示未命中。
- `SseParser::ProcessLine` 中处理 data 行时的容量检查受 `Feed` 中的原始行长度检查约束。行字节数始终大于该字段值加一个换行的计数，缓冲区边界通过 `SseParserTest.EnforcesBufferBoundaryForLineAndPendingFields` 触发前置检查。
- `ModelManager::Positive` 和 `Sampling` 接收配置文件经过 JSON 解析后的值。非负整数字面量解码为无符号值，数值溢出在解析阶段报错。范围、负数和非法类型由 `ModelManagerTest.RequiresPositiveBoundedIntegerLimits` 及 `ModelManagerTest.AppliesSamplingLimitsForEachProtocol` 验证。
- `ModelClient::Perform` 在新建的 libcurl multi 对象内注册一个请求，完成时只读取一次消息。当前 libcurl 的完成消息类型为 `CURLMSG_DONE`。`ModelClientTest.ReportsTransportFailureWhenCurlCannotRegisterOrRunTheTransfer` 验证注册、推进和等待失败，`ModelClientTest.ReportsTransportFailureWhenCurlHasNoCompletionMessage` 验证没有收到完成消息时返回传输错误。[libcurl 消息说明](https://curl.se/libcurl/c/curl_multi_info_read.html)
- 服务入口 `RunChatServer` 创建通知服务后将其地址传给鉴权和聊天路由。关闭告警通道由通知服务配置控制，空指针防护属于独立调用方可选择的配置。禁用通道的行为由 `NotificationServiceTest.RunsWithoutAWorkerWhenAllChannelsAreDisabled` 验证。
- `quota::Check` 负责额度判定，`ChatOutput::Reject` 和 `ReplyQuotaError` 根据是否已经开流选择 JSON 或 SSE，并为告警补充请求方法与路径。Redis 驱动在构造错误时附上源位置。配额告警和脱敏由 `integration.notify.infra` 及 `ChatQuota` 单测验证。
- `ApiHttp.RejectsAnUnavailableWorkerAndReportsTheRouteWithoutItsQuery` 显式拒绝任务并验证 HTTP 503。模型队列拒绝时的 HTTP 与 SSE 行为由 `integration.notify.chat` 验证。队列条件与回调定义位于同一行，原始计数仍包含回调生成的控制流。
- `Generation::Start` 的新任务准入回调只在额度拒绝或凭证检查失败时拒绝。收到 `AdmissionRejected` 后先处理凭证错误，此时若能继续执行，拒绝原因就是额度。租约句柄在创建成功后才会保存，异常清理在句柄存在时停止续租。
- `integration.net.disconnect`、`integration.history.generation_lease`、`integration.auth.credential` 和 `integration.notify.chat` 覆盖客户端断开、主动停止、租约丢失、任务恢复和连接关闭后取消发送。输出回调检测中断后停止交付，HTTP 唤醒回调在响应或连接仍存在时继续发送。
- `HttpParser::OnBody` 的二次上限检查受头部声明长度和 llhttp 的正文分帧约束。`HttpParser.AcceptsTheBodyLimitAndRejectsADeclaredSizeAboveIt` 验证最大合法正文及其相邻的拒绝分支。
- `HttpParser.RejectsARequestWhenTheBodyParserReturnsAnUnexpectedError` 验证解析库在正文阶段报告错误时返回 HTTP 400，重置后仍可正常解析后续请求。
- HTTP 解析器只接受固定长度正文。llhttp 在标记头完成或消息完成的回调中收到 `HPE_PAUSED`，分别对应 `headers_done_` 和 `complete_` 已设置。遇到 EOF 时，未完成的固定长度正文不能靠 EOF 补齐，`HttpParser.DistinguishesAnIncompleteHeaderFromAnIncompleteBodyOnEof` 分别验证两种截断。
- `HttpConnection::Drain` 在写入前把本次字节数限制为发送缓冲剩余空间，`Buffer::append` 使用同一容量条件判断是否拒绝写入。`HttpKeepAlive.ResumesThePipelineWhenOneResponseExactlyFillsTheSendBuffer` 执行满缓冲暂停分支，并验证发送缓冲降至低水位后继续应答。
- 生产路由在开始流式输出后才发送可触发队列限额的事件帧。普通 HTTP 响应作为单个最终帧提交。`HttpResponse.PreservesFinalOutputAfterAFullQueue` 检查流已满时仍保留最终帧，`HttpKeepAlive.SseClosesAReusedConnectionAfterTheFinalEvent` 检查流完成后关闭复用连接。
- `integration.http.response_cancel` 使用真实套接字和事件循环验证 SSE 唤醒被退出中的循环拒绝时，响应立即取消并只通知业务一次；关闭连接后，已经排队的唤醒会被跳过，后续任务仍正常执行。
- 两个网络后端关闭连接时同步调用 `HttpConnection::OnClose`，取消该连接的心跳。`TimerQueue.CancelsCallbacksAlreadyDueAndDefersNewCallbacksToTheNextRun` 验证同一轮中已经到期的回调仍然可以取消。已关闭连接的心跳回调仍包含在 GCC 的原始分支统计中。
- 心跳触发后，两个后端的 `ContinueHandling` 都会处理当前响应。仍在发送的 SSE 由 `Drain` 预约下一次心跳，已完成或已关闭的响应退出心跳循环。`SseIdle.DownstreamHeartbeatKeepsSilentStreamOpen` 验证这条循环。
- `TcpServerBase::Dispatch` 在所有工作线程和连接容器准备完毕后才可能运行。它从 `LoopThreadPool::GetNextIndex` 取得索引，正常运行和退出期间工作线程列表大小保持不变。`TcpServerIntegration.RunsItsMainLoopAndDispatchesConnectionsOnAWorker` 验证实际交接，启动失败用例覆盖未能准备工作线程时的退出路径。
- `LoopThreadPool` 只保存构造成功的线程，停止时全部等待并清空。`UringLoop` 在线程进入运行前建立通知用 eventfd，关闭时先停止和清空操作再释放描述符。`Acceptor` 的重投和停止在同一事件循环串行执行，关闭时取消定时器及未完成的接入。接入完成后的对端地址用于描述连接，服务器的连接工厂以描述符接管。对应行为见 `LoopThreads`、`TcpServerIntegration` 和 `AcceptorIntegration`。
- `TcpServerIntegration` 验证工作线程达到连接上限时拒绝新连接、已有连接继续收发，以及 Proactor 提交首次接入失败时释放监听器和工作线程，随后服务可以重新启动。服务清理时在连接容器销毁前执行尚未运行的工作循环的退出回调。
- Proactor 的 `Receive` 每次提交时按输入缓冲的剩余容量限制读入字节数。HTTP 业务只消费已有输入，未完成读操作的返回值受提交长度约束。输入满载、延迟消费及恢复读取由 `ConnectionLifecycle.ResumesReadingAfterTheInputBufferFills` 验证。
- `AcceptorIntegration.RetriesAcceptWhenDataOperationsReachCapacity` 让 Proactor 处理首条连接时占满数据操作配额，验证接入器推迟重试，并在容量恢复后处理另一条正在等待的连接。
- `UringCapacity.CancelsEveryPendingPollAtTheDataLimit` 占满 4096 个数据操作，再一次性取消所有在途操作。每个数据操作只提交一次取消请求，两个配额合计 8192 个槽，运行时只对数据操作发起取消。
- `UringCapacity.ReportsUnavailableSubmissionSlotsAndRecoversAfterAFlush` 验证提交队列满且刷新没有进展时，普通提交返回失败、取消报告错误，后续恢复正常提交时已有操作可完成。
- `SocketTest.KeepsTheSocketNonblockingWhenTheConnectionCompletesImmediately` 控制真实回环连接同步建立，断言 `connected=true`、描述符仍为非阻塞，并通过连接传输数据。
- `InetAddress.SkipsUnsupportedAndOversizedEntriesFromTheResolver` 在系统解析结果前插入两种不可用的地址条目，验证仍能返回实际 IPv4 地址和端口。
- `InetAddress::GetIp` 只在识别到 IPv4 或 IPv6 时调用 `inet_ntop`，并提供 `INET6_ADDRSTRLEN` 字节的缓冲区。合法地址因此满足该调用的地址族和缓冲区要求，两个失败返回仍计入原始覆盖率。[Linux 手册 inet_ntop(3)](https://man7.org/linux/man-pages/man3/inet_ntop.3.html)
- `ServerConfigTest.RejectsAWebhookWhenCurlCannotCreateOrInspectItsAddress` 和 `ModelManagerTest.RejectsAnUpstreamWhenCurlCannotCreateItsAddressOrReadTheScheme` 验证 libcurl 无法创建地址或读取 URL 字段时的配置诊断，以及后续有效配置能否正常加载。`ModelClientTest.RejectsContinuationWhenCurlCannotAssembleTheFinalAddress` 验证续写地址组装失败在发起上游请求前结束。
- `ModelClientTest.ReportsTransportFailureWhenCurlCannotRegisterOrRunTheTransfer` 分别在 libcurl 注册传输、推进传输和等待事件时注入失败，确认调用返回传输错误并保留未发出上游请求的状态。
- `integration.protocol.*CannotBeStored` 使用回环上游和测试进程内的分配故障验证接收响应头或正文失败时中止传输。`StorageIntegration.RedisReportsAnAllocationFailureAndKeepsThePoolUsable` 验证分配失败后仍可取得连接并执行 `PING`。
- `UpstreamProtocolTest.ReportsAStreamErrorWhenTheEventErrorCannotBeAllocated` 验证流事件错误本身无法分配时仍能返回通用错误。`SiteverifyTransport.ReportsUnavailableWhenTheResponseCannotBeStored` 验证响应缓冲分配失败映射为校验服务不可用，下一次调用仍能收取响应。
- `SiteverifyTransport.AcceptsTheResponseLimitAndRejectsOversizedOrUnsuccessfulReplies` 验证 16 KiB 的响应上限和非成功的 HTTP 状态。`integration.auth.email_starttls` 使用本机 SMTP 完成 STARTTLS 升级，再验证身份认证和邮件投递。
- `NotificationServiceTest` 验证分配不到启动通知通道时返回失败，通知队列分配失败后后续事件仍能投递。
- 三个生产模型客户端均覆写 `ModelClient::ReadUsage`。协议单测和用量集成覆盖各自的解析逻辑，`ModelClientTest.DefaultUsageHookPreservesExistingAccounting` 验证基类默认用量行为。`UpstreamProtocolTest.MapsHttpErrorsWithoutLeakingTheUpstreamErrorBody` 验证状态错误映射及脱敏，GCC 把部分初始化计数归到 lambda 内部。
- 将 `Types.cc` 单独编译为带三个尾随斜杠的 `CHAT_SOURCE_ROOT`，用源码根目录内外的路径验证正常的相对路径和回退规则。该构建的 `NormalizeSourcePath` 执行移除尾随斜杠的循环。
- `Crypto.ProducesLowercaseHexForBinaryInput`、`AdminPayload.ProjectsAccountStateAndTimestamps`、`ChatRequestModels.ExposesContinuationOnlyForAnIdleConversationWithASupportedLastReply` 和 `ChatQuota.MapsUnavailableAdmissionToAServiceErrorAndReportsItWithoutDriverDetails` 检查对应函数的输出。`integration.history.progress` 检查 MySQL 错误映射和 Redis 配置的实际连接结果。原始报告仍包含这些函数的结束花括号。
- `AuthSession.SendsHashedReplacementKeysAndExplicitRecoveryFlag` 校验 `Session.cc` 中 Redis 参数的 TTL 和恢复标志。`AuthResults.PreservesApplicationErrorsAndTranslatesDependencyOutcomes` 与 `HistoryResults.PreservesDependencyMetadataUnlessTheFailureIsAConflict` 断言两类错误包装的消息与元数据，覆盖报告把部分聚合初始化行留作未命中。
- `QuotaLedger.UsesBothScopeKeysAndSerializesChecksReadsAndSettlements` 逐项验证 `Ledger::Arguments` 返回的命令、两级键和额度。`ApiOutput.UsesStringIdentifiersAndPreservesOnlyPublicMetadata` 验证消息的 `error`、`interrupted` 和 `truncated` 字段。两组代码的跨行初始化在 GCC 报告中仍有逐行计数缺口。
- `integration.core.api` 的 `AccountHttp.RevokesOnlyTheRequestedAccountAndDevices` 验证设备列表中的创建、最近活动和到期时间顺序。`FeishuPayload` 单测验证告警版本字段及汇总窗口的 UTC 起止时间。GCC 报告中对应的跨行构造和流写入仍有计数缺口。
- `ApiHttp.SkipsTheAuthenticatedHandlerIfTheClientDisconnectsWhileQueued` 用有效会话验证请求排队时客户端断开会跳过业务处理；同一会话保持连接时能够正常应答。`ApiHttp.AcceptsPasswordRecoveryAtTheEmailLengthLimit` 验证密码找回受理 254 字节的邮箱地址，拒绝 255 字节的地址。
- `ChatHttp.RejectsChatActionAndFieldBoundariesBeforeGeneration` 逐项验证续写拒绝覆盖供应商、模型和思考强度，停止接口区分非法请求标识与合法但不存在的任务。两种模型协议的用量单测验证无效的缓存或思考计数、缺少消息对象及只提供一小时缓存计数时保留已确认用量。
- `integration.history.progress` 的 `HistoryIntegration.ExpiredTaskCannotWriteOrOverwriteContinuationOnTheSameReply` 通过真实 MySQL 验证续租和更新当前回复的结果，对应 `History.cc` 中两个跨行 SQL 参数表达式。
- `integration.notify.chat` 的 `ChatNotification.QueuedLeaseLostBeforeFirstProgress` 在请求排队期间使租约过期，确认首次保存进度失败时客户端收到 SSE 错误、收到租约丢失告警、过期请求没有调用模型，其他排队请求正常完成。
- `ChatGenerationResult` 验证四种 `FinishReason` 和十五种 `ai::ErrorCode`。`FinishName` 和 `ModelErrorSummary` 的 `switch` 均列全当前枚举成员，函数末尾的回退仅处理枚举范围以外的值。
- `ConnectionPool` 用例验证借用、复用、超时、销毁过期连接及创建失败后归还名额。`Pool::Acquire` 在同一把锁内等到有空闲连接或有创建名额，再决定当前操作。发现过期连接会重试，借到空闲连接会返回或重试，其余路径已取得创建名额。
- `LeaseRenewer::Track` 持有续租器的共享所有权，析构开始之前该对象仍可注册任务。`LeaseRenewer` 用例检查取消、停止和退出。配额补写的退出唤醒由 `QuotaLedger` 与 `integration.notify.infra` 验证。
- `MySqlArgumentsDeathTest.ReportsLibraryInitializationFailureAndAllowsARetry` 验证 MySQL 客户端库初始化失败能报告明确错误，下一次构造会重新尝试初始化并进入连接配置校验。
- `ChatWorkers.SkipsCancelledJobsOnBothTheNormalAndDisconnectWorkers` 固定关停与取队列任务交错时的取消状态，验证普通工作线程和断线清理线程均跳过已取消的任务，继续执行下一项。
- `HistoryIntegration.ConversationsAndMessagesArePaginatedAndOnlyVisibleToTheirOwner` 验证禁止续租用户消息并允许续租同一轮的助手回复。`StorageIntegration.MySqlBindsValuesAndReportsSqlErrorsWithoutChangingData` 验证没有结果集的 SQL 返回空行集合，随后仍可读取同一连接的会话变量。
- `StorageIntegration.MySqlDiscardsTheConnectionWhenRollbackFails` 验证失效租约拒绝读写和开始新事务，提交返回结果未知。归还失效租约后，连接池发放不同的可用连接。
- `HistoryIntegration` 验证沿父消息回溯时拒绝环，并验证已扣次的续写再次回滚后仍保留扣次记录。回复版本查询只选取当前回复链里传入的消息 ID，结果对应链内已有的消息。
- `integration.core.api` 验证账户密码哈希发生变化时旧验证证明失效。`integration.auth.admin_accounts` 验证移除管理密码后已有管理会话无法调用管理操作。`integration.auth.email` 验证已绑定邮箱收到密码修改通知，旧会话失效。`Siteverify.DistinguishesAUsedChallengeFromAnUnexpectedRedisReply` 验证 Redis 核销的成功、已使用和无效回复。
- `SendStartupFailure` 和 `MakeChannel` 对同一份只读配置使用相同的 `Enabled()` 条件。配置启用后，`MakeChannel` 返回一个通道或抛异常，空通道返回只在未启用配置时发生。
- `Service::ProcessEvent` 检查冷却表达到上限后才选择最早记录，此时表至少有一项，`std::min_element` 返回表内位置。回收已到期以及冷却表满时淘汰记录由 `NotificationServiceTest.ReclaimsExpiredAndFullCooldownTables` 验证。
- 通知工作线程只在配置汇总通道后进入汇总发送。回包大小、无效回包及取消由 `NotifyDeliveryTest` 验证。UTC 时间格式由 `NotificationTypesTest` 验证，固定数字格式写入本地缓冲，失败时的默认值属于格式化库防护。
- Redis 会话续期、列表读取和设备撤销的命令错误由 `integration.notify.infra` 验证。SMTP 告警只接受有 SMTP 来源的发送错误，Redis 邮件验证码故障用例核对无 SMTP 告警的分支。
