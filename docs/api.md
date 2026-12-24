# 账号、聊天与资料库接口

机器可读的 OpenAPI 3.1 接口定义见 [chat.openapi.yaml](../postman/specs/chat.openapi.yaml)，本地 Git 原生 Postman v3 请求集合与测试用例见 [postman/](../postman/README.md)。

业务接口默认使用 JSON，ID 以十进制字符串表示。错误为 `{ "code": "稳定错误码", "error": "说明" }`。
缺少登录为 401，参数错误为 400，来源或 CSRF 校验失败为 403，归属不符与不存在统一为 404，并发冲突为 409，限流为 429，内部故障为 500 `internal`，依赖故障为 503，超时为 504。SSE 开始后的错误以 `error` 事件结束流。`outcome_unknown` 表示写入结果需通过查询确认，不能直接重复写入。未匹配静态路径的 404 与不支持方法的 405 返回 `{ "error": "说明" }`。

浏览器携带 `credentials: 'include'`。业务 POST 使用 `X-Chat-Request: 1`，默认以 `Content-Type: application/json` 发送请求体。资料库上传使用 `application/octet-stream`。浏览器通过 `Sec-Fetch-Site: same-origin` 标记的同源请求可通过来源检查，兼容反向代理改写 Host 和终止 TLS；其他请求的非空 Origin 必须匹配服务来源或 `auth.allowed_origins`。缺少 Fetch Metadata 的客户端沿用 Origin 检查，服务来源按 `auth.secure_cookie` 对应协议和 Host 组成。通过检查的非空 Origin 获得带凭据 CORS 响应。会话 Cookie 使用 HttpOnly、SameSite=Lax，Secure 由部署配置决定。静态资源允许匿名，业务 API 响应禁止缓存。

## 测试路由

隔离回归环境将 `server.enable_test_routes` 设为 `true` 后，启用以下 3 个允许匿名访问的测试路由（不纳入生产 OpenAPI 接口定义）：
- `GET /api/hello`：返回 `200`、`text/plain; charset=utf-8` 问候文本。
- `POST /api/echo`：返回 `200`、`text/plain; charset=utf-8`，原样返回请求正文。
- `GET /api/test/error`：触发未捕获内部异常，返回 `500` 与 `{"code": "internal", "error": "..."}`，用于回归内部错误兜底与通知链路。

开关默认关闭，此时三个请求分别按未匹配路由返回 404（GET）和 405（POST）。

## 账号

| 接口 | JSON 输入 | 成功结果 |
| --- | --- | --- |
| GET /api/auth/config | 无 | registration_enabled、turnstile（enabled、site_key） |
| POST /api/auth/register | username、password，email/recover_session 可选，启用 Turnstile 时需传 turnstile_token | 201，user、session_id、email_delivery（sent / failed / not_requested），并设置普通登录 Cookie |
| GET /api/auth/chat-credential | 无 | 200，enabled、site_key、expires_in_ms、remaining_generations |
| POST /api/auth/chat-credential | turnstile_token | 200，expires_in（秒）、max_generations |
| POST /api/auth/login | identifier、password，recover_session 可选，启用 Turnstile 时需传 turnstile_token | user、session_id，并设置普通登录 Cookie |
| GET /api/auth/me | 无 | user、session_id |
| POST /api/auth/username | username | user，保留已有登录状态 |
| POST /api/auth/logout | {} | ok，仅退出当前设备 |
| GET /api/auth/sessions | cursor 可选，初始为 "0" | items、next_cursor，当前账号的有效会话 |
| POST /api/auth/sessions/revoke | session_id | ok，退出指定设备 |
| POST /api/auth/logout/all | {} | ok，退出该账号全部设备（含当前设备） |
| POST /api/auth/password | old_password, new_password | ok，所有设备重新登录 |
| POST /api/auth/password/verify | password | ok、expires_in（秒），授权当前会话管理邮箱 |
| POST /api/auth/email/code | email | ok，向目标邮箱发送绑定验证码 |
| POST /api/auth/email/bind | email, code | user，验证成功后才替换原邮箱 |
| POST /api/auth/email/unbind | {} | user，取消绑定 |
| POST /api/auth/password/forgot | email | 202，统一受理说明；异步发送，不暴露是否存在 |
| POST /api/auth/password/reset | email, code, new_password | ok，所有设备重新登录 |

注册配置、注册、登录、找回和重置允许匿名，其余要求登录。user 包含 id、username、email（未绑定为 null）。用户名规范化为小写，3–32 位 ASCII 字母、数字、下划线，以字母开头。邮箱去除首尾空白并转为小写，仅支持常见 ASCII 邮箱。密码不去空白，默认 8–128 个 Unicode 字符；验证码为 6 位数字。

