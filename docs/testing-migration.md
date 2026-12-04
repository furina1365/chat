# 自动化回归迁移与覆盖

本表对应议题 #101。运行新入口时用 `ctest --test-dir <构建目录> -R '^<用例名>$' --output-on-failure`。两个后端分别使用各自的构建目录。

## 旧入口

旧 Python 和浏览器入口位于 `scripts/`。同一行列出的入口原先共用启动脚本。

| 旧入口 | CTest |
| --- | --- |
| `test-sse-http-framing.py` | `integration.http.sse_framing` |
| `test-server-safe-defaults.py` | `integration.http.safe_defaults` |
| `test-sse-idle-timeout.py` | `integration.net.sse_idle` |
| `test-client-disconnect-cancel.py` | `integration.net.disconnect` |
| `test-generation-lease.py` | `integration.history.generation_lease` |
| `test-first-stream-output.py` | `integration.chat.first_output` |
| `test-continue-reply.py` | `integration.chat.continue_reply` |
| `test-stream-size-limits.py`、`stream-size-limits-browser.cjs` | `integration.chat.stream_limits`、`browser.stream_limits` |
| `test-conversation-model-restore.py`、`conversation-model-restore-browser.cjs` | `integration.chat.model_restore`、`browser.model_restore` |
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
| `test-regression-databases.py`、`regression_databases.py` | `database.isolation`；容器清理用 `python3 -m tests.support.databases cleanup` |
| `test-docker-release.py` | `release.docker` |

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
| MAIL-08 | `integration.auth.registration`、`integration.notify.infra` 和新增 `integration.auth.email_tls` | |
| CHAT-01–03 | 新增 `integration.core.api` 验证匿名、模型公开字段、CRUD 和所有权；新增 `integration.history.progress` 验证历史和分页 |  |
| CHAT-04–05 | `integration.chat.model_restore`、`integration.chat.first_output`、`integration.chat.continue_reply`、新增 `integration.protocol.*` | 各协议真实供应商联调 |
| CHAT-06–08 | `integration.auth.credential`、`integration.chat.continue_reply`、`integration.net.disconnect`；新增 `integration.history.progress` | `integration.chat.model_restore` 验证跨流式与非流式模式重放及上游调用次数 |
| CHAT-09–10 | `integration.chat.first_output`、`integration.chat.continue_reply`、`browser.model_restore`；新增 `integration.history.progress` | `integration.chat.model_restore` 验证无效消息角色与跨会话消息 |
| CHAT-11–13 | `integration.net.disconnect`、`integration.chat.continue_reply`、`integration.history.generation_lease` | 完成回复后跨实例读取的独立断言 |
| CHAT-14 | 新增 `integration.history.progress` 验证分页和排序 | 浏览器遍历时去重 |
| CHAT-15–17 | 新增 `integration.core.api` 验证标题、会话 ID、分页、聊天输入及动作互斥；`integration.chat.continue_reply` 验证续写版本 | 成功生成时的精确正文上限 |
| CHAT-18 | 新增 `integration.chat.model_restore` 验证 240 KiB 用户正文、4 MiB 助手正文和 200 条分支边界，`integration.ai.context_limit` 验证上游上下文错误 | |
| CHAT-19 | 新增 `integration.history.progress` 直接调 History 验证 2、1、3、终态、租约过期及新任务接管 | |
| AI-01–02 | 新增 `unit.SseParserTest.*`，覆盖拆包、换行、UTF-8、BOM、多行与注释 | |
| AI-03–05 | 新增 `integration.protocol.*`；`integration.chat.first_output`、`integration.chat.stream_limits`、`integration.net.sse_idle` | |
| HTTP-01–04 | 新增 `unit.HttpParser.*`、`integration.http.transport`；`integration.http.sse_framing` | |
| SEC-01–03 | 新增 `integration.core.api` 验证请求保护、预检、JSON 字段和 no-store | 异源允许名单下带 Cookie 请求 |
| SEC-04–05 | 新增 `integration.core.api` 验证配置文件不可读；`integration.notify.*` 验证脱敏 | 存储、静态文件路径与字段边界的其余场景 |
| SEC-06 | 新增 `integration.core.api` 验证同源提示、显式允许来源与跨源拒绝 | `browser.proxy_origin` 验证真实 Nginx 上的 HTTP、HTTPS、Host 重写及跨源拒绝 |
| CFG-01、CFG-03 | 新增 `unit.ServerConfigTest.*`、`unit.ModelManagerTest.*`；`integration.auth.registration` | |
| CFG-02、CFG-04 | 新增 `integration.config.startup`，进程启动、绑定、MySQL、Redis、表结构和 io_uring | |
| UI-01、UI-03–05 | `browser.account_switch`、`browser.chat_credential`、`browser.model_restore` | 部分手工交互、其他标签页 |
| UI-02、UI-06–11 | `browser.chat_rendering` 验证 Enter、模拟输入法事件、流式与加载渲染、Markdown、内容净化及窄屏。`browser.account_switch` 覆盖邮箱验证页面和设备撤销，其他入口覆盖错误反馈、草稿和会话失效 | 操作系统输入法实测、窄屏超宽内容及网络中断恢复的独立场景 |
| FAIL-01–03 | `integration.notify.infra`、`integration.notify.chat_save_failure`、`integration.net.disconnect`、`integration.auth.account_switch` | 数据库故障之后所有操作的恢复验证 |
| FAIL-04–05 | `integration.net.sse_idle`、`integration.net.disconnect`、`integration.history.generation_lease`、`integration.notify.webhook` | `integration.history.generation_lease` 验证两个在途生成收到 SIGTERM 并在重启后保留已保存内容 |
| FAIL-06 | `integration.net.disconnect`、`integration.http.transport` | 高频连接压力与资源趋势 |
| 部署与性能 | `release.docker` 检查打包、Compose 和工作流合约 | Nginx、真实部署、外部依赖和性能记录 |