注册自动登录和普通登录成功时，撤销请求原先携带的普通会话及其短期访问凭证。登录失败保留原会话。其他设备和同一浏览器的管理会话保持有效。聊天页面从注册、登录或 `/api/auth/me` 读取 `session_id`，并用 `X-Chat-Session` 将后续受保护请求绑定到同一会话。此请求头可选，提交时若与有效 Cookie 所代表的会话不同，返回 `409 session_changed`。实际鉴权使用 HttpOnly Cookie。

建立会话时设置普通主 Cookie，浏览器保留上限为 400 天。有效请求在 Redis 续期闲置时间，并用主 Cookie 名加 `_renewal` 设置闲置期限相同的续期 Cookie。客户端应保留两个 Cookie。服务端优先使用主 Cookie，主 Cookie 缺失时才使用续期 Cookie，因此升级前签发的主 Cookie 到期后仍可恢复已续期的会话。只有注册或登录成功写入普通主 Cookie。退出、撤销和改密会使相关 Redis 会话失效。

同时提交多个登录或注册请求时，前一个成功切换会话后，仍带同一旧 Cookie 的请求在五分钟内收到 `409 session_changed`。客户端用 `/api/auth/me` 查询实际会话。收到 200 时恢复该会话，收到 401 时可以重新验证并手动发送新的注册或登录请求，附带可选字段 `recover_session: true`。此字段允许客户端携带已被切换的旧 Cookie 发起恢复。请求带有有效会话时按正常流程替换它。

登录返回 `503 outcome_unknown` 时查询 `/api/auth/me` 确认浏览器状态。注册已创建账号但自动登录结果未确认时返回 `503 registration_session_outcome_unknown`，并附上 `user` 和 `email_delivery`。如果注册的自动登录与另一次切换冲突，返回 `409 session_changed`，也附上已创建的 `user` 和 `email_delivery`。两个场景都通过 `/api/auth/me` 确认新账号是否已登录。需要重新登录时使用已创建的账号。

`turnstile.enabled` 同时控制注册、普通登录、管理登录和聊天生成的人机验证。关闭总开关时，注册、登录和聊天生成均可直接进行。注册是否开放由 `registration_enabled` 单独决定，关闭注册时返回 403 `registration_closed`。

启用 Turnstile 后，注册和普通登录每次分别提交新取得的 `register` 和 `login` 动作令牌。缺少有效令牌、动作或域名不匹配及重复令牌返回 403 `turnstile_failed`。验证服务不可用时返回 503 `turnstile_unavailable`，带 `Retry-After: 1`。已有普通会话通过 `/api/auth/me` 恢复，无需新挑战。

普通登录限流返回 `429 rate_limited`。可确定等待时间时，`Retry-After` 和错误提示使用同一个整数秒数，由当前阻塞重试的窗口中最长的剩余时间向上取整得到。

启用 Turnstile 时，注册或普通登录成功会随新会话签发初始短期访问凭证。账号已确认创建但自动登录失败时，返回 `503 registration_session_failed`、`user` 和 `email_delivery`，用户可用新账号登录。投递失败仍可自动登录，注册时填写的邮箱需登录后验证并绑定。

`GET /api/auth/chat-credential` 查询当前普通登录会话的聊天凭证状态。返回是否启用验证、公开站点密钥（关闭时为空字符串）、剩余有效期（毫秒）和可用生成次数。凭证缺失、过期、用尽或验证关闭时，后两项均为 0。此接口不会签发凭证或扣减次数。未登录返回 401 `unauthenticated`，会话绑定不匹配返回 409 `session_changed`，凭证状态暂不可用时返回 503 `chat_credential_unavailable`。

`POST /api/auth/chat-credential` 要求有效登录会话，并验证新取得的 `chat_credential` 动作令牌。服务端将短期访问凭证绑定当前登录会话，有效期从签发起固定计算，同一会话的页面共用剩余次数。已有凭证仍可用时，续签返回该凭证的信息并保留剩余次数和有效期。总开关关闭时返回 `403 chat_credential_disabled`，挑战失败返回 `403 turnstile_failed`，签发服务不可用返回 `503 turnstile_unavailable`。

邮箱管理分两步：先调用 `/api/auth/password/verify` 验证当前密码，再发送验证码、绑定或解绑邮箱。验证记录仅用于当前账号、当前登录会话的邮箱操作，默认有效 300 秒，由 `auth.password_verification_seconds` 配置（1–3600 秒）。后续邮箱接口不再传密码；缺少验证或验证过期时返回 403 `reauthentication_required`，客户端返回密码验证页，登录会话仍然有效。更改密码后旧验证记录失效。前端离开邮箱设置时清空密码及本地验证状态，再次进入从密码验证开始。

修改用户名只需登录，按登录身份确定账号；新用户名沿用注册时的格式和唯一约束，重复返回 409。修改后用户 ID、邮箱、密码、聊天记录和已有会话保持不变，下次登录使用新用户名或已绑定邮箱。原用户名可被重新注册。

退出全部设备从当前登录身份确定账号，不接受客户端传入用户 ID。所有实例共享的旧会话随后鉴权返回 401；其他账号不受影响，退出后仍可使用原密码重新登录。此操作使用账号操作限流，前端在独立确认页提交。

设备列表的 item 包含 `id`、`user_agent`、`created_at`、`last_active_at`、`expires_at`（当前闲置到期时间，Unix 毫秒）、`current`。`id` 是撤销时使用的标识，不能用于登录；不返回 Cookie 凭据。浏览器和系统名称从 User-Agent 推断，用于展示。列表遍历每次以 50 条为提示分页，Redis 可能返回较多或较少项；`next_cursor="0"` 表示结束，客户端按 id 去重，遍历期间变动的会话可能需要重新刷新。

查询和单台撤销只处理当前账号。撤销其他账号或不存在的会话统一返回 404；撤销当前设备后，所有使用同一 Cookie 的标签页后续鉴权均返回 401。过期或已撤销会话不出现在列表中。升级前的会话在下一次成功鉴权时补入账号索引，并记录请求中的浏览器信息。不同浏览器或浏览器配置文件会产生独立会话，同一浏览器中共享 Cookie 的标签页显示为同一设备。

## 用户管理

`/admin` 使用独立管理密码。管理员 Cookie 名为 `auth.cookie_name` 加 `_admin`，闲置有效期为一小时。普通用户 Cookie 与管理 Cookie 分别鉴权。

| 接口 | 输入 | 成功结果 |
| --- | --- | --- |
| POST /api/admin/login | password，启用 Turnstile 时需传 turnstile_token | ok，并设置管理 Cookie |
| GET /api/admin/me | 无 | ok |
| POST /api/admin/logout | {} | ok，撤销当前管理会话并清除 Cookie |
| GET /api/admin/users | 可选 search、before_id | items、next_before_id，按 ID 降序，每页最多 50 条 |
| POST /api/admin/users/update | user_id，username、disabled 至少一个 | user |
| POST /api/admin/users/logout | user_id | ok，撤销该用户全部设备的会话 |

除管理登录外均需管理会话，所有 POST 沿用来源和 CSRF 校验。用户列表包含 id、username、email、disabled、created_at、updated_at，时间为 Unix 毫秒。search 按用户名、邮箱包含匹配或 ID 完全匹配；next_before_id 为 null 时结束。管理密码未配置返回 403，错误密码返回 401，登录尝试受限流控制。停用账号后普通登录返回 403，已有会话鉴权返回 401；启用后须重新登录。

管理登录读取 `/api/auth/config` 的 `turnstile.enabled` 和 `turnstile.site_key`。启用时每次提交都需要新取得的 `admin_login` 动作令牌。挑战无效返回 403 `turnstile_failed`，验证服务不可用返回 503 `turnstile_unavailable` 并带 `Retry-After: 1`。已有管理会话可通过 `/api/admin/me` 恢复。管理登录只签发管理会话，普通登录会话及其短期访问凭证独立有效。

## 资料库

| 接口 | 输入 | 成功结果 |
| --- | --- | --- |
| GET /api/library/items | 查询参数 `q`、`before` 均可选 | 200，`items`、`next_before`、`used_bytes`、`quota_bytes`、`max_file_bytes`、`max_text_bytes`、`server_now`、`default_access`、`retention_seconds` |
| POST /api/library/items | 查询参数 `kind`、`request_id`，文件须传 `name`，文本可省略 `name`，原始字节请求体 | 201，`item` |
| POST /api/library/settings | JSON `default_access`（`public` 或 `owner`） | 200，`default_access` |
| POST /api/library/item/access | JSON `id`、`access`（`public`、`owner` 或 `null`） | 200，`access_override` |
| GET /api/library/content | 查询参数 `id` | 200，文件原始字节或 UTF-8 文本 |
| POST /api/library/delete | JSON `{"id": "42"}` | 200，`{"ok": true}` |
| GET /api/library/share | 查询参数 `id` | 200，`share` 为当前有效分享或 `null` |
| POST /api/library/share | JSON `id`，可选 `access` | 200，`token`、`access`、`expires_at`、`share_base_url`、`lan_origins`、`server_now` |
| GET /api/library/shared | 查询参数 `token`，可选 `download=1` | 200，默认返回 `item`、`expires_at`、`server_now`，下载时返回原始内容 |