## 需要真实依赖的路径

| 模块 | 行为与自动化入口 |
| --- | --- |
| HTTP、网络与进程入口 | 连接分块、半关闭、背压、断开和定时器唤醒依赖真实套接字及内核。见 `integration.http.transport`、`integration.net.sse_idle`、`integration.net.disconnect`。启动监听、依赖探测与 io_uring 初始化见 `integration.config.startup`。 |
| 模型 | HTTP 状态、传输回调、取消与协议收尾需要模拟上游。见 `integration.protocol.*`、`integration.ai.*`、`integration.chat.*`。 |
| 鉴权与路由 | 密码与用户数据、会话建立与续期、跨会话操作依赖 MySQL 与 Redis。见 `integration.core.api`、`integration.auth.*` 与 `browser.*`。SMTP 投递和 Siteverify 动作用模拟端点，见 `integration.auth.registration` 和 `integration.notify.infra`。 |
| 数据库与历史 | SQL 绑定和事务、Redis 数据类型、历史序列和租约依赖真实数据库。见 `integration.history.progress`、`integration.history.generation_lease` 和 `integration.notify.chat_save_failure`。 |
| 额度 | 滚动窗口 Lua、去重、合并用量与写入恢复依赖 Redis。见 `integration.quota.ledger` 和各协议额度用例。 |
| 通知 | Webhook 格式和下游响应、投递超时、工作线程、进程启动失败及业务触发需要真实服务或模拟 HTTP 接收端。见 `integration.delivery.*` 和 `integration.notify.*`。 |

## 单测覆盖记录

GCC 15.2 的 Proactor 覆盖构建只运行 CTest 的 `unit` 组，共 84 项。以下比例以项目自有后端源码为分母，包含上表中的运行时路径。统计排除了 vendored llhttp、nlohmann 和 GCC 标记的编译器异常分支。这个数字用于定位下一批待核对的源代码，尚未给出每个独立可测分支的验收证明。

| 模块 | 行 | 分支 |
| --- | ---: | ---: |
| ServerConfig | 270/272 (99.3%) | 520/540 (96.3%) |
| ai | 314/900 (34.9%) | 437/1720 (25.4%) |
| auth | 75/779 (9.6%) | 95/1868 (5.1%) |
| common | 56/60 (93.3%) | 43/64 (67.2%) |
| core | 99/1411 (7.0%) | 197/3103 (6.3%) |
| db | 56/348 (16.1%) | 53/394 (13.5%) |
| history | 9/476 (1.9%) | 26/1138 (2.3%) |
| http | 133/289 (46.0%) | 102/304 (33.6%) |
| main | 0/38 (0.0%) | 0/44 (0.0%) |
| net | 294/787 (37.4%) | 183/594 (30.8%) |
| notify | 121/519 (23.3%) | 113/720 (15.7%) |
| quota | 0/108 (0.0%) | 0/157 (0.0%) |