除共享读取接口外均要求普通登录会话，所有 POST 应携带 `X-Chat-Request: 1`。未登录返回 `401 unauthenticated`，访问、删除或分享其他账号的条目返回 `404 not_found`。

列表按 ID 降序排列，每页最多 50 条。下一页带上 `next_before` 作为 `before`，返回 ID 小于该值的条目，`next_before: null` 表示列表结束。`q` 是经 URL 编码的 UTF-8 搜索词，匹配条目名称和文本内容。列表和上传响应中的条目包含十进制字符串 `id`、`kind`（`file` 或 `text`）、`name`、`size`（字节）、`created_at`、`expires_at` 和 `access_override`。时间以 Unix 毫秒表示，`expires_at: null` 表示条目保留至删除。用量字段按账号统计并以字节计。

上传把文件或 UTF-8 文本原样放入 `application/octet-stream` 请求体。文件须指定 `name`，文本可沿用自定义标题，也可省略 `name`，由服务从第一条非空行生成短预览作为名称。自定义名称经 URL 编码，解码后为 1–255 个 UTF-8 字节，禁止控制字符、斜杠和反斜杠。`request_id` 为 1–80 位 ASCII 字母、数字、下划线或连字符。原条目仍有效时，同一账号用同一标识重试且类型、名称、内容相同会返回原条目和 201，改变任意一项会返回 `409 conflict`。原条目删除或过期后，再次上传会创建新条目。

文件允许为空，每个文件最多 8 MiB。文本必须为非空且有效的 UTF-8，每条最多 1 MiB。无效输入返回 `400 invalid_request`，内容超限返回 413。每账号最多保存 1000 条。账号默认容量为 256 MiB（`library.account_quota_mib`），全站默认容量为 2 GiB（`library.site_quota_mib`）。超过账号容量、全站容量或条目数分别返回 409 `library_quota_exceeded`、`library_site_quota_exceeded` 或 `library_item_limit`。

列表中的 `retention_seconds` 表示新条目采用的 `library.retention_seconds`，默认 600 秒，配置为 0 时保留至删除。条目的绝对到期时间在保存时确定。升级前已有条目的到期时间按原先配置固定，原保留期为 0 时继续保留至删除。条目到期后从列表移除，分享链接失效，服务清理相关数据后释放全站容量。

文件以 `application/octet-stream` 返回，带 `Content-Disposition: attachment` 和安全编码的文件名。文本以 `text/plain; charset=utf-8` 返回。内容响应携带 `X-Content-Type-Options: nosniff`。

`public` 允许持有链接的任何人访问，`owner` 仅允许条目所有者访问。新账号的 `default_access` 为 `owner`，可通过账号设置接口修改。新条目的 `access_override` 为 `null`，有效权限跟随账号默认值。单条权限接口可设为 `public` 或 `owner`，传入 `null` 恢复继承。升级前已选择分享权限的条目保留各自的选择。

条目有效权限变化时，旧链接立即失效。修改账号默认值只影响跟随默认且有效权限发生变化的条目。通常先按需设置权限，再用 `{"id": "42"}` 创建或复用链接。兼容调用者可以在创建分享时传 `access`，同时写入单条权限并生成或复用链接。

分享令牌为 64 位小写十六进制字符串，`expires_at` 为到期 Unix 毫秒。链接默认有效 10 分钟，可用 `library.share_ttl_seconds` 调整，条目先于链接到期时链接提前失效。条目所有者可以查询当前有效分享，`share` 与创建分享的响应结构一致。没有有效分享时返回 `{"share": null}`。

列表、创建分享和共享元数据的响应均包含 `server_now`（服务器当前时间，Unix 毫秒）。所有者查询有效分享时可在 `share` 中读取该字段。客户端可用 `expires_at - server_now` 作为倒计时的初始剩余毫秒数。

`share_base_url` 是 `library.share_base_url` 配置指定的标准 HTTP(S) 来源，包含协议、主机及非默认端口，例如 `https://chat.example.com:8443`。配置默认为空，响应字段为 `null`。`lan_origins` 是服务监听允许局域网访问时，为直连本机 HTTP 请求提供的候选来源数组，例如 `["http://192.168.1.20:53411"]`。其他情况下返回空数组。

浏览器按以下顺序选择链接来源并拼接 `/#library-share=<token>`。优先使用 `share_base_url`，其次使用当前非本机页面的来源，保留用户访问反向代理时使用的协议、域名和端口。本机、回环或通配地址打开的页面可使用 `lan_origins` 中的候选来源。只剩本机来源时，页面将链接标为仅本机可用并隐藏二维码。

公开链接支持匿名读取。读取元数据和下载采用相同的校验规则。仅所有者链接的匿名访问返回 `401 share_login_required`，其他已登录账号收到 `403 share_access_denied`，响应只含错误信息。授权后，共享元数据的 `item` 只包含 `kind`、`name` 和 `size`。指定 `download=1` 时沿用私有内容接口的响应格式和下载响应头。令牌缺失、无效、过期、已替换，或条目已删除、到期时返回 `404 not_found`。不支持的查询参数或下载值返回 `400 invalid_request`。

## 历史与聊天

全部要求登录。用户 ID 来自 Auth 验证后的会话，不接受客户端指定归属。

| 接口 | 输入 | 成功结果 |
| --- | --- | --- |
| GET /api/models | 无 | models，每项包含 provider、model，按模型返回 reasoning_efforts 和 supports_image_input |
| GET /api/token-usage | 无 | `personal` 和 `site`，当前账号及全站最近 24 小时的 Token 用量 |
| POST /api/conversations | title | 201，conversation |
| GET /api/conversations | 可选 q（标题子串）、limit（1–100）、before_updated_at、before_id | items、next；按更新时间、ID 降序 |
| GET /api/conversation | id，可选 sync | conversation、messages，可选 sync_token、retained |
| POST /api/conversation/rename | conversation_id、title | ok |
| POST /api/conversation/select | conversation_id、message_id（助手回复 ID） | conversation、messages、sync_token，切换回复版本并恢复该分支的已有续聊 |
| POST /api/conversation/delete | conversation_id | ok，删除消息、已发送的附件和请求幂等记录 |
| GET /api/conversation/reasoning | conversation_id、message_id | message_id、reasoning，读取单条已定稿回复的思考原文 |
| GET /api/conversation/messages | conversation_id，可选 limit（1–500）、before | items、next_before；包含保留的旧分支 |
| GET /api/conversation/context | conversation_id、last_message_id | items，沿 parent_id 读取上下文 |
| POST /api/chat/attachments | 查询参数 name、request_id，二进制请求体 | 201，attachment |
| GET /api/chat/attachments/content | id | 原始文件 |
| POST /api/chat/attachments/extract | id | 200，attachment 带已识别的文字状态 |
| POST /api/chat/attachments/discard | id | ok，丢弃未发送的附件 |
| POST /api/chat | conversation_id、request_id；stream、provider、model、reasoning_effort 可选；发送 content / attachments、重新生成 regenerate_message_id、续写 continue_message_id（配 continue_from）三选一 | 流式 SSE 或普通 JSON |
| POST /api/chat/stop | conversation_id、正在生成的请求的 request_id | ok，标记主动停止并取消当前任务 |

`GET /api/models` 为支持思考强度的 DeepSeek Chat Completions 模型返回 `reasoning_efforts: ["high", "max"]`。对应聊天请求可传 `reasoning_effort: "high"` 或 `"max"`，缺省为 `"high"`，两档均启用思考模式。给其他模型传该字段，或使用该模型未声明的档位，返回 `400 invalid_request`。

`GET /api/conversation?id=42` 与 `POST /api/conversation/select` 返回按发送顺序排列的完整当前分支。非空分支同时返回 `sync_token`，客户端可将它和本次确认的消息列表一起保存。临时展示的 SSE 消息不属于这份快照。

网页在上述两个接口发送 `X-Chat-Reasoning: lazy`。对于 `state=completed` 且 `finish_reason` 不为 `length` 的助手回复，若思考内容非空，响应以 `reasoning: ""` 和 `reasoning_bytes`（原文 UTF-8 字节数）代替原文。其他消息仍返回原文，确保进度和续写前缀完整。省略请求头时维持原有完整响应。两种模式的同步标识不通用，切换时返回完整分支。

展开时请求 `GET /api/conversation/reasoning?conversation_id=42&message_id=102`，返回 `{"message_id":"102","reasoning":"原文"}`。只允许读取当前账号在指定对话中已完成且未截断的助手回复，包含保留的其他分支。消息不存在、类型或状态不符、对话不匹配、账号不符均返回 404。已加载的内容可在本页按消息复用。

再次读取时可用 `GET /api/conversation?id=42&sync=<sync_token>`。服务端仍校验对话归属，并始终返回完整的 `conversation`。按以下规则更新本地快照。

- 响应带 `retained: N` 时，保留上次确认列表的前 N 条，用返回的 `messages` 替换剩余部分。后缀为空表示只保留这 N 条。若有新消息接在保留部分之后，移除保留部分末条的 `continue_from`。同一 ID 的续写或进度变化返回整条新消息。为按当前模型配置判断续写能力，已中断、失败或因长度截断的末条回复即使内容未变也可能重新返回。
- 缺少 `retained` 时，用 `messages` 整体替换列表。旧分支、版本或附件信息变化导致无法复用前缀时自动返回完整分支。若本地快照缺失或与后缀无法衔接，省略 `sync` 重新读取。
- 合并后用新的 `sync_token` 替换旧值，响应未提供时清除旧值。标识为两段各 64 位的小写十六进制字符串，中间以点分隔。格式错误或参数重复返回 `400 invalid_request`，格式正确但未命中时返回完整分支。

`GET /api/conversations` 先在当前账号的全部对话中按标题筛选，再按更新时间和 ID 降序分页，每页默认 50 条。`q` 为 URL 编码的 UTF-8 搜索词，解码后最多 256 字节，省略或为空时返回最近对话。`%` 和 `_` 按普通字符匹配。搜索“山茶”可请求 `GET /api/conversations?q=%E5%B1%B1%E8%8C%B6`。取下一页时保留相同的 `q`，同时传入 `next` 中的 `before_updated_at` 和 `before_id`，`next: null` 表示结束。搜索词编码错误、超长、参数重复或游标不完整时返回 `400 invalid_request`。

### 聊天附件

上传使用 `application/octet-stream`，一次一个文件。同一账号重复提交相同 `request_id`、名称和内容时返回原附件。上传、读取、提取和丢弃均需要登录。附件元数据包含字符串 `id`、`name`、`mime_type`、字节数 `size` 和 `text_available`。单文件上限 5 MiB，支持 UTF-8 文本、常见代码文件、PDF、PNG 和 JPEG。PNG 与 JPEG 可直接预览。

新消息可传最多四项 `attachments: [{"id":"42","mode":"text"}]`。文本模式发送文件正文或 OCR 结果，图像模式发送 PNG 或 JPEG，需要所选模型在 `GET /api/models` 返回 `supports_image_input: true`。只发送附件时可以省略 content，服务端会请模型概述附件。请求 ID 绑定文字、附件顺序及模式。无权访问或已过期的引用返回 404，模式不可用、图片能力不足或输入超限时返回 400 和说明。单条消息的图片合计不超过 12 MiB，附件正文合计不超过 192 KiB，并计入用户正文上下文。

文本文件和有文字层的 PDF 上传时提取正文。截图和扫描 PDF 可调用 extract 进行简体中文、英文 OCR，再以 text 模式发送。扫描 PDF 每次最多识别 12 页，每个附件提取后的文字最多 64 KiB。无法解析或未识别到文字时返回 422，处理工具暂不可用时返回 503。图片单边最长 8192 像素，最多 2000 万像素。

未发送附件保留 24 小时，发送后由所属对话保存。每账号最多保存 256 项和 64 MiB，全站最多 10000 项和 1 GiB，额度用尽返回 `409 attachment_quota_exceeded`。历史接口在带附件的用户消息上返回 `attachments`，每项包含元数据和本次发送的 `mode`。同一对话可在新消息中再次引用 ID。重新生成和继续生成使用原用户消息的附件。

登录后可通过 `GET /api/token-usage` 读取当前账号的 `personal` 和全站汇总 `site`。两项各有 `confirmed_tokens`（上游已确认的 Token 数）、`limit`（额度上限）、`missing_usage`（窗口内有调用未报告全部用量）和 `recover_at`（当前用量降回上限以下的预计 Unix 毫秒时间，额度可用或暂时无法估算时为 `null`）。每次调用的用量在结算满 24 小时后逐笔释放。用量服务暂不可用时返回 `503 token_usage_unavailable`。

新发送、重新生成和继续生成在入队前以及调用上游前检查两项额度。全站额度耗尽时返回 `429 site_token_quota_exceeded`，仅个人额度耗尽时返回 `429 personal_token_quota_exceeded`，用量服务暂不可用时返回 `503 token_usage_unavailable`。若已返回 `200` 并建立 SSE，额度错误通过终止 `error` 事件返回。429 响应附上可估算的 `recover_at`。队列中的继续生成遇到额度错误时保留原回复版本，可以重试同一请求标识。已调用上游的生成可继续，历史回放不产生新用量。

开启生成校验时，服务端按登录 Cookie 查找会话持有的短期访问凭证。每次新生成成功入队计 1 次，同一已受理请求的幂等重试只计一次。凭证缺失、过期或用尽时返回 `403 chat_credential_required`，Redis 无法确认时返回 `503 chat_credential_unavailable`。原请求仍在准入或生成时，同一请求标识返回 `409 chat_request_in_progress`，客户端可保留原请求标识并稍后重试。历史回放、历史读取、停止生成和已开始的输出沿用原有行为。

`POST /api/chat` 在建立 SSE 之前或非流式请求失败时，以下 JSON 错误会在 `code` 和 `error` 之外返回 `reason`。客户端按 `reason` 判断如何重试，`error` 只用于展示。

| HTTP | code | reason | 重试处理 |
| --- | --- | --- | --- |
| 503 | unavailable | model_queue_full | 开启生成校验时撤回占位，可用原请求重试。关闭时刷新历史，确认已保存的失败回复后重新生成。 |
| 409 | conflict | request_already_recorded | 原请求已记录，回复仍在生成、已中断或失败。重试时刷新历史，仍在生成或刷新失败时保留原请求。 |
| 409 | conflict | reply_changed | 续写目标、当前分支或回复版本已变化，或已有生成任务。结束本次续写重试，刷新历史。 |
| 400 | invalid_request | cannot_continue | 当前回复不支持继续生成，结束本次续写重试。 |

普通的 `503 unavailable` 和 `409 conflict` 不带上述原因。启用生成校验且原请求仍在处理时，沿用 `409 chat_request_in_progress`。

如果 Redis 已扣次但服务端未能确认回执，服务端返回 503 并拒绝入队，凭证次数可能已减少。Redis 回执仍有效时，沿用原请求标识可避免重复扣次。

发送和重新生成需要 `provider`、`model`，可以指定 `reasoning_effort`。继续生成发送 `continue_message_id`（当前助手回复 ID）和 `continue_from`（历史返回的回复版本标识），服务端沿用原模型和思考强度。`GET /api/conversation`、`POST /api/conversation/select`、`GET /api/conversation/messages` 和 `GET /api/conversation/context` 返回已记录模型的助手消息时，一并返回 `provider`、`model`，记录了思考强度时另返回 `reasoning_effort`；用户消息和未记录模型的历史消息省略这些字段。

`GET /api/conversation` 和 `POST /api/conversation/select` 为当前可续写的回复返回 `continue_from`。配置为 `deepseek` / `openai-completions` 的 `deepseek-flash`、`deepseek-v4-pro`、`deepseek-v4-flash` 和 `deepseek-v4-flash-vision-exp` 支持正文续写。已有正文的回复在停止、中断、失败或长度截断后可续写，直到达到正文与思考的总上限。其中三个 Flash 模型名也支持仅有思考的回复续写。续写保持用户消息和助手回复 ID，使用原问题、上下文及已保存的前缀。正在生成、版本变化或选中另一条回复时，新续写请求返回 409。

DeepSeek 原生续写使用同源的 `/beta/chat/completions`。配置了代理挂载路径时保留该路径，如 `/deepseek/v1` 对应 `/deepseek/beta/chat/completions`。

仅有思考时，原生续写请求把最后一条助手消息设置为 `prefix: true`、`content: ""`，并将已保存的思考填入 `reasoning_content`。两个旧名称由 DeepSeek 路由到同一 Flash 模型。[前缀接口](https://api-docs.deepseek.com/api/create-chat-completion/) · [模型列表](https://api-docs.deepseek.com/quick_start/pricing/)

发给模型的历史上下文最多 200 条消息，用户正文累计最多 240 KiB，助手正文累计最多 4 MiB（均按 UTF-8 字节）。历史思考不计入上下文。续写使用的当前回复前缀受单条助手回复的正文与思考合计上限约束。

模型没有仅思考续写能力，或上游明确拒绝思考前缀时，保留原思考和结束原因，历史省略 `continue_from`，可对原问题重新生成。明确拒绝使用错误码 `reasoning_prefix_unsupported`。连接失败和临时上游错误保留已保存内容及 `continue_from`，可用新的 `request_id` 继续生成。

聊天请求的 request_id 为 1–80 位字母、数字、下划线或连字符。相同对话内同一 request_id 和相同问题只启动一次生成，内容不同时返回 409。已完成的重试返回已保存的回复；生成中的重试返回 409。失败或中断后重新生成使用新的 request_id。每个对话同时最多生成一条回复，不跨模型调用持有事务。

主动停止请求须到达处理该生成的应用实例。账号、对话或请求标识不匹配，以及该任务已结束时，接口返回 404。历史状态为 `interrupted`，主动停止和客户端连接断开分别记录“生成已停止。”和“客户端连接已断开，生成已中断。”。浏览器最多等待停止请求 400ms，随后中止聊天连接。

流式请求获得模型队列名额后立即返回 `200` 和 SSE 注释 `: connected`。队列满时返回 JSON `503`。SSE 事件顺序为 `meta`、`delta` / `reasoning_delta`（text）、`done`（finish_reason、truncated）。`meta`、`done` 和普通 JSON 均包含 `conversation_id`、`user_message_id`、`assistant_message_id` 以及原始用户消息的发送时间 `user_created_at`（Unix 毫秒）。历史、消息分页、上下文和回复分支接口返回的每条消息包含 `created_at`（Unix 毫秒）。首段正文或思考保存后才推送。失败以 `error` 结束。上游因长度上限结束且没有正文或正文只有空白时，已收到的思考和 `finish_reason=length` 保存在历史中。`done` 只在最终回复提交 MySQL 成功后发送。普通 JSON 还包含 reply、reasoning、finish_reason。续写的实时 SSE 只发送新增片段。已完成续写的幂等回放在 `meta` 中标记 `snapshot: true`，随后的增量合起来是该请求保存的完整快照。普通 JSON 始终返回当次请求的完整快照。重新生成在成功前保留原回答。中断或失败的新增分支仍可通过消息接口查询。

原始 SSE 流、单条上游 SSE 事件、解包后的正文与思考合计大小分别计量。正文与思考合计上限为 4 MiB（UTF-8 字节）。上游流超出任一上限时发送 `error`，其 `code` 为 `generation_failed`，`error` 文本说明具体上限。历史保留已接收的合规增量，回复状态为 `failed`。

上游因对话超出模型上下文窗口而拒绝请求（400 或 422，错误码为 `context_length_exceeded`，或说明含 context length / context window / prompt is too long）时，SSE `error` 事件和普通 JSON 错误的 `code` 均为 `context_length_exceeded`，回复状态为 `failed`，提示缩短本次输入或新建对话。下次构建上下文时，空的失败回复连同对应的用户输入一起跳过；只要其余历史仍在模型上下文内，在原对话发送更短的输入即可继续。超限由累积历史造成时只能新建对话。上游或代理返回 413 只说明请求体超过其字节上限，`code` 为 `generation_failed`，提示缩短输入。主动停止或客户端断开后回复状态为 `interrupted`，`code` 为 `generation_failed`，不报告停止前收到的上游错误码。

上游流式调用超时时，SSE 的 `error` 事件以 `code` 标明原因。连接超时为 `upstream_connect_timeout`，等待上游响应体超出空闲时限为 `upstream_idle_timeout`，达到单次调用总时限为 `upstream_timeout`。历史保存超时前已收到的正文、思考、已知结束原因和错误说明。

进度约每 250ms 或累计 32KiB 保存一次；生成标识区分同一回复上的每次调用，递增 sequence 防止写入顺序颠倒。生成租约默认 5 分钟（可通过 `server.generation_lease_ms` 调整），在排队与生成活跃期间定期续期，进度保存时也会续期；进程崩溃后过期的占位在读取或新请求时标为中断，旧生成不能提交覆盖新生成。进程退出或崩溃后，已提交内容保留。历史列表使用游标，期间有更新的会话可能移到更靠前位置，客户端按 ID 去重。

conversation 同时返回 current_message_id 和 active_message_id；重新生成期间前者保留原回答，后者标识生成任务，客户端据此禁用同一会话的并发发送并轮询刷新。

`GET /api/conversation` 和 `POST /api/conversation/select` 返回的已结束生成的助手消息包含 `versions`：`index`（从 1 开始）、`total`、`previous_id`、`next_id`（边界为 null）。版本按消息 ID 升序排列，同一个用户问题的已完成、已中断和失败回复均可浏览；正在生成的版本结束后才计入。单个版本不显示切换控件。

切换版本只更新当前分支，不删除消息、不调用模型。目标回复必须属于当前用户的指定对话；生成期间返回 409。选中回复已有续聊时，沿每层最新子消息恢复后续对话；选择结果保存到 MySQL，刷新和重新打开后继续使用该分支，后续提问以该分支作为上下文。
