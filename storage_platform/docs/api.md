# 初版 HTTP API 契约

本文件是 [store-design.md](store-design.md) §7（兼容层）的可实现细化，是 SDK、测试与服务端实现的共同依据。
API 语义与存储实现无关：路径、状态码、鉴权头、分页与幂等语义由分布式引擎提供。
所有路径前缀 `/v1`，JSON 使用 UTF-8；错误结构统一为：

```json
{"error": {"code": "version_conflict", "message": "定位用描述", "request_id": "..."}}
```

命令行调用方式见[平台 CLI 手册](cli.md)。

## 通用约定

**认证。** 浏览器使用会话 Cookie，Cookie 会话的写请求（POST/PUT/DELETE）须带
`X-CSRF-Token`；程序客户端与 Worker 使用 `Authorization: Bearer <session_token>`
（不需要 CSRF）。登录、会话与项目选择见下节。本文“具有写/读权限的会话”指当前项目授权
`can_write=true`/任意授权的用户会话；旧项目 Token 仅作为过渡期兼容（见下节）。

**请求体规则。** 路由层按路由声明的 body 模式处理：所有声明为缓冲 JSON 的路由（全部 POST，以及
`PUT manifest`、`PUT annotation-labels`、`PUT draft`、`DELETE …/claim`）要求**非空** JSON 正文，
没有业务字段时发 `{}`，空正文返回 400 `invalid_request`；`GET`/`HEAD`/`DELETE version` 等
不接受正文的路由带正文同样返回 400 `invalid_request`。不支持 `Transfer-Encoding`，须带
`Content-Length`。JSON 正文上限 `MAX_JSON_BYTES`（默认 8 MiB），超限 413 `request_too_large`。

**幂等。** 下列端点**必须**带 `Idempotency-Key`（1–128 个可打印 ASCII 字符），缺失或非法返回
400 `invalid_request`：`POST /v1/uploads`、`POST /v1/packages`、`POST /v1/packages/{id}/versions`、
`POST …/versions/{version}/publish`、`POST /v1/conversions`、`POST …/annotation/prepare`、
`POST …/annotation/episodes/{episode}/submit`。其余写接口不要求该头。

幂等键按**操作 + 资源**分域：在不同端点或资源上复用同一个 key 不会互相回放结果，
因此每个逻辑操作应使用独立的 key（同一端点内，key 的粒度由客户端决定）。同键同内容
重放返回原结果（含首次的状态码与响应体）；同键不同内容返回 409 `idempotency_conflict`。

幂等记录保留 `IDEMPOTENCY_TTL_SECONDS`（默认 7 天，范围 1–315360000），到期后由维护循环
经 Raft 回收，避免客户端自选的键永久占用状态机；记录存在期间重放始终返回原结果。
**清单一节是例外（2026-11-10 整改起）**：`POST /v1/training/snapshots` 的创建编号同时写入
独立身份记录（`training/snapshot-id/…`，不随幂等 TTL 回收）。缓存回收后同键重发不再
被当作首次创建，而是按 [清单身份保护](#清单身份保护与幂等-ttl2026-11-10) 返回
409 `snapshot_exists` / 410 `snapshot_purged` / 409 `idempotency_conflict`；记录存在期间
仍回放首次创建响应（历史响应，当前状态经 GET 确认）。

> 实现现状(2026-10-08)：上述所有要求幂等键的端点均在状态机内比较业务输入指纹；同键同内容回放原结果，同键异内容返回 `409 idempotency_conflict`。

**X-Request-ID。** 客户端可自带 `X-Request-ID`（1–64 个可打印 ASCII 字符，非法则忽略），
否则由服务端生成；路由层处理的每个响应（含错误）都回显该头。CORS 预检的 204、请求头过大的
431 以及请求行/头解析失败的原始响应不带该头。

**分页。** 所有 `limit` 参数统一为 1–200 的整数，越界或非数字返回 400 `invalid_request`；
`cursor` 是不透明值，原样回传；非法游标返回 400 `invalid_request`。`next_cursor` 只在还有
后续数据时非 null，客户端以 `next_cursor == null` 终止。审核历史（`GET …/reviews`）按
**已消费记录**推进：本页未返回的合法记录不会被越过（下一页仍会返回），正文损坏的记录
会被计数并越过，避免损坏键把游标钉死；预算内全是损坏正文但仍有后续数据时允许返回空
`items` 配合继续推进的 `next_cursor`。

**路径。** 路径段允许百分号编码的普通字符（空格、Unicode 等）：服务端**先解码、再匹配**
路由段，因此动态段（如标注预览的 `{camera_key}`）的取值可以含空格或中文，客户端按 URI 编码
发送即可。改变路由段结构或无法安全归属的写法一律 400 `invalid_request`（与请求行/头解析失败
同一处的原始响应，不带 `X-Request-ID`）：编码的斜杠/反斜杠（`%2F`/`%5C`，出现在任何位置即
拒绝）、解码后为 `.`/`..` 的段、非法百分号编码（`%` 后不足两位或非十六进制）、控制字符
（含 DEL）、反斜杠、`?`/`#`、非法 UTF-8、空段（`//`）。路径必须以 `/` 开头；单个尾斜杠按
规范化去掉（`/v1/packages/` 与 `/v1/packages` 同义），`//` 一律拒绝。客户端**不得**用编码
斜杠表达路径层级：`%2F` 不会被当作段分隔符，而是直接返回 400——需要分隔层级时用字面 `/`。

**查询串。** 同名查询参数重复出现时，取值端点取**第一个**出现的值（如
`?limit=10&limit=20` 取 `10`），既有调用依赖该规则。空段被忽略，百分号解码失败返回
400 `invalid_request`。服务端先按原始第一个 `?` 拆分 path/query，再只对 path 做路径级
安全检查；query 保留原始编码并由参数语义解码**一次**。因此 `%2F`/`%2f`、`%5C`/`%5c`
在 query 中是普通数据（列表游标本身通常含 `/`，客户端用 `params`/`URLSearchParams` 编码
即可翻页），只有出现在**路径**中才返回 400；`%252F` 只解码为字面 `%2F`，不做第二次解码。

**响应头。** `Date` 采用 HTTP 的 IMF-fixdate 格式（RFC 9110 §10.2.2）：
`Wed, 14 Oct 2026 00:00:00 GMT`，周/月名为固定英文缩写、时区固定 `GMT`，不随进程
locale 变化，也不是 RFC 3339。`Retry-After` 等其它时间头沿用各族既有约定。

## 账号登录与会话

账号会话的完整设计见 [ui-username-password-auth-design.md](ui-username-password-auth-design.md)。
本节的路径、状态码与语义由 SDK、Worker 与 Web UI 共同依赖。

**凭据形式（见 ui-username-password-auth-design.md §2 切换规则）：** 浏览器用 Cookie
（由 `/v1/auth/login` 设置，JS 不可读）：

```
Set-Cookie: <WEB_AUTH_COOKIE_NAME，默认 sp_web_session>=<会话值>; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=<WEB_SESSION_ABSOLUTE_SECONDS，默认 28800>
```

`WEB_AUTH_COOKIE_NAME` 允许显式配置成 `__Host-<后缀>`（后缀 `[A-Za-z0-9_]{1,32}`）：该前缀由
浏览器强制 host-only + `Path=/` + `Secure`，同站子域无法种同名 Cookie。设置与清除始终是
`Secure; HttpOnly; Path=/; SameSite=Strict` 且不带 `Domain`。**切换名称后旧 Cookie 不再认证**
（必须重新登录），服务端不接受两个名称并存。解析时同名 Cookie 出现两次返回 401
`unauthorized`（不取第一个或最后一个，也不回退 Bearer 绕过），未知 Cookie 名可忽略。

程序客户端 用 `Authorization: Bearer <session_token>`。`/v1/*` 业务接口只接受
用户会话；旧项目 Token 仅在 `AUTH_LEGACY_TOKEN_MODE=shadow` 的切换窗口内可用并附
`Deprecation`/`Sunset` 响应头，默认的 `reject` 模式下旧项目 Token 返回 401
`legacy_token_disabled`。会话空闲超过 `WEB_SESSION_IDLE_SECONDS`（默认 1800）或达到绝对
过期时间返回 401 `session_expired`。升级前写入的浏览器会话（`absolute_expires_ms=0`）
按 `created_at + WEB_SESSION_ABSOLUTE_SECONDS` 补界；缺创建时间等无法判定时按已过期
处理，这类旧会话可能需要重新登录。

> `reject` 模式下：确认是旧项目 Token 的请求返回 401 `legacy_token_disabled` 并计入
> `sp_auth_legacy_token_requests_total`；其他无效/已吊销 Bearer 一律 401 `unauthorized`，不计数。
> shadow 窗口的 `Sunset` 头由 `AUTH_LEGACY_SUNSET` 配置（默认 `Wed, 30 Jun 2027 23:59:59 GMT`）。
> 两个头在**最终响应整理阶段**附着：认证成功的旧 Token 请求即使业务处理报错（4xx/5xx），
> 响应仍带这两头；认证未成功（例如随机 Bearer 的 401）不带。
**同一请求不得同时使用 Cookie 与程序会话**：两者都携带且指向不同用户/项目时返回
401 `auth_ambiguous`。Cookie 会话的全部非安全方法（POST/PUT/DELETE）必须带
`X-CSRF-Token`，缺失或错误均为 403 `csrf_failed`；程序会话不需要。

### POST /v1/auth/login

请求（`client` ∈ `browser` | `program`，必填）：

```json
{"username":"alice","password":"<password>","client":"browser"}
```

`Content-Type` 应为 `application/json`（服务端不强制）。正文 ≤ 16 KiB，超出返回 413
`request_too_large`；字段只能是 `username`/`password`/`client`，`username` ≤ 256 字节、
`password` ≤ 1024 字节，字段缺失、类型错误或超长返回 400 `invalid_request`。成功 200：

```json
{"user":{"id":"<32hex>","username":"alice","display_name":"Alice","admin":false},
 "projects":[{"project_id":"<32hex>","name":"capture","can_write":true}],
 "current_project_id":null,"csrf_token":"<64hex>","expires_at":"2026-09-28T12:00:00Z"}
```

`browser` 响应设置会话 Cookie（正文不含会话值）；`program` 不设置 Cookie，响应增加
`session_token`（128 hex），其绝对有效期为 `WEB_PROGRAM_SESSION_SECONDS`（默认 3600）。
用户不存在、密码错误、禁用、锁定统一返回 401 `invalid_credentials`，消息不区分原因；
**锁定的 401 与不存在的用户完全一致（状态、code、消息、响应头都不区分，且不带
`Retry-After`）**，不泄漏存在性或剩余锁定时间（§8）。登录 IP/用户名限流返回 429 `rate_limited`（不带 `Retry-After`）；无法记录登录尝试，或
登录成功后的状态清理未提交时，返回 503 `service_unavailable`（fail-closed，不建立会话）。

### GET /v1/auth/session

要求会话 Cookie 或 `Authorization: Bearer <program_session>`（只读，不要求 CSRF）。返回与登录相同的字段（不含 `session_token`），并重新签发 `csrf_token`。

### POST /v1/auth/project

浏览器会话需 Cookie + `X-CSRF-Token`；程序会话用 Bearer 即可选定其工作项目。请求 `{"project_id":"<32hex>"}`
（≤ 4 KiB）。项目不存在或用户无权访问统一返回 404 `not_found`。成功 200：

```json
{"current_project_id":"<32hex>","can_write":true,
 "projects":[{"project_id":"<32hex>","name":"capture","can_write":true}],
 "csrf_token":"<64hex>"}
```

切换成功会重新签发 `csrf_token`：会话只保存最新一个 CSRF 摘要，重新签发后旧令牌立即失效
（`GET /v1/auth/session` 同样会重新签发），客户端以最新返回值为准。

### 浏览器请求项目与用户绑定

浏览器文件传输直接携带登录 Cookie（`credentials: include`），写请求同样要求 CSRF，
不签发独立传输凭据。**业务请求与传输请求都对每个请求携带** `X-Project-ID: <project_id>`
与 `X-User-ID: <user_id>`，取值为本页当前项目与本页登录用户（业务客户端在取值为空时
省略该头；传输请求在作业提交时固定二者）：
`X-Project-ID` 指定本次请求的项目，仅 Cookie 浏览器会话使用，程序会话继续使用已选项目；
引擎逐次校验该项目授权，未授权或不存在统一返回 404 `not_found`，只读项目的写请求返回
403 `forbidden`。此头**只影响本次请求**，不修改会话当前项目，任务不受其它页面切换项目影响。
`X-User-ID` 与当前登录用户比较，不一致返回 403 `forbidden`，防止其它标签页重新登录后
继续用本页操作。
401 终止传输；403 `csrf_failed` 后刷新登录会话供用户重试，原请求不自动重放。

### POST /v1/auth/logout

浏览器会话（Cookie + CSRF）或程序会话值（Bearer，不需要 CSRF），请求体 `{}`。撤销当前会话，
返回 204；浏览器同时收到同名 Cookie 的 `Max-Age=0`。**已撤销（已登出）或无效的会话再次登出
返回 401 `unauthorized`，已过期的会话返回 401 `session_expired`**，登出因此不是幂等的。

**业务接口的会话映射：** 认证成功后按会话的当前项目与会话类别填充请求上下文。
没有当前项目且未指定请求项目的会话访问 `/v1/*` 业务接口返回 403 `project_required`（不自动选择第一个项目）；
会话管理端点（session/project/logout）不要求当前项目。

## 管理接口

在线管理入口（评审方案 §5.9.3/§5.9.4）：运行期从任意节点经管理员会话提交 Raft 命令，
覆盖建项目、令牌签发与吊销、用户创建与禁用、授权管理与撤销会话。停机 `bootstrap-*` 队列
保留给首次初始化与无人能登录时的应急；日常吊销与禁用走本节的在线接口。

**鉴权。** 路径前缀 `/v1/admin/*`，只接受**有效管理员用户会话**：浏览器 Cookie 或程序
`Authorization: Bearer <program_session>`。**不接受旧项目令牌**（返回 401 `unauthorized`）。
无会话 401 `unauthorized`；有效会话但用户不是管理员 403 `forbidden`。Cookie 会话的全部
写请求（POST/PUT/PATCH/DELETE）必须带 `X-CSRF-Token`，缺失或错误 403 `csrf_failed`。
管理端点**不要求**当前项目。以上是网关初判；状态机 apply 会按会话携带的操作者再核验
**当前**用户仍为管理员、未禁用、会话未撤销且未过期（用命令携带的时间戳），因此
"检查后被禁用/撤销"的竞态也在 apply 收口。

**幂等。** 所有管理写请求（POST/PUT/PATCH/DELETE）**必须**带 `Idempotency-Key`
（1–128 个可打印 ASCII，缺失或非法 400 `invalid_request`）。作用域为**操作者 + 方法 +
规范化资源**；网关据此与幂等键确定性映射为 `admin_op_id`。同键同请求（同一规范化请求
指纹）回放首次结果（含首次状态码与响应体）；同键异请求返回 409 `idempotency_conflict`，
且不改变任何状态。管理去重记录 `adminop/` **不自动过期**（停机队列可能超过七天重试）。

**操作者与来源。** 操作者用户 ID、会话摘要与来源都由受信入口从已解析会话构造，
**不取客户端自报字段**；来源固定为 `online`，HTTP 不能提交 `offline_queue` 来源。

**令牌明文。** `POST /v1/admin/tokens` 的明文由客户端经 TLS 请求体提供，服务端只把
SHA-256 摘要与非敏感元数据（`project_id`/`can_write`/`issued_at`）写入 Raft，响应返回
摘要；客户端持有原明文。明文绝不进入命令、`adminop/`、审计或日志。

**审计。** 成功与确定性业务失败都写 `admin_audit/<admin_op_id>`：操作者、来源、动作、
目标、时间与结果码；禁止令牌明文、口令与会话明文。被网关初判拒绝的请求走既有安全日志，
不写 Raft 业务审计。**两个例外**：(1) 同一 `admin_op_id` 携带不同请求指纹的幂等冲突
（409 `idempotency_conflict`）**不覆盖首次审计**，并另写不可变的
`admin_audit_conflict/<admin_op_id>/<request_fingerprint>`，记录冲突指纹、时间与结果码；
这样保留每次冲突的取证而不破坏首次结果不可变与同键重放缓存；(2) 缺少 `admin_op_id` 的
命令无法定位审计键，直接 400 `invalid_request` 且不落审计。

**不可恢复情形。** 禁用自己最后一个管理员由 apply 明确拒绝（409
`cannot_disable_last_admin`）；应急离线队列可恢复管理员。

**分页。** 列表端点 `limit` 为 1–200（默认 50，越界 400），`cursor` 为不透明值原样回传
（非法 400）；响应为 `{"items": [...], "next_cursor": "<opaque>|null"}`。

### GET /v1/admin/projects

列出项目。响应 200：`{"items":[{"project_id":"<32hex>","name":"..."}],"next_cursor":null}`。

### POST /v1/admin/projects

创建项目。必须带 `Idempotency-Key`。请求体 `{"name":"<1..256B>","project_id":"<32hex，可选>"}`；
`name` 缺失或超长 400 `invalid_request`；`project_id` 缺省时由服务端按 `admin_op_id`
确定性派生（同键重试得到同一 ID）。成功 201：`{"project_id":"<32hex>","name":"..."}`。
同键同请求回放同一结果；同键异请求 409 `idempotency_conflict`。

### GET /v1/admin/tokens

列出令牌摘要与状态。查询参数 `project_id`（必填）、`limit`、`cursor`。响应 200：
`{"items":[{"digest":"<64hex>","project_id":"<32hex>","can_write":true,
"issued_at_ms":<int>,"revoked":false}],"next_cursor":null}`。**不返回明文**。

### POST /v1/admin/tokens

签发令牌。必须带 `Idempotency-Key`。请求体
`{"project_id":"<32hex>","token":"<64 位小写十六进制>","can_write":<bool，默认 true>}`。成功 201：
`{"digest":"<64hex>","project_id":"<32hex>","can_write":<bool>}`（只回摘要）。
项目不存在 404 `not_found`。明文只用于计算摘要，不落任何持久化载体。
明文形态与 `randomToken()` 一致：32 字节随机数的 64 位小写十六进制（`[0-9a-f]{64}`），
客户端自选明文时必须按此形态生成。服务端**强制校验**该形状：缺失、空串、非
`[0-9a-f]{64}`（含大写十六进制、短于/长于 64 位、任何非 hex 字符）一律返回
400 `invalid_request`，且不写 `adminop/` 与业务记录。鉴权路径仍兼容存量的 hex 令牌
（不强制 64 位），以便升级前的旧令牌继续可用。

### DELETE /v1/admin/tokens/{digest}

吊销单个令牌（幂等，记录不存在也算成功）。成功 200：`{"digest":"<64hex>","revoked":true}`。
吊销后该令牌在下一次读请求即被拒（401 `unauthorized`）。

### POST /v1/admin/tokens/revoke-all

吊销项目全部令牌。必须带 `Idempotency-Key`。请求体 `{"project_id":"<32hex>"}`。
用项目级撤销水位（一条有界命令）失效整族令牌。成功 200：
`{"project_id":"<32hex>","revoked":"all"}`。

### GET /v1/admin/users

列出用户与状态。分页参数同前。响应 200：
`{"items":[{"user_id":"<32hex>","username":"...","display_name":"...","disabled":false,
"admin":false}],"next_cursor":null}`。**不返回口令哈希**。

### POST /v1/admin/users

创建用户。必须带 `Idempotency-Key`。请求体
`{"username":"<4..64 标量值>","password":"<12..128 标量值>","display_name":"<可选>",
"admin":<bool，默认 false>}`。用户名已存在 409 `username_exists`；用户名/口令不合规
400 `invalid_request`；服务端未编译 Argon2id 503 `service_unavailable`。成功 201：
`{"user_id":"<32hex>","username":"...","display_name":"...","admin":<bool>}`。
口令只在服务端哈希（确定性盐，使同键重试得到同一命令指纹），不进入命令明文。

### PATCH /v1/admin/users/{id}

设置 `disabled`。必须带 `Idempotency-Key`。请求体 `{"disabled":<bool>}`（字段缺失或非
布尔 400 `invalid_request`）。用户不存在 404 `not_found`。禁用会**同一批次**推进该用户的
会话撤销水位，既有会话立即失效。成功后禁用自己最后一个管理员、且无其它启用管理员时
返回 409 `cannot_disable_last_admin`。成功 200：`{"user_id":"<32hex>","disabled":<bool>}`。

### PUT /v1/admin/users/{id}/projects/{pid}

授予或更新项目权限。必须带 `Idempotency-Key`。请求体 `{"can_write":<bool，默认 false>}`。
用户或项目不存在 404 `not_found`。成功 200：
`{"user_id":"<32hex>","project_id":"<32hex>","can_write":<bool>}`。

### DELETE /v1/admin/users/{id}/projects/{pid}

删除项目授权（**删除**授权键，读权限一并消失；不是把 `can_write` 置 false）。
必须带 `Idempotency-Key`。成功 200：
`{"user_id":"<32hex>","project_id":"<32hex>","revoked":true}`（删除不存在的授权也成功）。

### POST /v1/admin/users/{id}/revoke-sessions

原子撤销用户全部会话。必须带 `Idempotency-Key`。请求体 `{}`。用会话撤销水位（一条有界
命令）失效该用户全部既有会话。成功 200：`{"user_id":"<32hex>","revoked_sessions":"all"}`，
既有会话在下一次请求即被拒（401）。

### GET /v1/admin/features

查询复制功能标记状态（管理员会话；只读，**不要求** `Idempotency-Key`）。响应 200：

```json
{"safe_blob_gc": {"enabled": false},
 "chunkref_index": {"enabled": false, "backfill_complete": false},
 "conversion_cancel_resolution": {"enabled": false},
 "resumable_upload_assembly": {"enabled": false},
 "admin_result_v1": {"enabled": false, "activated_at_ms": 0,
                     "prior_failures_recorded": false},
 "credential_order_v1": {"enabled": false,
                         "impact": {"tokens_total": 0, "tokens_requiring_reissue": 0,
                                    "sessions_total": 0, "sessions_requiring_reauth": 0,
                                    "projects_with_legacy_token_water": 0,
                                    "users_with_legacy_session_water": 0}}}
```

- `resumable_upload_assembly`：装配所有权（epoch / 租约 / 总期限）语义的复制边界。未启用时
  上传装配走历史路径（无代次的 `begin_assemble` / `complete_upload`）；启用后只有带代次的
  装配命令能推进状态，无代次的旧装配命令被 apply 拒绝（见"装配所有权与完成语义"）。

- `enabled`：该标记是否已由启用命令写入状态机。**键缺失即 `false`**（旧快照、全新库都落在
  保守方向）：标记读不出来永远不会被当成"已启用"，功能失效方向是多做全量复核而不是误用未就绪
  的状态。
- `backfill_complete`：**只有** `chunkref_index` 有。它是从属字段，只由节点上的回填审计任务在
  完整对账后推进；启用动作原样保留它，绝不代为置位。其余两个标记没有从属字段。
- `activated_at_ms` / `prior_failures_recorded`：**只有** `admin_result_v1` 有。前者是该复制边界
  的建立时刻（重复启用不移动它），后者恒为 `false` 且不可改写——它如实表示**边界之前**的确定性
  失败与审计从未落盘，旧失败键不享有"首结果"保证；无法补造过去未记录的失败，任何激活都不得声称
  已补上这一段历史。
- `impact`：**只有** `credential_order_v1` 有，且**启用前就能读到**（运维据此安排重新签发与
  重新登录）。未启用时撤销按旧墙钟水位裁决（`issued_at` / `created_at` 不晚于 `revoked_at_ms`
  即失效）；启用后改按 Raft 顺序索引水位裁决，旧墙钟水位只用于辨认 legacy 范围。字段全部是
  **计数**：
  - `tokens_total` / `sessions_total`：当前令牌 / 会话记录总数（本节点已应用状态机的口径）；
  - `tokens_requiring_reissue`：启用后**必须重新签发**的令牌数（所属项目有旧墙钟水位且该令牌
    没有顺序索引——保守迁移，避免旧水位失效后反而复活旧令牌）；
  - `sessions_requiring_reauth`：启用后**必须重新登录**的会话数（同上，按用户维度）。

  报告**只含计数**：不含令牌摘要、用户/项目标识、会话摘要或任何凭据正文——影响报告不得反过来
  成为新的泄漏面。`GET` 里的 `impact` 是本节点当前状态；启用响应里的 `impact` 是**提交之前**
  计算的目标数量（命令真正 apply 前状态可能已变，两者都只用于评估规模）。
- 字段名与停机 CLI（`sp-admin feature status` 的行名、`bootstrap-*` 的键名）同名，便于对账。
- 响应**只含标记状态**：不含操作者、会话、令牌或任何摘要。
- 元数据未追上 Leader 时 503 `database_unavailable`——绝不用 Follower 的陈旧视图冒充标记状态。

### POST /v1/admin/features/safe-blob-gc

### POST /v1/admin/features/chunkref-index

### POST /v1/admin/features/conversion-cancel-resolution

### POST /v1/admin/features/admin-result-v1

### POST /v1/admin/features/resumable-upload-assembly

### POST /v1/admin/features/credential-order-v1

启用对应的复制功能标记。六个端点同构，仅标记与提交门控版本不同：

| 端点 | 标记 | 请求体 | 提交门控 cv |
| --- | --- | --- | ---: |
| `POST /v1/admin/features/safe-blob-gc` | `safe_blob_gc` | `{}` | 3 |
| `POST /v1/admin/features/chunkref-index` | `chunkref_index` | `{}` | 2 |
| `POST /v1/admin/features/conversion-cancel-resolution` | `conversion_cancel_resolution` | `{}` | 3 |
| `POST /v1/admin/features/admin-result-v1` | `admin_result_v1` | `{}` | 3 |
| `POST /v1/admin/features/resumable-upload-assembly` | `resumable_upload_assembly` | `{}` | 3 |
| `POST /v1/admin/features/credential-order-v1` | `credential_order_v1` | `{}` | 3 |

**只允许启用。** 请求体被忽略（发 `{}` 即可）——本入口唯一的语义是启用；撤销标记会让已写入
cv=3 的集群失去新判据，属回滚流程，不提供在线撤销原语。必须带 `Idempotency-Key`；网关据此与
幂等键确定性映射为 `admin_op_id`。同键同请求回放首次结果（含首次状态码与响应体，即使首次是
业务失败也回放同一失败码）；同键异请求 409 `idempotency_conflict`，且不改变任何状态。

两个端点的响应带额外字段：

- `admin-result-v1`：启用成功后响应体除 `enabled` / `already_enabled` / `activated_at_ms`
  外，还带 `prior_failures_recorded: false` 与 `history_gap: "prior_failures_unrecorded"`——
  把"边界之前的历史失败没有落盘"这个缺口**显式**交给调用方，而不是让运维以为启用后旧失败键也有了
  首结果保证；
- `credential-order-v1`：响应体带 `impact`（字段与 `GET /v1/admin/features` 的
  `credential_order_v1.impact` 完全一致，纯计数、不含 id/摘要/正文），是**提交之前**计算的目标
  数量。

**启用后禁止旧版原地降级。** `credential_order_v1` 启用后，撤销判定改按 Raft 顺序索引水位；
把二进制原地降级到不支持该 cv=3 命令的旧版本会让旧墙钟水位重新成为判据（已按顺序语义失效的凭据
可能复活、已写入的顺序索引被忽略）。apply 侧对超出自身支持版本的命令 fail-stop 是第二道防线，
但降级本身没有安全路径：回滚必须按 `docs/distributed-operations.md` 的回滚流程整体进行，不得
原地换二进制。

命令经 Raft 提交；apply 内按命令携带的操作者复核**当前**管理员身份与会话有效性，按
`admin_op_id` 去重，并把标记写入与 `admin_audit/<admin_op_id>` 审计放**同一 WriteBatch**——
不存在"审计没写成但标记已生效"的中间状态。审计只记操作者、来源、动作（op 名）、目标
（`feature/<标记名>`）、时间与结果码，不含会话摘要等凭据。

成功 200 的响应体以 **apply 结果**为准（**不回读**本节点的本地状态机：请求可能落在 Follower 上、
转发给 Leader 后本节点施加同一条命令要再晚一刻，回读会给出"尚未启用"的陈旧状态）：

```jsonl
{"safe_blob_gc": {"enabled": true, "already_enabled": false}}
{"chunkref_index": {"enabled": true, "backfill_complete": false, "already_enabled": false}}
{"conversion_cancel_resolution": {"enabled": true, "already_enabled": false}}
{"credential_order_v1": {"enabled": true, "already_enabled": false,
                         "impact": {"tokens_total": 0, "tokens_requiring_reissue": 0,
                                    "sessions_total": 0, "sessions_requiring_reauth": 0,
                                    "projects_with_legacy_token_water": 0,
                                    "users_with_legacy_session_water": 0}}}
```

`already_enabled=true` 表示该标记此前已启用：重复启用是幂等的，不额外写键，也不回退
`backfill_complete`。

**门控拒绝（fail-closed）。** 每个标记登记了**字面**的最低命令版本（上表 cv 列，不随二进制最高
支持版本漂移）。提交侧要求集群中明确支持该 cv 的成员构成多数派；凑不齐时命令**不进入 Raft**，
返回 503 `cluster_version_too_old`，标记与其它状态保持原样（可退避重试）。这是"只有全集群具备
该能力后才建立复制边界"的第一道防线；apply 侧对超出自身支持版本的命令 fail-stop 是第二道。

状态码：

| 状态 | code | 条件 |
| ---: | --- | --- |
| 200 | — | 已提交并 applied（`already_enabled` 区分是否首次） |
| 400 | `invalid_request` | 缺少或非法 `Idempotency-Key`；请求体不是合法 JSON |
| 401 | `unauthorized` | 无会话，或使用旧项目令牌（管理端点不接受） |
| 403 | `forbidden` | 有效会话但用户不是管理员（apply 内还会再核验当前权限） |
| 403 | `csrf_failed` | Cookie 会话缺少或错误的 `X-CSRF-Token` |
| 409 | `idempotency_conflict` | 同一 `admin_op_id` 携带不同请求指纹 |
| 503 | `cluster_version_too_old` | 门控未满足：明确支持该 cv 的成员凑不齐多数派 |
| 503 | `database_unavailable` | 提交未达多数派、无 Leader、元数据未追上 Leader 或状态机落盘失败 |

## 上传与文件

允许来源的浏览器跨源传输预检支持 `Range`、`If-Range`、`X-Content-SHA256`、`X-Project-ID` 与 `X-User-ID`；
响应暴露 `Content-Length`、`Content-Range`、`ETag`、`X-Content-SHA256`、`Accept-Ranges`、
`Retry-After`、`X-Request-ID`，供恢复、校验和退避使用。生产优先采用同源反向代理。

### GET /v1/uploads/options

需要有效的项目读取权限；支持现有 Cookie+CSRF 会话与令牌认证约定。只读，不创建上传、
不需要 Idempotency-Key。响应 200：`{"part_size": 67108864}`，数值为本接入节点的 PART_SIZE。
上传会话创建/查询返回的 part_size 仍是该会话的权威配置；配置改变或旧会话值不同时，
客户端应按会话值重新分片。旧服务端返回404时可回退到创建会话后的分片摘要流程。
此端点使 Web Worker 在创建上传前单次扫描源字节计算整文件及分片摘要。
工作区新增，尚未执行编译或契约回归；既有上传响应字段不变。

### POST /v1/uploads

需要写权限；必须带 `Idempotency-Key`。请求体：
`{"size": 12345, "sha256": "<64 位小写十六进制>", "filename": "episode_386.mcap"}`。
`filename` **可选**（旧客户端不传或传空串都合法）：它只是列表回显用的展示元数据，
不参与寻址、内容摘要或幂等指纹；最长 255 字节，含控制字符或 `/`、`\` 时返回
400 `invalid_request`。响应 201：

```json
{"upload_id": "<32hex>", "project_id": "<32hex>", "blob_id": "<32hex>", "size": 12345,
 "sha256": "<64hex>", "part_size": 67108864, "state": "OPEN",
 "expires_at": "2026-10-01T00:00:00Z", "created_at": "2026-10-21T05:49:32Z",
 "filename": "episode_386.mcap", "uploaded_by_id": "<user-id|token-fingerprint>",
 "uploaded_by_name": "alice"}
```

`created_at`（创建时刻，RFC3339）与 `filename` 是新增字段；加字段前创建的旧会话在读取时
分别为 `""` 与 `""`，客户端不得据此判定记录损坏。

按声明的 `size` 做容量检查，见下文“容量不足与 507”。

### GET /v1/uploads

项目内上传记录（只读），传输页等前端**只从这里**取“已完成/已提交”的记录，浏览器不再
自行保存完成历史。需要写权限（与 `GET /v1/uploads/{id}` 一致）；项目由会话当前项目或
`X-Project-ID` 确定（服务端逐次校验）。

查询参数：

| 参数 | 说明 |
|---|---|
| `limit` | 1–200，默认 50；非数字/越界 400 `invalid_request` |
| `cursor` | 上一页返回的 `next_cursor`；未知或已不存在的会话 400 `invalid_request` |
| `state` | 可选：`OPEN` / `ASSEMBLING` / `COMPLETE` / `EXPIRED`；缺省不过滤 |

响应 200：

```json
{"items": [{"upload_id": "<32hex>", "blob_id": "<32hex>", "filename": "episode_386.mcap",
            "size": 12345, "sha256": "<64hex>", "state": "COMPLETE",
            "created_at": "2026-10-21T05:49:32Z", "completed_at": "2026-10-21T05:50:12Z",
            "duration_seconds": 40, "uploaded_by_id": "<user-id>",
            "uploaded_by_name": "alice", "package_id": null, "package_version": null,
            "expires_at": "2026-10-28T05:49:32Z"}],
 "next_cursor": null, "total": 4}
```

`total` 仅在 `include_total=1`、无游标且无任何过滤条件时返回项目级包总数；带过滤或翻页时
为 `null`（列表分页本身无法在不全量扫描的情况下给出过滤结果总数）。该字段是 opt-in 的
O(P) 主记录+版本扫描，首页概览使用；普通列表不请求。

排序：按 `created_at` 倒序；加字段前写入的旧会话没有 `created_at`，**排在所有带时刻的
记录之后**，它们之间再按 `expires_at` 倒序（不能把 `expires_at` 与 `created_at` 混排：
`expires_at = created_at + TTL`，混排会让旧记录凭空"晚一个 TTL"）。同一时刻以
`upload_id` 倒序做确定性次序，游标才稳定。

语义与限制：

- `COMPLETE` 会话**不会被过期回收**（`expireStaleUploads` 只处理 `OPEN`/`ASSEMBLING`），
  所以它是“已上传文件”的权威记录；`OPEN`/`ASSEMBLING` 到期后变 `EXPIRED`，记录保留。
- `completed_at` 在完成提交时由 Leader 写入（旧记录为空）；`duration_seconds` 是
  `completed_at - created_at`（任一时间缺失时为 `null`，不臆造耗时）。
- `uploaded_by_id` / `uploaded_by_name` 是创建会话时的认证身份（浏览器/程序会话为用户；
  旧项目令牌为令牌指纹与固定名称“项目令牌”）。它们只用于展示，权限仍按每次请求校验。
- `package_id` / `package_version`：文件**已并入**的数据包（见『Blob 唯一归属』）。
  未归属时两者都是 `null`；已归属的记录只能查看，不能删除，也不能被另一个数据包引用。
- 读取是在本节点已提交状态上按 `upload-session/<project>/` 前缀扫描后内存排序（单项目
  记录数 = 上传次数），不复制第二份索引；规模显著上升时再补 `uploadidx` 二级索引。
- 未认证 401、无写权限 403；项目不存在/无授权按既有 404 语义。

### DELETE /v1/uploads/{upload_id}

删除**尚未并入数据包**的上传记录。需要写权限。

- 成功 200：`{"upload_id": "<32hex>", "blob_id": "<32hex>", "deleted": true}`。
  同一条 apply 移除会话记录、对象记录与它们的分片/块引用索引；块按“无引用”由 GC 回收。
- 文件已并入数据包（存在 `blob-owner`）：409 `blob_owned`（带 `package_id`），只能在
  数据包中删除——上传侧不得从别的包底下抽走文件。
- 会话已不存在：幂等返回 200（`deleted: false`），不报 404。
- 草稿清单若仍引用该 Blob，删除后该草稿的发布会在 Blob 复核处失败（`invalid_manifest`）；
  删除只代表“用户显式放弃这份未归属文件”。

### GET /v1/uploads/{upload_id}

需要写权限（与创建上传一致）。响应 200：

```json
{"upload_id": "<32hex>", "blob_id": "<32hex>", "size": 12345, "sha256": "<64hex>",
 "part_size": 67108864, "state": "OPEN", "expires_at": "...",
 "parts": [{"number": 0, "size": 67108864, "sha256": "<64hex>"}]}
```

`state` ∈ `OPEN` / `ASSEMBLING` / `COMPLETE` / `EXPIRED`。过期返回 410 `upload_expired`。

### 装配所有权与完成语义（B5-R03/R08）

服务端在复制边界 `feature/resumable_upload_assembly` 启用后，装配是**有所有权、有期限**
的状态：`assembly_epoch` 标识当前装配者代次（OPEN 为 0，首次领取分配 1，每次接管递增），
装配者代次与租约由服务端在状态机内裁决。客户端**不需要**也不能自行指定 epoch。

`POST /v1/uploads/{id}/complete` 在边界之后的返回码：

| 状态 | 返回 |
|---|---|
| OPEN 未到期 | 服务端领取装配并完成 → 200（响应同上） |
| OPEN 已到期 | 410 `upload_expired`（会话同时被置 EXPIRED） |
| ASSEMBLING，另一位装配者租约有效 | 409 `assembly_in_progress`（**唯一允许自动重试的 409**，见下） |
| ASSEMBLING，租约失效 | 服务端接管（epoch+1）并重新装配 → 200 或 409 |
| ASSEMBLING，对象已完整提交 | 只补完成 → 200（同一 `blob_id` / `size` / `sha256`） |
| ASSEMBLING，超过总装配期限且对象未提交 | 410 `upload_expired`（会话置 EXPIRED，拒绝后续装配提交） |
| COMPLETE | 幂等 200（**不因原 `expires_at` 已过而变 410**） |
| EXPIRED | 410（不允许回到 ASSEMBLING 或 COMPLETE） |

其它装配码：`assembly_epoch_mismatch`（代次已变更，旧装配者的迟到请求）、
`assembly_lease_expired`（本代租约失效）、`assembly_object_mismatch`（对象与会话不一致）、
`assembly_protocol_required`（复制边界之后无代次的装配命令，客户端应按 503/409 重试并
重新发起 complete）、`assembly_migration_required` / `assembly_time_unknown` /
`upload_expiry_unknown`（旧会话缺可证明的时间字段，需运维显式迁移）。

**客户端重试纪律**：只有 `409 assembly_in_progress` 允许自动重试，且有**截止时间**
（SDK 默认 30 秒，指数退避 + 抖动）。其它 409 是业务冲突，盲目重试只会重复失败；
`401` 交给会话刷新；`410 upload_expired` 是**终态**，不得重试。
续租提交未确认或结果不可判定返回 503 `database_unavailable`，同时停止本次装配；
不能据此断言租约已失效。已确认的代次/租约/终态拒绝保留对应 409/410，
版本与成员拒绝保留 503 `cluster_version_too_old` / `node_not_member`，不进入通用重试。

**不可恢复的整文件校验失败**：首次返回 422 `checksum_mismatch`，服务端同时记录原因并结束
会话（终态）；后续请求返回 410 `upload_expired`，不会无限重复重算。客户端应重新创建
上传会话，而不是重试同一个 `upload_id`。

会话诊断字段（仅边界之后且确有装配状态时出现在 `GET /v1/uploads/{id}` 响应中）：
`assembly_epoch`、`assembly_lease_expires_ms`、`assembly_deadline_ms`、`expire_reason`。


### PUT /v1/uploads/{upload_id}/parts/{number}

请求体为原始字节；必须带 `X-Content-SHA256`（该分片内容的 SHA-256），缺失或格式非法、
分片号越界返回 400 `invalid_request`；分片长度或摘要不符返回 422 `checksum_mismatch`；
会话不处于 `OPEN` 返回 409 `invalid_state`。
响应 200：`{"number": 0, "size": 67108864, "sha256": "<64hex>"}`
同一分片号重复上传且内容相同返回原结果；内容不同返回 409 `part_conflict`。

新分片确认前，块记录、上传进度及会话引用索引通过 `put_upload_part_v2`（cv=8）
在同一状态机批次持久化。首次激活前须确认全部 voter/learner 支持 cv=8；已有明确低版本成员时，新节点拒绝新增分片并返回
503 `cluster_version_too_old`；不会退回存在 GC 窗口的双提交路径。滚动升级期间应暂停新增上传，
待全部成员升级并完成能力确认后恢复。已登记同内容分片的幂等查询不产生新提交。
状态机复核时已到期返回 410 `upload_expired`，到期时间缺失返回 409 `upload_expiry_unknown`。

SDK resume_upload 的 GET 成功不构成后续分片或完成请求的传输租约。上述阶段明确返回
410 upload_expired 时，默认传播错误并保留恢复记录；只有显式设置
b_restart_on_expired=True 才在重新核验本地文件身份后，用不同于旧会话的新幂等键重建
一次。新会话再到期以及其它传输错误仍直接传播，不循环重建或自动重试原到期会话。

### POST /v1/uploads/{upload_id}/complete

空 JSON 对象请求体。响应 200：

```json
{"blob_id": "<32hex>", "size": 12345, "sha256": "<64hex>", "state": "COMPLETE"}
```

缺片返回 409 `invalid_state`；整文件校验失败返回 422 `checksum_mismatch`。
装配进行中（另一代装配者租约仍有效）返回 409 `assembly_in_progress`；超过总装配期限返回
410 `upload_expired`。语义细则见上一节的"装配所有权与完成语义"。

### HEAD / GET /v1/blobs/{blob_id}

需要读权限。响应头：`Content-Length`、`Accept-Ranges: bytes`、`ETag: "<sha256>"`、
`X-Content-SHA256: <sha256>`、`Content-Type: application/octet-stream`。
GET 支持 `Range: bytes=start-end|start-|-suffix`，返回 206 与 `Content-Range`（仅 206 才有）；
不可满足返回 416 并附 `Content-Range: bytes */<size>`。
`If-None-Match` 命中返回 304；`If-Range` 仅接受匹配的强 ETag，否则忽略 Range 返回 200。
HEAD 忽略 Range，头部与 GET 相同但无正文。不存在、不属于当前项目或已被删除的 Blob 一律
404 `not_found`。

### 容量不足与 507

容量不足时系统优先保留读取、拒绝新增写入；读取接口（Blob GET/HEAD、版本与列表查询）保持可用。
会触发 507 `insufficient_storage` 的有 `POST /v1/uploads`（按声明的 `size` 检查）、`POST
…/annotation/prepare`（按源包 `raw` 视频字节数估算预览产物与临时用量），以及分片上传/合并、
副本写入阶段**实际新增字节前**的容量预约检查；可用空间不足、无法读取文件系统容量，或写入后
空闲比例将低于 `MIN_FREE_RATIO`（默认 10%）时拒绝。同一批写入中，若本地或副本因容量被拒导致
未达写门槛，最终返回 507；纯副本不可达（连接失败/超时）返回 503 `database_unavailable`。
后台修复写盘前也做同样检查，但不对应任何 HTTP 端点。容量规划与水位说明见
[distributed-operations.md](distributed-operations.md) §9。

> 批次 5 起：分片上传与合并、副本接收、后台修复写盘前均经 BlobStore/ChunkStore 容量预约，
> 容量不足（含写满）返回 507 `insufficient_storage`，副本不可达返回 503
> `database_unavailable`（`ReplicateChunkResponse.insufficient_storage` 在旧节点缺省 false，
> 未知失败保守按 503）。JSON 请求体溢写到 `<STORAGE_ROOT>/http` 前同样预约，ENOSPC/EDQUOT
> 或预约失败映射 507，其余 I/O 失败 500。

## 数据包与版本

### POST /v1/packages

需要写权限；必须带 `Idempotency-Key`。请求体 `{}`。响应 201：
`{"package_id": "<32hex>", "latest_version": 0, "created_at": "..."}`

### POST /v1/packages/{package_id}/versions

需要写权限；必须带 `Idempotency-Key`。请求体：

```json
{"expected_parent_version": 0, "note": "可选", 
 "source": {"package_id": "<32hex>", "version": 3}}
```

`source` 可省略。响应 201：

```json
{"package_id": "<32hex>", "version": 1, "state": "DRAFT", "expected_parent_version": 0}
```

`expected_parent_version=0` 表示预期第一次发布。非 0 的值在**创建时**必须等于当前发布头，
否则 409 `version_conflict`；0 在创建时不检查。**发布时**（publish）再次要求
`expected_parent_version` 等于当时的发布头，不等则 409 `version_conflict`（见 publish）。
包不存在或不属于当前项目返回 404 `not_found`。

### PUT /v1/packages/{package_id}/versions/{version}/manifest

需要写权限。请求体为完整 Manifest：

```json
{"metadata": {"device": "robot-01", "task": "capture-001",
              "captured_at": "2026-09-24T03:00:00Z",
              "tags": {"scene": "warehouse"}},
 "entries": [{"path": "raw/session.mcap", "role": "raw", "blob_id": "<32hex>"}]}
```

`role` 约定取值为 `raw` / `annotation` / `auxiliary`（发布要求至少一个 `raw`）；服务端
**不校验** `role` 取值。响应 200：`{"package_id": "...", "version": 1, "state": "DRAFT",
"manifest_digest": "<64hex>", "entry_count": 1}`

**路径校验（已启用）**。新收到的完整 Manifest 在写入前由引擎逐条校验 `entries[*].path`
（决策设计 D1，B5-6.1-07）：

- 单路径必须是合法 UTF-8、非空、最多 1024 字节的 POSIX **相对**路径；拒绝绝对路径、结尾
  斜杠、反斜杠、冒号、控制字符（含 DEL）、空路径段以及 `.` / `..` 段。不做 trim、大小写
  折叠、Unicode 归一化、百分号解码或自动修复；合法路径**原样保留**（含中文与大小写差异）。
- 整集合必须无完全重复的文件路径，且不得同时出现"文件"与它的后代文件（例如同一次提交里
  既有 `a` 又有 `a/c`）；冲突检测不依赖排序后是否相邻。
- 校验失败**不写入 Manifest、不更新摘要**，返回上一版本记录的清单不变。

错误：包或版本不存在 404 `not_found`；版本不是草稿 409 `invalid_state`；缺少或非数组的
`entries`、`path` 字段不是字符串 400 `invalid_request`；单路径违反上述规则 400
`invalid_path`；完全重复或文件/后代前缀冲突 422 `invalid_manifest`；条目引用的 Blob 不存在、
不属于本项目、未提交或**已被其他数据包占用** 422 `invalid_manifest`。合法路径与引用检查的顺序是
**先路径、后 Blob 引用**——非法路径的请求不会因为引用缺失被改判成 422。

**Blob 唯一归属**：发布（publish）在状态机内复核每个条目的 `blob-owner` 记录，同一 Blob
只能属于一个数据包（同一数据包的后续版本可继续引用）。**派生包允许携带**：版本 `source`
必须指向本项目实际存在的 PUBLISHED 版本，且该输入版本的 Manifest 包含被携带 Blob
（转换 Worker 的 carry 条目，不复制字节）。允许 A→B→C 多代携带，归属仍留在首次归属包 A；
仅声明归属包 ID、引用不存在/未发布的输入或引用输入清单未携带的 Blob 都不构成授权。
写清单与发布 apply 均检查当前输入；两者之间输入被删除会拒绝发布，不追溯撤销已发布派生包。
未经授权的第三方包冲突返回 409 `blob_owned`（`error.package_id` 指出占用者），
且不写任何 PUBLISHED/归属记录——归属记录与发布状态在同一 WriteBatch 内落盘。
新发布使用 `publish_version_v3`（cv=6），须先升级全体 voter/learner；历史发布日志仍按其
原命令规则重放，不追溯改变历史裁决。升级与回滚见 distributed-operations 的 cv=6 说明。

**历史边界**。校验只作用于**新提交**的 `PUT manifest`：**读取历史版本**、启动时**重放旧日志**
与**恢复快照**都不会追溯拒绝升级前写入的非法路径，也不自动改名或重写历史版本。存量非法清单
仍然读得回；对同一份清单重新 `PUT` 会按新规则被拒绝（需先显式修正）。

存量分布用**停机窗口的只读审计**观测：

```bash
STORAGE_ROOT=<数据目录> storage-server audit-manifests
```

- 必须先停止服务（取与服务同一把实例锁；运行中执行退出码 2）。
- 输出三段 JSON：`meta_state`（扫描到的记录数）、`manifest_paths`（分类计数：
  `versions_with_manifest`、`affected_versions`、`invalid_single_paths`、
  `duplicate_paths`、`prefix_conflicts`、`path_type_errors`、`entries_total` 等）、
  `overall`（`status`/`instance_lock_held`/`exit_code`）。
- **脱敏**：只输出计数与条目数，不含 project_id、package_id、版本号与路径值。
- **只读且不阻断**：不改写任何 Manifest、不做修复，也**不会**因为发现存量非法路径而失败
  （退出码 0 = 扫描完成、2 = 未在停机窗口取得实例锁、1 = 扫描未完成）。其输出不等于
  "可以开始拒绝历史读取"——历史读取/重放/恢复始终不受新校验影响。

### POST /v1/packages/{package_id}/versions/{version}/publish

需要写权限；必须带 `Idempotency-Key`。请求体：`{"manifest_digest": "<64hex>"}`
响应 200：

```json
{"package_id": "<32hex>", "version": 1, "state": "PUBLISHED",
 "latest_version": 1, "published_at": "2026-09-24T03:05:00Z"}
```

错误：包或版本不存在 404 `not_found`；版本非草稿或缺少 Manifest 409 `invalid_state`；
`manifest_digest` 与当前 Manifest 不一致、或发布头已变化（`expected_parent_version` 不再等于
当前发布头）409 `version_conflict`；Manifest 没有 `raw` 条目 422 `invalid_manifest`。

### POST /v1/feedback/episodes/reserve

线上反馈 FULL raw 的复制预留/旧版本接管（cv=25）。只接受绑定目标项目的用户会话，
显式要求 `data.manage`；legacy bearer 在网关拒绝。请求体：

```json
{
  "episode_id": "robot_007/batch-20261014-001/attempt-000003",
  "robot_id": "robot_007",
  "collection_batch_id": "batch-20261014-001",
  "attempt_index": 3,
  "raw_sha256": "<64hex>",
  "size_bytes": 450000000,
  "raw_path": "raw/episode_3.hdf5",
  "transfer_id": "transfer-20261014-001",
  "tags": {
    "kind": "online_feedback_raw",
    "online_feedback_episode_id": "robot_007/batch-20261014-001/attempt-000003",
    "online_feedback_raw_sha256": "<64hex>",
    "transfer_id": "transfer-20261014-001"
  },
  "adopt": {"package_id": "<32hex>", "version": 1, "manifest_digest": "<64hex>"}
}
```

`adopt` 可选，仅用于接管已发布或已写固定清单的 P1 旧包；必须同时具备 Manifest 与
64 位摘要。身份键使用 robot/collection batch/**数值** attempt，`attempt-3` 与
`attempt-000003` 是同一物理尝试。`attempt_index` 为非负整数，episode 后缀只接受 ASCII
数字且至多 18 位（上限 `999999999999999999`）；超出范围拒绝。响应 200/201：

```json
{"episode_id": "...", "state": "reserved", "package_id": "<32hex>", "version": 1,
 "raw_path": "raw/episode_3.hdf5", "raw_sha256": "<64hex>", "size_bytes": 450000000,
 "transfer_id": "transfer-20261014-001", "tags": {"kind": "online_feedback_raw", "...": "..."},
 "manifest_digest": null, "manifest_set": false, "version_state": "DRAFT",
 "claimed": false, "created_at": "2026-10-14T09:01:00Z", "published_at": null}
```

同项目/规范身份/相同 raw SHA-256 与字节数的重复请求返回同一包、版本与规范原始路径
（`claimed=true`，已发布时 `state=published`），与 `--state-dir`、重启和幂等 TTL 无关；
不同字节 409 `feedback_episode_conflict`；预留与版本状态不一致 409 `invalid_state`；
接管清单身份/字节/tags 不匹配 422 `invalid_manifest`；无项目会话写权限 403
`forbidden`。混跑/在途门控原样返回 503 `cluster_version_too_old` /
`predecessor_conf_in_flight`。普通发布仍会复核预留意图并原子写入固定 pin；对预留目标
写第二个不同 Manifest 会被 409 拒绝（精确重放除外）。完整语义见
`docs/online-episode-feedback-design.md` §5.4。

### GET /v1/packages

需要读权限。查询参数：`device`、`task`（精确匹配）、`from`、`to`（采集时间 `[from, to)`，RFC 3339）、
`tags.<key>=<value>`（全部满足）、`limit`（默认 50，1–200，越界返回 400）、`cursor`（不透明游标）、
`include_total=1`（可选；仅在首页且无过滤条件时返回项目级包总数，见下）。

响应 200：

```json
{"items": [{"package_id": "<32hex>", "name": "episode_386", "entry_count": 2,
            "kind": "raw", "source_package_id": null, "source_version": null,
            "version": 2, "latest_version": 2, "device": "robot-01", "task": "capture-001",
            "captured_at": "2026-09-24T03:00:00Z", "tags": {"scene": "warehouse"},
            "published_at": "..."}],
 "next_cursor": null, "total": 4}
```

`total` 仅在 `include_total=1`、无游标且无任何过滤条件时返回项目级**可见包总数**
（至少有一个 PUBLISHED 且带 Manifest 的版本，与列表可见性一致）；带过滤或翻页时为
`null`（列表分页本身无法在不全量扫描的情况下给出过滤结果总数）。该字段是 opt-in 的 O(P)
主记录+版本扫描，首页概览使用；普通列表不请求。

`name` 取命中版本清单里的 `metadata.name`（可选，旧包为空串）；`entry_count` 是命中版本
清单的条目数。`kind`：命中版本没有 `source` 时为 `raw`（原始数据集，由上传文件组装），
有 `source` 时为 `derived`（转换数据集，`source_package_id`/`source_version` 指向输入版本）。结果按 `package_id` 升序排列。每个包只返回**满足全部过滤条件的最高未删除已发布版本**；
`version` 与 `latest_version` 可能不同（最新版本可能已删除或被过滤条件排除）。游标绑定产生它的
过滤条件：换了过滤条件复用旧游标返回 400 `invalid_request`；非法游标同样 400。

### GET /v1/summary

需要读权限。返回当前项目的概览读数：

```json
{"packages_total": 4,
 "conversions": {"QUEUED": 0, "RUNNING": 0, "SUCCEEDED": 8,
                 "FAILED": 2, "CANCELED": 1}}
```

`packages_total` 与列表可见性一致（至少一个 `PUBLISHED` 且带 Manifest 的版本）。
服务端分开缓存：包总数 TTL 5 分钟，转换计数 TTL 15 秒；发布/删除版本会使包总数失效，
创建/领取/心跳/完成/失败/取消转换会使计数失效。首页轮询使用本接口，不再逐页扫描。

### GET /v1/packages/{package_id}/versions

需要读权限。查询参数：`limit`（默认 50，1–200，越界返回 400）、`cursor`（不透明游标，非法返回 400）。

响应 200：

```json
{"items": [{"package_id": "<32hex>", "version": 2, "state": "PUBLISHED",
            "expected_parent_version": 1, "latest_version": 2, "note": "",
            "source": null, "created_at": "...", "published_at": "...",
            "manifest_digest": "<64hex>"}],
 "next_cursor": null, "latest_version": 2}
```

按版本号**倒序**返回，用于前端版本时间线。已删除（`DELETED`/`PURGED`）版本不返回；
草稿只对具有写权限的会话可见，只有读权限的会话下草稿不出现在列表中。列表项是摘要，**不含
`manifest` 正文**；需要文件条目时按版本号读取单版本接口。

调用方不应假设 `v1` 存在或可读：版本号单调分配且允许空洞，删除 `v1` 后其他版本的详情仍可用，
因此枚举版本必须走本接口，而不是逐个探测 `1..latest_version`。

### GET /v1/packages/{package_id}/versions/{version}

需要读权限。响应 200：

```json
{"package_id": "<32hex>", "version": 1, "state": "PUBLISHED",
 "expected_parent_version": 0, "latest_version": 1, "note": "",
 "source": null, "created_at": "...", "published_at": "...",
 "manifest_digest": "<64hex>",
 "manifest": {"metadata": {"device": "robot-01", "task": "", "captured_at": null,
                           "tags": {}},
              "entries": [{"path": "raw/session.mcap", "role": "raw",
                           "blob_id": "<32hex>", "size": 1024, "sha256": "<64hex>",
                           "chunks": [{"index": 0, "chunk_id": "<64hex>",
                                       "length": 1024}]}]}}
```

`entries[*]` 的 `size`/`sha256` 是**整文件**的大小与摘要（由服务端按 Blob 元数据补齐，
不参与 `manifest_digest`）。`chunks` 是该文件在引擎里的**有序块映射**：对象正文按引擎块
切分，每块 ID 是**该块自身内容**的 SHA-256，因此大于单块的 Blob 无法用整文件摘要定位块
文件。`chunks` 按 `index` 升序、长度之和等于 `size`，随对象提交后不可变；它是离线交付
（`sp-admin export-training`）按序重组的唯一依据，客户端不得自行推测块边界或解析存储布局。
单块文件（含空文件之外的所有 `size <= 256 MiB` 条目）此时只有一条映射，其 `chunk_id`
等于 `sha256`。

已删除（`DELETED`/`PURGED`）的版本 GET 返回 410 `version_deleted`；包或版本不存在 404。
具有写权限的会话可以查看本项目的草稿。

### DELETE /v1/packages/{package_id}/versions/{version}

需要写权限。响应 204（无正文）。重复删除同样返回 204；包或版本不存在返回 404 `not_found`。
删除先写墓碑（版本状态 `DELETED`，对读接口立即不可见），数据在保留期
（`VERSION_RETENTION_DAYS`，默认 7 天）之后才物理回收（`PURGED`）。

## 转换任务

转换任务（客户端架构设计 SP-CLIENT-ARCH-001 §4）
只引用输入版本；转换输出由 Worker 经常规上传/发布接口提交，服务端不解释转换内容。
任务对象字段：

```json
{"task_id": "<32hex>", "project_id": "<32hex>",
 "source_package_id": "<32hex>", "source_version": 1,
 "converter": "jsonl-compact", "converter_version": "1.0.0",
 "parameters": {}, "state": "QUEUED", "progress": 0, "attempts": 0,
 "worker_id": "", "cancel_requested": false,
 "result_package_id": null, "result_version": null, "error": null,
 "created_at": "...", "started_at": null, "completed_at": null}
```

`state` ∈ `QUEUED` / `RUNNING` / `SUCCEEDED` / `FAILED` / `CANCELED`。
`attempts` 与 `worker_id` 供 Worker 判断任务是否仍在自己手中（见该设计 §7 失败处理与一致性）。

### POST /v1/conversions

创建转换任务；必须带 `Idempotency-Key`。需要写权限。

请求体：`{"source_package_id": "<32hex>", "source_version": 1,
"converter": "jsonl-compact", "parameters": {}}`
`parameters` 可选，必须是 JSON 对象（≤ 256 KiB）。输入版本必须存在、已发布、未删除。

响应 201 为任务对象。同 key 同指纹重放返回原任务；同 key 不同指纹返回 409
`idempotency_conflict`；源包不存在或不属于当前项目返回 404 `not_found`；输入版本不存在、
未发布或已删除返回 409 `invalid_state`。

重放响应保留首次创建时的状态，可能仍为 `QUEUED`；实时状态以单任务 GET 为准。
需要执行新一轮转换时使用新幂等键；Web 的“重新转换”按钮会为该轮分配新键，
同一旧任务在本次页面会话内重复点击该按钮复用同一个键。

**QC 前置闸门（2026-10-09 已实现）**：`converter="lerobot-event-qc"` 时，输入版本必须是
由 HDF5 内转产生的 READY LeRobot 派生版本（`metadata.tags.converted_by` 以
`hdf5-to-lerobot-v3@` 开头、`source` 指向 HDF5 归档版本、转换报告同时含 `hdf5_digest`
与 `lerobot_digest`）。任一项不满足在**任务创建前**返回 422 `qc_not_standardized`，并在
`message` 给出可定位原因（它不是 QC 的第四种判定，也不进入 PASS/REVIEW/REJECT 聚合）；输入
版本缺少 Manifest 时返回 409 `invalid_state`。

### GET /v1/conversions

需要读权限。查询参数：`state`、`package_id`（按输入包过滤）、`limit`（1–200，默认 50）、
`cursor`（上一页 `next_cursor` 原样回传）。

响应 200：`{"items": [<任务对象>...], "next_cursor": "<opaque>"|null}`。

**顺序。** 结果按 `task_id` 字典序升序返回（即 `convidx/<project_id>/<task_id>` 键序，见
`include/engine/keycodec.h` 的键布局），顺序**稳定**：同一 `cursor` 重复请求得到同一页，翻页不漏不重。
**不保证 `created_at` 倒序**——`task_id` 是随机 32 hex，与创建时间无关，故页内与跨页的任务都不按
时间排列；需要时间序的调用方应在本地按 `created_at` 重排。
Web 转换中心直接展示 POST 返回的任务，并通过单任务 GET 跟踪首页之外的活跃任务；
后台使用独立游标逐页发现其它任务。因此首个列表页未包含某任务不等于任务创建失败，
刷新失败也不等于转换失败（以任务 `state`/`error` 为准）。

**游标。** `cursor` 是不透明值：载荷只是上一页最后一个任务的 `task_id`（base64url 包装），客户端
**不得解析**，只能把 `next_cursor` 原样回传；非法游标返回 400 `invalid_request`。游标**不绑定过滤
条件**：换了 `state`/`package_id` 再复用旧游标不会报错，但续扫起点仍是旧 `task_id`，返回页与新
过滤条件不对应（可能漏条），因此换过滤条件时旧游标即失效，须丢弃它从头翻页。

**单页可不足 `limit`。** 状态/来源包过滤是后置的，候选扫描另有硬上限（10×`limit`；触顶时游标停
在最后评估到的候选以保证推进），所以一页可能少于 `limit` 条而 `next_cursor` 仍非 `null`。判断是否
还有下一页**只看 `next_cursor`**，不能以“返回条数 < `limit`”收尾。

### GET /v1/conversions/{task_id}

响应 200 为任务对象；不存在或不属于当前项目返回 404 `not_found`。

### POST /v1/conversions/{task_id}/cancel

取消排队任务（→ `CANCELED`）；运行中任务置 `cancel_requested=true`，Worker 在下一次
心跳看到后协作终止（其失败回报被记为 `CANCELED`）。终态重复调用幂等返回当前任务。

### POST /v1/conversions/claim

Worker 领取一个 `QUEUED` 任务（写权限）。请求体：`{"worker_id": "<可选>"}`（缺省服务端
生成；仍须发送 `{}`）。领取后任务转 `RUNNING`、`attempts` 自增并获得租约。

能力感知领取（cv=10）：请求体可带
`"capabilities": {"converters":[{"name","version"}], "modes":[], "report_schema_versions":[],
"qc_rule_versions":[], "extractor_versions":[], "config_contract_versions":[]}`。
任务带 `required_capabilities` 时只有
逐项匹配（converter 按 name，任务给出 version 时才比版本；其余列表区分大小写精确包含）
的 Worker 能领取；不匹配保持 `QUEUED` 且不消耗 attempts、不写领取记录。未声明能力的旧
Worker 仍可领取无能力要求的旧任务，但不能领取新版任务。结构非法返回 400 `invalid_request`。
匹配在 Leader 过滤与 apply 原子复核两层执行，apply 拒绝码为 `capability_mismatch`。

响应 200 为任务对象；无可领取任务返回 **204（无正文）**。领取是经 Raft 命令串行的
原子领取，多 Worker 并发领取互不重复。

任务对象在领取时额外带 **`lease_expires_ms`**（租约到期，服务端绝对时间）与
**`server_now_ms`**（服务端此刻，与前者同一时钟读取）。Worker 必须用两者之差
（`lease_expires_ms - server_now_ms`）换算剩余租约、按约 1/3 设置心跳周期；**不得用本机
墙钟去减服务端绝对时间**——跨主机时钟偏差会算错周期（本机慢 180s → 周期 80s；快 180s →
周期 200s），租约被误判过期、任务回收重排。服务端未给出 `server_now_ms`（旧版本）时，
客户端退回按 `CONVERSION_LEASE_SECONDS` 推定的周期。

### POST /v1/conversions/{task_id}/heartbeat

请求体：`{"worker_id": "...", "progress": 0-100}`。续租并上报进度。
任务非 `RUNNING` 或由其他 Worker 持有返回 409 `invalid_state`。响应 200 为任务对象
（`cancel_requested` 是 Worker 的停止信号来源），并同样带 `lease_expires_ms` 与
`server_now_ms`（每次心跳续租；换算规则同 claim）。

### POST /v1/conversions/{task_id}/complete

请求体：`{"worker_id": "...", "result_package_id": "<32hex>", "result_version": 1,
"converter_version": "1.0.0"}`（`converter_version` 可选）。

服务端在状态机内校验结果版本存在、属于当前项目、已发布且未删除；`result_version`
必须 ≥ 1（否则 400 `invalid_request`）。校验失败返回 409 `invalid_state`。成功则任务转
`SUCCEEDED`、`progress=100`。

### POST /v1/conversions/{task_id}/fail

请求体：`{"worker_id": "...", "error": "<≤1024 字节>"}`。任务转 `FAILED`；若已收到停止
请求则转 `CANCELED`（停止语义见客户端架构设计 §4.2）。响应 200 为任务对象。

### 租约回收

超过 `CONVERSION_LEASE_SECONDS` 未续租的 `RUNNING` 任务由服务端维护流程处理：
`attempts < CONVERSION_MAX_ATTEMPTS` 重新排队为 `QUEUED`（已请求停止的转 `CANCELED`），
否则置 `FAILED`（`error` 说明租约超时）。回收同样经 Raft 命令提交，状态机只接受处于
`RUNNING` 的任务的流转，已进入终态的任务不会被覆盖。回收命令携带扫描时看到的
`lease_expires_ms` 与 `worker_id`，并在状态机内做 CAS：扫描到提交之间持有者已续租或
任务已被重新领取时返回 `stale_recovery`（不覆盖新状态，也不计入回收数）；缺少这两个
字段的旧格式命令（升级前写入的日志）保持原有的放行语义。

## 时间标注

实现见 [LeRobot v3 事件标注详细设计](lerobot-annotation-design.md)（SP-ANNOTATION-001）。

> **扩展已实现（2026-10-09）**：JSONL v2（episode 记录 + 事件 `attrs`、v2 路径与惰性迁移）、
> `submit` 的可选 `review` 上下文、`POST/GET …/annotation/episodes/{episode}/reviews`（含服务端填写的
> `reviewer_id`/`annotator_id`/双摘要/`submission_id`）以及新错误码 `invalid_review` 与 `qc_stale`，
> 均按[标注数据契约](annotation-data-contract.md) §11.1（标注 JSONL v2）与 §11.5（审核记录与 `review` 上下文）落地；
> 本节其余描述（v1 路径、字段与既有错误码）保持向后兼容。
本节所有路径均带 `/v1` 前缀；项目由已认证的当前会话确定，不接受请求体中的项目 ID。
浏览器用 Cookie + `X-CSRF-Token`；程序会话用 Bearer。各端点所需权限：

| 权限 | 端点 |
| --- | --- |
| 读权限 | 能力查询、`GET …/annotation/preview`、`GET …/annotation/episodes/{episode}/preview`、`GET annotation-labels`、`GET …/annotation/episodes`、`GET …/annotation/episodes/{episode}`、`GET …/reviews`、媒体 GET/HEAD |
| 写权限 | `prepare`、`PUT annotation-labels`、`claim`、`claim/renew`、`DELETE claim`（release）、`draft`、`submit` |

旧项目 Token（无用户身份，仅切换窗口内可用）调用 `claim` 返回 403 `forbidden`。

### GET /v1/packages/{package_id}/versions/{version}/annotation

读权限。候选版本必须是当前项目可读的 `PUBLISHED` 版本。响应 200：

```json
{"enabled": true, "reason": null, "package_id": "<32hex>", "version": 3,
 "source_version": 3, "latest_version": 5, "can_edit": true,
 "dataset_root": "ds/",
 "preparation": {"state": "READY", "task_id": "<32hex>", "progress": 100,
                 "error": null, "preview_package_id": "<32hex>",
                 "preview_version": 1, "index_blob_id": "<32hex>"}}
```

`enabled=true` 只表示候选数据集格式可标注，**即使 `preparation.state` 仍为
`UNPREPARED/QUEUED/RUNNING`**；只有格式不支持或约束检查失败时为 false，并给出
可定位的 `reason`。`enabled=false` 的响应**只含** `enabled`、`package_id`、`version`、`reason`
四个字段；DRAFT 版本返回 200 且 `enabled=false`。`preparation.state` ∈
`UNPREPARED|QUEUED|RUNNING|READY|FAILED`，仅 `READY` 可开始编辑；`can_edit` 表示当前会话具有
写权限。包或版本不存在 404；已删除版本 410 `version_deleted`。

**上游前置（2026-10-09 已实现）**：候选版本须为 HDF5 归档源经 `hdf5-to-lerobot-v3` 内转发布的
READY LeRobot 派生包；能力检查另须读取转换报告，且 `hdf5_digest` 与 `lerobot_digest` 同时存在，
缺任一项即 `enabled=false` 并给出原因（详见[标注数据契约](annotation-data-contract.md) §3.0、§7.0）。

### GET /v1/packages/{package_id}/versions/{version}/annotation/preview

读权限。工作区必须 `READY`，且请求版本必须等于工作区的 `source_version`；否则
409 `invalid_state`。响应 200 为轻量索引摘要，**不包含每集的 `frame_timestamps_us`**：

```json
{"schema_version": 1, "package_id": "<32hex>", "version": 3, "source_version": 3,
 "cameras": ["cam"], "fps": 30.0, "tasks": [], "task_pending": true,
 "episodes": [{"episode_index": 0, "frame_count": 300, "duration_us": 10000000,
               "cameras": {"cam": "previews/episodes/000000/cam.mp4"},
               "camera_durations_us": {"cam": 10000000}}]}
```

服务端仍整读受 `SP_PREVIEW_INDEX_MAX_BYTES` 限制的索引 Blob，但浏览器不再下载每集帧数组。
旧服务端没有该端点时前端回退到整包索引 Blob，行为不变。

### GET /v1/packages/{package_id}/versions/{version}/annotation/episodes/{episode}/preview

读权限，前置条件同上。响应 200：

```json
{"package_id": "<32hex>", "version": 3, "source_version": 3,
 "episode": {"episode_index": 0, "frame_count": 300, "duration_us": 10000000,
             "frame_timestamps_us": [0, 33333, 66666],
             "cameras": {"cam": "previews/episodes/000000/cam.mp4"},
             "camera_durations_us": {"cam": 10000000}}}
```

`episode` 不在索引内返回 404 `not_found`。该端点只改变传输粒度，不改变预览索引格式。

### POST /v1/packages/{package_id}/versions/{version}/annotation/prepare

写权限；请求必须带 `Idempotency-Key`（缺失 400 `invalid_request`）。响应 202，字段随 `state`
不同：

```json
{"state": "QUEUED", "task_id": "<32hex>",
 "preview_package_id": null, "preview_version": null, "index_blob_id": null}
```

- 新建任务：`state=QUEUED`，字段如上；
- 已有进行中的任务：`{"state": "QUEUED|RUNNING", "task_id": "<32hex>", "progress": 0}`，
  多个浏览器同时发起准备只获得同一个任务；
- 已就绪的有效预览直接复用：`{"state": "READY", "task_id": "...", "preview_package_id": "...",
  "preview_version": 1, "index_blob_id": "..."}`。

服务端为源包建立唯一工作区，用现有转换任务队列调用内置 `lerobot-v3-preview`
转换器。同一次尝试内同幂等键重复请求返回同一结果。`FAILED` 后可重新调用 prepare 重试，
建议使用新的幂等键（当前实现把工作区的尝试序号并入有效幂等键，复用同一个键也会开启新一次
尝试，但这不是契约保证）。原始映射指纹不一致返回 409 `invalid_state`。

错误：包不存在或不属于当前项目 404 `not_found`；版本不存在、未发布、缺少 Manifest 或数据集
格式不支持 409 `invalid_state`。

### POST /v1/admin/projects/{project_id}/annotation-preview-rebind

管理员维护入口（cv=38，管理员浏览器会话与 CSRF 校验）。仅切换已就绪工作区的预览，
例如以源时间轴重编码后替换固定帧率预览。调用者须先通过普通版本接口发布**同一预览包**的新版本，
不得覆盖旧版本。请求体：

```json
{"package_id":"<source-package>","preview_package_id":"<current-preview-package>",
 "expected_preview_version":1,"expected_index_blob_id":"<current-index-blob>","preview_version":2}
```

只接受该预览包的下一已发布版本。新旧必须来源相同、引用有效的清单和媒体，保留集列表、帧时间轴和
相机路径。服务端按当前预览绑定进行条件更新，并拒绝陈旧或不一致的请求。操作不改写原始数据、已发布
标注或审核记录；旧预览仍保留。既有 AI 任务不会被隐式改到新预览。操作前请停用消费该项目任务的
QC Worker，并确认没有待执行或已获模型外发许可的任务。成功后刷新工作台即可使用新版本。

### GET /v1/annotation-labels

读权限。响应 200：`{"revision": 0, "labels": [{"label_id":"<32hex>","name":"抓取",
"color":"#RRGGBB","active":true}]}`（含已停用项）。

### PUT /v1/annotation-labels

写权限。请求 `{"expected_revision": 0, "labels": [{"label_id":"<32hex>|null","name":"...",
"color":"#RRGGBB","active":true}]}`。以修订号 CAS；冲突 409 `label_conflict`；标签校验失败
（数量、名称、颜色、`label_id` 不存在等）422 `invalid_annotation`。
响应 200 返回分配新 ID 后的完整列表及新修订号。最多 64 个标签（默认值，见“限额与租约”），
名称 ≤64 个 Unicode 字符，同项目内按大小写折叠后唯一；已使用标签只能停用，不能复用 ID。
**请求中省略的旧标签自动保留并置为停用**（`active=false`）。

### GET /v1/packages/{package_id}/versions/{version}/annotation/episodes/{episode}

读权限。响应 200：`{"package_id":"<32hex>","version":1,"episode_index":0,
"published_version":1,"lease":{"display_name":"Alice","expires_at":"...","lease_remaining_ms":28000},
"events":[{"event_id":"<uuid>","kind":"interval","label_id":"<32hex>","label_name":"抓取",
"start_us":1250000,"end_us":2680000,"note":"抓取物体"}]}`。

- `lease`：当前有效领取者的 `display_name`、`expires_at` 与 `lease_remaining_ms`；
  无有效租约时为空对象 `{}`；不含令牌与草稿。
- `lease_remaining_ms`（**批次 5 新增，纯增量**）：该租约的剩余毫秒 = 本次响应**最终**的
  `expires_at` 减服务器此刻（秒级截断，与实际最多差 ±1 秒）。它只在**领取/续租成功**的响应与
  只读 episode 的 `lease` 对象上出现——失败响应（如 409 `lease_conflict` 的 `holder`）不带。
  客户端按「剩余减一次 RTT、按 TTL/3 排程」使用；服务端未返回该字段时（旧二进制）才退回
  「固定 10 秒」的兼容排程。只读入口是**唯一**能观察"同一租约剩余随时间单调减少"的地方
  （领取与续租每次都会把期限推到新时刻），因此该字段同样出现在上面的 GET 响应里。
- `episode`（**2026-10-09 已实现**）：v2 的 episode 记录（`instruction` / `outcome` / `failures[]` /
  `ontology_version`）；由 v1 文件读出时各字段为 `null`，表示“未填写”而非错误。
- `event_id` 是 1–64 个字符、不含控制字符的字符串，示例中的 `<uuid>` 仅为示例，不要求是
  UUID；同一 episode 内唯一。`kind` ∈ `interval` | `point`。
- `published_version`：**所读版本**的 Manifest 中存在该 episode 的标注条目时等于所读版本号，
  否则为 0。后续版本会复制该条目，因此它**不等于**该 episode 最近一次提交所产生的版本；它
  与 claim 响应的 `episode_published_version`（该 episode 最近一次提交产生的源包版本号，未提交
  为 0）含义不同，不可混用，提交时的基准只能用后者。

读取历史版本按指定版本 Manifest 找条目；没有条目返回空事件及 `published_version=0`，
**不回退到最新标注**。旧版本也可读。包或版本不存在 404；已删除版本 410 `version_deleted`；
已发布标注暂时不可读 503 `blob_unavailable`（不会退化为空事件）。

### POST /v1/packages/{package_id}/annotation/episodes/{episode}/claim

写权限（需要用户会话），请求空对象 `{}`。响应 201：

```json
{"lease_token": "<opaque>", "expires_at": "2026-09-29T07:20:00Z",
 "lease_remaining_ms": 30000,
 "draft_revision": 0, "episode_published_version": 0, "draft": [],
 "episode": null}
```

`episode` 为**已实现（2026-10-09）**：v2 的 episode 记录，尚未填写时为 `null`。

租约默认 90 秒，前端每 30 秒续租。领取作用于源包当前发布头：无已保存草稿时从该 episode
最新已发布 JSONL 初始化 `draft`；有草稿时返回草稿及其基准发布版本。**提交时把响应中的
`episode_published_version` 原样填入请求字段 `base_episode_published_version`。**
其他用户在租约有效时 409 `lease_conflict`，响应体顶层附 `holder`（`display_name`、
`expires_at`，不含令牌与草稿）；同一用户重新领取轮换令牌使旧标签页只读。令牌只在领取响应返回，
服务端只存摘要，不写入 URL/日志/审计正文。

其他错误：旧项目 Token（无用户身份）403 `forbidden`；预览工作区未准备或未 `READY` 409
`invalid_state`。

### POST /v1/packages/{package_id}/annotation/episodes/{episode}/claim/renew

写权限。请求 `{"lease_token":"<opaque>"}`；响应 200
`{"expires_at":"...","lease_remaining_ms":29975}`（按续租生效后的新期限计算）。令牌不符、
尚未领取或已过期 409 `lease_conflict`（失败响应不带 `lease_remaining_ms`）。

### DELETE /v1/packages/{package_id}/annotation/episodes/{episode}/claim

写权限。请求体 `{"lease_token":"<opaque>"}`（令牌不放 URL）。**无论令牌是否匹配都返回
204**（令牌不匹配时不会释放他人的租约）；已过期的同令牌释放仍幂等。

### PUT /v1/packages/{package_id}/annotation/episodes/{episode}/draft

写权限。

```json
{"lease_token":"<opaque>","expected_revision":3,"events":[
  {"event_id":"<uuid>","kind":"interval","label_id":"<32hex>",
   "start_us":1250000,"end_us":2680000,"note":"抓取物体"}]}
```

**已实现（2026-10-09）**：请求可另带可选 `episode` 对象（缺省表示保持现有草稿的 episode 记录；
新草稿由最新已发布内容初始化）；事件可另带可选 `attrs`，**未知键须在草稿阶段即返回 422 `invalid_annotation`**
（现状草稿保留未知键、提交序列化时静默丢弃）。

**片段标签（clip label，2026-12-09）**：事件的 `label_id` 可省略；缺省表示该事件的片段标签尚未提升为
项目标签，标签文本由该事件的 `note` 承载（≤512 UTF-8 字节）。提供 `label_id` 时仍须是 32 位小写十六进制。
正式提交要求每个事件都已提升为项目标签，未提升的事件返回 409 `label_not_promoted`；因此已发布 JSONL 的
`label_id` 与 `label_name` 始终非空，质检基线、训练交付与血缘配方不受影响。
提升由客户端编排（没有新增端点）：先 `GET /v1/annotation-labels` 取当前列表与修订号，再用**完整**期望列表 +
`expected_revision` 发 `PUT /v1/annotation-labels`（请求里省略的旧标签会被停用），随后把受影响事件的
`label_id` 改绑并保存草稿；草稿含 AI 来源时走 AI 草稿保存并附 `ai_edit_reasons`。标签已创建但改绑保存失败时
草稿仍不可提交，客户端必须如实显示该部分完成状态并可安全重试（同名启用标签会被复用，不会重复创建）。

**提升与 AI 溯源基准（2026-12-10）**：提升会让项目标签 revision 前进，而 AI 来源在导入时冻结了
`baseline_target.label_revision`。AI 草稿保存时，仅当某来源的基准**只**因标签 revision 落后而失配、
且本次保存为**该来源事件**提供了非空编辑理由、并且该事件引用的标签仍然启用时，才把该来源冻结的标签
revision 重新对齐到当前值；提交/标注摘要基准的失配、缺少逐来源理由的漂移、以及使来源自身标签失效的
变更仍然以 `ai_stale` 拒绝。逐事件的编辑理由要求不变（`ai_edit_reasons`），提交路径不做同样放宽：
保存之后再改标签集，提交仍会拒绝陈旧基准。

响应 200 `{"draft_revision":4,"saved_at":"..."}`。原子比较修订号后递增；令牌失效、租约过期
或尚未领取 409 `lease_conflict`，修订号不符 409 `draft_conflict`，非法事件 422
`invalid_annotation`。区间采用 `[start_us,end_us)`（起点<终点）；瞬时标记两者相等；
均处于 `[0,duration_us]`（**仅当预览索引可用、episode 时长已知时才做上界校验**）；同 episode 内
`event_id` 唯一；备注 ≤512 UTF-8 字节；每 episode ≤500 事件（均为默认值，见“限额与租约”）；
单次草稿正文 ≤1 MiB。空事件列表合法；**请求缺少 `events` 字段时按空列表处理**（即清空草稿）。
事件数、备注长度等超限属于事件校验，返回 422 `invalid_annotation`；草稿正文超过大小上限返回
413 `manifest_capacity_exceeded`。

> 草稿正文超过 `ANNOTATION_MAX_DRAFT_BYTES` 返回 413 `draft_too_large`，响应附
> `actual_bytes`/`limit_bytes`（与 Manifest 容量无关，不再借用 `manifest_capacity_exceeded`）。

### POST /v1/packages/{package_id}/annotation/episodes/{episode}/submit

写权限；请求需 `Idempotency-Key`（缺失 400 `invalid_request`）：

```json
{"lease_token":"<opaque>","draft_revision":4,
 "base_episode_published_version":0}
```

**已实现（2026-10-09）**：请求可另带可选 `review` 对象
（`decision ∈ {ADJUST, RELABEL}`、`rule_ids`、`adjust_basis`（`ADJUST` 必填）、`reason`、`qc_ref`）；
`review` 计入请求指纹，审核记录与源包新版本在同一次 Raft apply 内原子写入。

响应 201：`{"package_id":"<32hex>","version":6,"manifest_digest":"<64hex>",
"submission_id":"<32hex>","published_at":"..."}`。服务端生成 JSONL Blob
（v1 现状为 `annotations/lerobot_events/v1/episode-NNNNNN.jsonl`；**v2 起写
`annotations/lerobot_events/v2/episode-NNNNNN.jsonl` 且首行为 episode 记录**，见[标注数据契约](annotation-data-contract.md) §11.1），role=annotation，并在一次
元数据提交中合并最新 Manifest、发布源包新版本、更新 episode 发布状态并记录幂等结果。
同键同指纹重放返回原结果；同键不同内容 409 `idempotency_conflict`（现状见“通用约定”的
幂等提示）。

错误：

- 404 `not_found`：包不存在；
- 409 `invalid_state`：预览工作区未准备或未 `READY`，或标注 Blob 未就绪；
- 409 `lease_conflict`：尚未领取该 episode，或令牌不符；
- 409 `draft_conflict`：`draft_revision` 与服务端草稿修订号不一致；
- 409 `episode_conflict`：`base_episode_published_version` 与服务端记录的该 episode 发布版本
  不符。响应体顶层附 `current`：`{"package_id":"<32hex>","latest_version":6,
  "episode_published_version":5}`，不丢草稿；
- 409 `label_conflict`：草稿引用的标签已停用或不存在；
- 409 `label_not_promoted`：草稿事件没有项目标签（片段标签尚未提升为项目标签），须先提升再提交；
- 413 `manifest_capacity_exceeded`：Manifest 条目超限。准备接口与标注提交都返回结构化字段
  `current_entries`/`required_entries`/`limit`（与 `error` 同级）；
- 422 `invalid_annotation`：草稿事件非法；
- 422 `invalid_review`：`review` 决策非法、`ADJUST` 缺 `adjust_basis`，或提交内容与基准已发布内容相同；
- 409 `qc_stale`：`review.qc_ref.annotation_digest` 与该 episode 当前已发布 JSONL 摘要不符（草稿保留）。

### POST /v1/packages/{package_id}/annotation/episodes/{episode}/reviews

**已实现（2026-10-09）**。写权限，用于**不修改事件**的审核决策。请求需 `Idempotency-Key`：

```json
{"lease_token":"<opaque>","decision":"ACCEPT","rule_ids":["R06"],
 "reason":"证据窗口被遮挡，标注无误","qc_ref":{"package_id":"<32hex>","version":2,
 "annotation_digest":"<64hex>","qc_rule_version":"qc_v2.0"}}
```

`decision ∈ {ACCEPT, REJECT_DATA, ESCALATE}`；响应 201 `{"review_id":"<32hex>","review_seq":3,"recorded_at":"..."}`。
审核记录追加不可改，`review_seq` 按 episode 单调递增；`reviewer_id`（会话）与 `annotator_id`（该 episode
上一次提交者）由服务端填写，**不接受客户端提供**。错误：409 `lease_conflict`、409 `qc_stale`、
422 `invalid_review`、409 `idempotency_conflict`、403 `forbidden`。

### GET /v1/packages/{package_id}/annotation/episodes

**已实现（2026-10-09）**。读权限。按 `episode_index` 升序返回该数据包下**全部** episode 的标注状态
（含从未领取者），可选 `limit` 与 `cursor`（沿用其他列表的分页约定）。响应 200：

```json
{"items": [{"episode_index": 0, "episode_published_version": 2, "has_draft": false,
            "draft_revision": 4, "draft_saved_at": null, "annotator_id": "<32hex>",
            "review_seq": 2,
            "lease": {"display_name": "林工", "expires_at": "2026-10-09T08:00:00Z"}}],
 "next_cursor": null}
```

`episode_published_version` 为该 episode **记录**上的发布版本（最近一次提交产生的源包版本，
0 = 从未提交）。**不叫 `published_version`**：后者在 `GET …/episodes/{e}` 里是**版本相关**的
（所读版本的 Manifest 中有该 episode 条目时等于所读版本号），两者只在读最新版本时数值相同；
`lease` 只含展示名与到期时间、**不返回领取令牌**，空对象表示当前无人持有；`has_draft` 表示
服务端是否存有未提交草稿。该接口是审核队列的数据来源，避免逐个 `GET …/episodes/{episode}`。

### GET /v1/packages/{package_id}/annotation/episodes/{episode}/reviews

**已实现（2026-10-09）**。读权限。按 `review_seq` 升序返回该 episode 的审核记录（分页沿用现有
列表约定），供审核界面与 QC Worker 读取。

### GET / HEAD /v1/annotation-previews/{preview_package_id}/versions/{version}/episodes/{episode}/cameras/{camera_key}

读权限。只接受索引中映射到该预览包 Manifest 的 `.mp4` auxiliary 条目。响应
`Content-Type: video/mp4`、`Accept-Ranges: bytes`、真实 `Content-Length`、`ETag`；
**`Content-Range` 仅 206 响应才有**（416 附 `Content-Range: bytes */<size>`）。支持
`Range: bytes=start-end|start-|-suffix` 及 `If-Range`/`If-None-Match`（200/206/304/416）。`HEAD`
不发送正文。URL 不放会话值；按不可变版本私有缓存。

可选查询参数 `project_id`（§11 媒体播放未绑定请求项目）：浏览器 `<video src>` 无法设置
`X-Project-ID` 头，另一个标签页切换会话当前项目后播放会 404，故媒体路由接受 `project_id` 指定
寻址项目。该参数**仅用于寻址**预览包（优先于会话当前项目，**不修改会话当前项目**），读权限仍
按会话授权校验：仅浏览器 Cookie 会话可用，且 `project_id` 须在该会话的授权项目内。
**参数优先于会话当前项目、会话不被修改；无权或项目不存在一律 404**（与"项目不存在"同码，
不泄露项目是否存在），供浏览器 `<video src>` 跨项目播放当前项目之外的素材。**会话尚未选定
当前项目时同样可用**（认证阶段先按该参数校验授权，再设置本次请求上下文，不先返回 403
`project_required`）。显式 `X-Project-ID` 优先于本参数；两者同时给出且不同则 400 `invalid_request`
（意图不明确，不静默择一）。这条 query 覆盖规则**仅限本路由**，其他路由的 `project_id` 查询
参数不参与寻址。

### 限额与租约

下列数值均为**默认值**，可由环境变量配置：

| 项 | 默认 | 配置项（范围） |
| --- | --- | --- |
| 租约时长 | 90 秒 | `ANNOTATION_LEASE_SECONDS`（30–3600） |
| 每 episode 事件数 | 500 | `ANNOTATION_MAX_EVENTS_PER_EPISODE`（1–10000） |
| 备注长度 | 512 字节 | `ANNOTATION_MAX_NOTE_BYTES`（1–65536） |
| 草稿正文 | 1 MiB | `ANNOTATION_MAX_DRAFT_BYTES`（4096–32 MiB） |
| 项目标签数 | 64 | `ANNOTATION_MAX_LABELS`（1–1024） |

租约过期后，持有者的写入被拒绝（`draft`、`renew`、`submit` 返回 409 `lease_conflict`），其他
用户可重新领取。

## 跨域（CORS）

配置 `CORS_ALLOWED_ORIGIN`（逗号分隔、精确匹配，不支持通配符）后，接入层处理跨域：

- `OPTIONS` 预检（带 `Origin` 与 `Access-Control-Request-Method`）→ 204，允许来源附带
  `Access-Control-Allow-Origin`、`Access-Control-Allow-Credentials: true`、
  `Allow-Methods`（GET/HEAD/POST/PUT/PATCH/DELETE/OPTIONS）、
  `Allow-Headers`（Authorization、Content-Type、Idempotency-Key、X-Content-SHA256、
  X-Request-ID、X-CSRF-Token）与 `Access-Control-Max-Age: 600`；
- 实际请求（含错误响应）附带 `Access-Control-Allow-Origin`、
  `Access-Control-Allow-Credentials: true`、`Vary: Origin` 与
  `Access-Control-Expose-Headers: X-Request-ID`；`Allow-Credentials: true` 只与精确 Origin 白名单
  联用，绝不使用 `*`；
- `Expose-Headers` 仅包含 `X-Request-ID`，跨源脚本读不到 `Retry-After`、`ETag`、
  `Content-Range` 等响应头；
- 未配置或来源不在列表时不返回任何 CORS 头（同源反代部署的默认行为）。

## 运维端点

- `GET /health/live`：200 `{"status":"ok"}`，不访问数据库。
- `GET /health/ready`：200 或 503，
  `{"status":"ok|unavailable","database":true,"storage":true,"disk_free_ratio":0.71,"database_detail":"ok","storage_detail":"ok"}`。
  `database_detail`/`storage_detail` 在异常时给出可读原因（如“尚未选出 Leader”“数据目录不可写”）。
  `disk_free_ratio` 是 0–1 的磁盘可用比例；采样失败为 `null`，不影响 readiness 状态。
- `GET /metrics`：Prometheus 文本。设置 `METRICS_TOKEN` 时需
  `Authorization: Bearer <METRICS_TOKEN>`（否则 401 `unauthorized`）；未设置时仅允许回环来源
  访问，非回环来源返回 403 `forbidden`。
  其中 `sp_tmp_bytes` 是 HTTP 请求体溢写目录、既有 `tmp` 目录与引擎 `staging` 目录的普通文件
  逻辑字节总量（不跟随符号链接；目录不存在按 0）。任一路径扫描失败时该次输出 Prometheus `NaN`
  并递增 `sp_tmp_bytes_collection_errors_total`，不输出部分总量、也不沿用上次的数值；
  恢复后回到整数样本。其余指标不受影响，readiness 的字段与 200/503 语义不变。

### 被移除节点（503 `node_not_member`）

集群投票集变更移除某节点后，该节点不再参与提交。它的对外表现是**刻意不对称**的——三个观测面
必须分开看，混同任何两个都会误导运维或客户端：

| 观测面 | 被移除节点的表现 | 用途 |
| --- | --- | --- |
| `GET /health/live` | **200** `{"status":"ok"}` | 进程仍活着：供诊断使用。刻意保持 200，避免编排器把"被移除"当成"卡死"而反复重启（重启不会让它重返投票集） |
| `GET /health/ready` | **503**，`{"status":"unavailable","database":false,"storage":true,...}`，`database_detail` 为 `node_not_member` | 负载均衡/编排据此摘流量；**不得只按 liveness 判可用** |
| 写请求（经 Raft 提交的命令） | **503** `node_not_member`，正文固定（见下） | 客户端据此停止写入并交运维处理 |

写请求的错误正文（按通用错误结构可附 `request_id`）：

```json
{"error": {"code": "node_not_member", "message": "本节点已被移出集群成员，不再接受该请求"}}
```

边界与语义：

- **终态，不是瞬时故障**：被移除的节点不会自愈（不会自行重新竞选或重新加入），同一个写请求重试
  恒得到同一答复。客户端应把它当终态：**不重试、不消耗重试预算、不进入退避循环**。正确动作是
  运维把节点重新加入集群（成员变更流程见
  2026-10-17-raft-membership-change-design.md
  的 W4/T5），或下线并从负载均衡摘除。因此 Python SDK 把它映射为终态异常
  `SpNodeNotMemberError`（不进重试分类），而不是可重试的 503 `SpUnavailableError`；
  Web 显示终态提示并停止自动重试。
- **只按业务码映射**：网关仅在错误体 `code` 为 `node_not_member` 时把状态改写为 503 并写入上述
  固定正文；其它 5xx（`database_unavailable`、`service_unavailable` 等）的重试语义与正文不受
  影响——它们仍是可退避重试的瞬时失败。
- **与 `feature/*` 启用无关**：本码不表示"某能力未启用"（那类情况是能力接口的 `enabled=false`
  或 503 `cluster_version_too_old`），也不因任何功能标记的启用/停用而改变；成员资格由集群投票集
  决定，与业务能力标记是两套独立状态。
- 读路径与数据保留不在本契约内：本文只规定健康探测与写请求的对外表现。被移除的节点**不得**因此
  清理数据，也不得自愈加入；节点的去留由运维按成员变更流程处理。

## 停机引导（bootstrap-*）与 sp-admin

`storage-server bootstrap-*`（以及封装它的 `python3 -m sp_admin`）在**停机**状态直接写本机引擎
的队列/库：服务运行期间引擎持有 RocksDB 实例锁，同目录再开会被拒绝，因此这些子命令必须先于
服务启动执行。改状态类子命令只把管理命令**入队**，节点下次启动时由队列消费器经 Raft 提交，
因此与在线管理走同一套 apply（操作者复核、`adminop/` 去重、`admin_audit/` 审计、多数派命令
版本门控）。初始建项目/令牌/用户、以及无人能登录时的应急入口都在这一族。

`bootstrap-token` 的令牌明文与在线签发同一形态：省略显式明文时由 `randomToken()` 生成
**32 字节随机数的 64 位小写十六进制**（`[0-9a-f]{64}`）；经 `SP_BOOTSTRAP_TOKEN`、
`--token-stdin` 或兼容的 `--token` 提供时也应保持该形态（`--token` 会把明文留在 shell
history 与进程参数里，仅为兼容）。引导入口不校验明文形状（只校验项目 ID 为 32 位十六进制），
鉴权侧同样兼容存量 hex 令牌（不强制 64 位）。

### --json 入队回执

改状态子命令加 `--json` 后，stdout 是一行 JSON：

```json
{"action": "bootstrap-enable-conversion-cancel-resolution",
 "targets": {"feature": "conversion_cancel_resolution", "admin_op_id": "<hex>"},
 "status": "QUEUED",
 "commands": [{"admin_op_id": "<hex>", "queue_seq": 7,
               "action": "admin_enable_conversion_cancel_resolution"}],
 "command_count": 1,
 "admin_op_id": "<hex>", "queue_seq": 7,
 "warning": "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=3 多数派门控）对全集群生效；入队成功不等于已生效。"}
```

- `status` 恒为 `QUEUED`：**成功入队，不代表已生效**；
- `commands` 是本次入队的**全部**命令回执（一条命令一个元素，按入队顺序），`command_count` 是
  条目数；每条的 `action` 是**引擎 op 名**（如 `admin_enable_conversion_cancel_resolution`），
  不是 CLI 子命令名。`bootstrap-user` 这类会链式产生多条命令（建用户 + 逐项目授权），必须**全部**返回——
  只给最后一条会让运维误判链长与顺序；
- `admin_op_id` / `queue_seq` 是取 `commands[0]` 的便捷字段（主命令），完整清单在 `commands` 里；
- `targets` 是本次操作的目标标识（项目 ID、用户 ID，或功能标记的 `feature` 名 + `admin_op_id`）；
- `warning`：仅在命令"已入队、待启动后提交"时出现；措辞不得写成"已启用/已生效"。

### --include-pending

`bootstrap-list-projects --json` 与 `bootstrap-list-users --json` 默认只列**已应用**目标
（`"state":"applied"`，`"queue_seq":null`）。加 `--include-pending` 后额外列出同一停机窗口内
队列里**更早的创建命令**所声明的目标（`"state":"pending"`，带其 `queue_seq`），使
"创建 A → 用 A 的 ID 授权/签发令牌"的链式引导能在同一窗口内完成。

限制：

- pending 目标**只**来自队列中尚未提交的创建命令（`create_project` / `admin_create_web_user`），
  绝不混入"当前有效项目/用户/授权"的默认列表；
- 损坏的队列条目、重复的待创建目标、或更早存在 blocked 条目时**明确失败**，而不是任选一个目标；
- pending 目标只是"队列里已声明的 ID"：它没有 ID 之外的任何权威状态，不能当作已应用目标使用；
- 引擎二进制不支持该选项时，`sp-admin` 明确报错而不是静默返回不完整列表。

### 退出码

| 调用方 | 码 | 含义 |
| --- | ---: | --- |
| `storage-server bootstrap-*` | 0 | 命令已写入本机队列 |
| | 1 | 引擎侧失败（库打不开、队列写失败等） |
| | 2 | 用法错误（参数个数/取值不合法） |
| `sp-admin` | 0 | 命令已写入本机队列 |
| | 2 | 参数/配置错误，或引擎侧失败（`sp-admin` 统一按操作错误处理并给出可读原因） |
| | 130 | 被操作者中断（Ctrl-C） |

**退出码 0 只表示成功入队，不代表已生效**：命令要等节点启动后经 Raft 提交、通过多数派门控并在
apply 内复核通过，标记/对象才真正改变。因此 CLI 的输出措辞一律是"已入队"，不得出现
"已启用/已生效"。

**如何查询最终结果：** 停服后用 `sp-admin feature status`（底层 `bootstrap-feature-status`）看
**本节点已应用**的标记；在线时用 `GET /v1/admin/features` 看复制状态。老二进制没有结构化回执
时，`--json` 输出 `status=UNCONFIRMED`，此时**不得**推定已生效。

## 状态码、code 与触发条件

| 状态 | code | 触发端点/条件 |
| ---: | --- | --- |
| 400 | `invalid_request` | JSON、字段类型、长度、字符集非法；缺少或非法的 `Idempotency-Key`；缺少 `X-Content-SHA256`、分片号越界；`limit` 越界、游标非法或与过滤条件不匹配；缓冲 JSON 路由空正文、无正文路由带正文、`Transfer-Encoding`；请求行/头解析失败（含头值内的裸 CR/LF、NUL 及其它 CTL/DEL 字节） |
| 400 | `invalid_path` | **已启用**（决策设计 D1 / B5-6.1-07）：`PUT .../manifest` 的条目路径非法——绝对路径、结尾斜杠、反斜杠、冒号、控制字符（含 DEL）、空路径段、`.`/`..` 段、非合法 UTF-8、空或超过 1024 字节。只作用于**新提交**；历史版本读取、旧日志重放与快照恢复不追溯拒绝 |
| 401 | `unauthorized` | 缺少凭据；仅会话端点收到无效、已撤销或已登出的会话（含重复登出）；`/v1/admin/*` 收到无会话或旧项目令牌；`/metrics` 令牌错误 |
| 401 | `invalid_credentials` | 登录：用户不存在、密码错误、账号禁用、锁定（**不附 `Retry-After`**，避免泄漏存在性） |
| 401 | `session_expired` | 会话空闲或绝对过期（Cookie 会话的响应附 `Set-Cookie ...; Max-Age=0`） |
| 401 | `auth_ambiguous` | Cookie 与程序会话指向不同身份/项目 |
| 401 | `legacy_token_disabled` | `reject` 模式下使用可确认的旧项目 Token；随机、无效、已吊销或已登出的 Bearer 会话值返回 `unauthorized` |
| 403 | `forbidden` | 缺少写权限；请求用户不一致；旧项目 Token 领取标注；`/v1/admin/*` 收到非管理员会话；`/metrics` 未设 token 且来源非回环 |
| 403 | `project_required` | 会话没有当前项目 |
| 403 | `csrf_failed` | Cookie 会话的写请求缺少或错误的 `X-CSRF-Token` |
| 404 | `not_found` | 资源不存在或不属于当前项目（含已被删除的 Blob）；用户无权切换到该项目；未匹配的路由 |
| 405 | `invalid_request` | 路径存在但方法不被支持（响应附 `Allow`） |
| 408 | `request_timeout` | 请求处理超过总时长上限（关闭连接） |
| 409 | `part_conflict` | 同一分片号重复上传且内容不同 |
| 409 | `version_conflict` | 创建版本时父版本不一致；发布时 `manifest_digest` 不一致或发布头已变化 |
| 409 | `idempotency_conflict` | 同一幂等键、请求业务内容不同（业务端点或 `/v1/admin/*` 管理端点） |
| 409 | `invalid_state` | 状态不允许该操作：分片缺失、版本非草稿/缺少 Manifest、转换任务状态或归属不符、输入/结果版本不可用、标注工作区未就绪等 |
| 409 | `label_conflict` | 标签修订号冲突；草稿引用已停用/不存在的标签 |
| 409 | `label_not_promoted` | 草稿事件没有项目标签：片段标签尚未提升为项目标签 |
| 409 | `lease_conflict` | 标注 episode 被他人领取；令牌不符、尚未领取或（draft）已过期 |
| 409 | `draft_conflict` | 草稿修订号不一致 |
| 409 | `episode_conflict` | 同 episode 自领取时的基准发布版本已变化（体内附 `current`） |
| 409 | `qc_stale` | 提交的 `review.qc_ref.annotation_digest` 与该 episode 当前已发布 JSONL 摘要不符（草稿保留） |
| 409 | `username_exists` | 创建用户时规范化用户名已存在（`POST /v1/admin/users`） |
| 409 | `cannot_disable_last_admin` | `PATCH /v1/admin/users/{id}` 禁用自己最后一个管理员（无其它启用管理员，不可恢复） |
| 410 | `upload_expired` | 上传会话过期 |
| 410 | `version_deleted` | 读取已删除版本（含标注能力/episode/媒体接口） |
| 410 | `blob_deleted` | 保留/当前未触发：被删除的 Blob 实际返回 404 `not_found` |
| 413 | `request_too_large` | JSON 正文超过 `MAX_JSON_BYTES`、分片超过 `PART_SIZE`；登录体 > 16 KiB；项目切换/换取会话体 > 4 KiB |
| 413 | `manifest_capacity_exceeded` | 准备或标注提交使 Manifest 条目超限；附 `current_entries`/`required_entries`/`limit` |
| 413 | `draft_too_large` | 草稿正文超过 `ANNOTATION_MAX_DRAFT_BYTES`；附 `actual_bytes`/`limit_bytes` |
| 414 | `invalid_request` | request-target 超过 4096 字节 |
| 416 | `range_not_satisfiable` | Range 无法满足（附 `Content-Range: bytes */<size>`） |
| 422 | `checksum_mismatch` | 分片或整文件 SHA-256/长度不符 |
| 422 | `invalid_manifest` | Manifest 引用的 Blob 不存在/不属于本项目/未提交；同一集合内路径完全重复或文件与其后代文件同时出现（`PUT .../manifest`，决策设计 D1）；发布缺少 `raw` 条目 |
| 422 | `invalid_annotation` | 标注事件或标签非法 |
| 422 | `invalid_review` | `submit` 的 `review` 决策非法、`ADJUST` 缺 `adjust_basis`，或提交内容与基准已发布内容相同 |
| 429 | `concurrency_limit` | 上传（创建/分片/完成）、下载或**登录**并发达上限；或同一客户端 IP 的并发连接超过 `MAX_CONNECTIONS_PER_IP`（可信代理后按已校验的 `X-Forwarded-For` 客户端 IP 计桶，无代理时按 TCP 对端 IP）；**带 `Retry-After: 1`** |
| 429 | `rate_limited` | 登录 IP/用户名限流，**不带 `Retry-After`**（锁定与不存在的用户不可区分） |
| 431 | `request_too_large` | 请求头超过 32 KiB（原始响应，不带 `X-Request-ID`） |
| 500 | `internal_error` | 内部错误；含分片/块落盘失败（含磁盘写满） |
| 503 | `cluster_version_too_old` | 提交侧命令版本门控：明确支持该命令所需 cv 的成员凑不齐多数派（本波新增的 cv=3 命令与 `POST /v1/admin/features/*` 启用入口）；命令未进入 Raft，标记与业务状态保持不变，可退避重试 |
| 503 | `database_unavailable` | 业务读写阶段元数据未提交：Raft 未达多数派、无 Leader 或元数据未追上 Leader、状态机落盘失败、副本持久化不足（响应消息区分原因） |
| 503 | `node_not_member` | **本节点已被移出集群投票集**：不再接受任何经 Raft 提交的写请求；响应正文固定为 `{"error":{"code":"node_not_member","message":"本节点已被移出集群成员，不再接受该请求"}}`（按通用错误结构可附 `request_id`）。**终态**：重试恒得到同一答复，客户端不得重试、不得消耗重试预算；liveness 仍 200、readiness 不就绪（见「被移除节点（503 `node_not_member`）」） |
| 503 | `chunk_generation_conflict` | 写入块/分片时块代际预约与并发写入同一内容持续冲突（服务端已有界重试后仍冲突）；可重试，数据未提交 |
| 503 | `blob_unavailable` | Blob 暂时不可读（如已发布标注无法读取） |
| 503 | `service_unavailable` | 认证/会话阶段无法确认：无 Leader 或元数据未追上 Leader、登录尝试记录或登录状态清理未提交、会话状态未提交；**未编译 Argon2id 时账号登录不可用**；分片装配时副本暂不可读（连接失败/超时/未就绪，可重试） |
| 503 | `queue_full` | 保留/当前未触发：进程内文件任务队列不再使用 |
| 505 | `invalid_request` | 不支持的 HTTP 版本 |
| 507 | `insufficient_storage` | `POST /v1/uploads` 的容量检查、标注 prepare 的预览产物估算、分片/合并/副本写入前容量预约未通过（见“容量不足与 507”） |


## 标注质检流转与固定训练交付（cv=9，2026-11-10 整改；旧 cv≤8 兼容）

> **已实现接口增量（2026-11-24 回填）**：[多模态质检设计](annotated-multimodal-qc-design.md)的检查覆盖、分块证据、配置摘要和已知限制审核已随 cv=9/10 落地；旧 cv=7 契约保留兼容，实现与未闭环项见[实施状态](ai-annotation-qc-p1-p2-implementation-status.md)。

完整状态机、请求字段、错误、权限和升级契约见[标注质检与交付流程](annotation-quality-delivery-workflow.md)。
新流程以单集已提交标注为对象，提交原子创建检查任务，机器意见与人工决定分离。
项目授权新增 permissions 数组（六项业务权限），管理员拥有所有项目权限；写入生效时复查授权。
新增 /v1/quality/…、/v1/training/… 和管理员启用/历史补检端点的路径表见上述文档 API 节。
旧标注领取增加 purpose=annotation/review；新提交响应附 workflow。
启用后旧 reviews 请求缺 round 返回409 workflow_upgrade_required。新审核带
expected_revision、round、qc_ref、lease_token，决定支持 ACCEPT/RETURN_FOR_EDIT/ESCALATE/REJECT_DATA。
所有新流程写入提供 Idempotency-Key，Cookie 校验 CSRF，业务请求绑定当前项目。
质量、历史、返工与训练列表以服务端状态为准。冻结失败返回整次错误及 details.blockers，草稿保留；
冻结文件不可修改，停用不改摘要，引用版本 DELETE 返回409 referenced_by_training_snapshot。
GET /v1/training/snapshots/{id}/export 对有效冻结清单返回固定文件集合；前端打包为 ZIP 暂存目录，
大文件按既有停机 export-training 导出。已停用清单不能继续在线正式交付。

### 命令版本与升级门控（2026-11-11 更新，2026-12-07 核对 command.h）

- 当前**共享工作树** `include/engine/command.h` 的二进制最高可理解版本为 **cv=48**
  （`kCurrentCommandVersion` = `kQcWorkerReadinessCommandVersion`，2026-12-07 核对）。
  CV46 读投影、CV47 报告 Blob Phase A/B 与 CV48 QC Worker readiness 均已应用。最高版本
  只表示本节点可理解的命令版本上限，不改变已落盘命令的固定字面版本。当前关键固定字面量
  包括：**QC=9/10**（安全阈值 9；配置/提交/领取/复检/限制审核写入 10）、**血缘=11**、
  **血缘维护=24**、**正常标注/状态一致性=26**、**会话项目切换=39**、**训练快照冻结=40**、
  **主动学习复采提案=41/复采结算=42/待标注提案=43/自动 Placement=44/原子 outbox 激活=45/
  投影重建=46/报告 Blob=47/QC Worker readiness=48**，均不得回改。
- 历史预留：AI **cv=12** 与血缘 **cv=13** 协议草案仍未登记 op、无 apply 分支，属早期预留，
  不计入当前节点能力，也不得据此放行对应写入；当前 AI 命令已另以 cv=27–37 等独立字面量
  登记。旧文"当前最高版本 25"（以及更早的 11）只是当时快照，已过期。
- 采集批次为独立固定字面量：**cv=17**（基础任务/执行单/Episode）、**18**（修订模型）、
  **19**（计划来源与反馈）、**20**（归属差异审计）、**21**（归属纠正 resolve/credit）、
  **22**（执行方 `reported_done` 汇总）、**23**（完成生命周期与观察导出）；最高版本漂移
  不抬高其最低版本。
- **cv=24** 用于血缘维护，涵盖报告配额归还、导入续租及旧重建索引清理。
  **cv=25** 用于完整线上 Episode 的原始包预留和发布保护。升级时按已提交配置核对所有
  voter/learner 的能力。成员版本不足时，新写入返回 `503 cluster_version_too_old`。
- 新版写请求使用 **cv=10**：项目质量配置与激活、提交冻结（`submit_annotation_episode_v3`）、
  能力感知领取（`claim_conversion_v2`）、复检与限制审核。`quality_workflow` 的历史最低版本
  仍为 7，旧日志按旧语义重放；安全语义阈值保持 9（撤回时间等历史语义）。
- 提交侧要求所有已提交 voter/learner 明确支持 10：旧成员、未知能力成员、离线未确认成员
  返回 503 `cluster_version_too_old`，不追加日志。
- 已持久化"最低解释版本"的数据目录拒绝旧二进制启动（启动水位检查）；回滚只能整体恢复
  到激活前冷备，禁止直接换回低版本二进制。
- **发布门禁（未裁决前不得宣称混跑安全）**：`quality_interpretation_version=2` 随 cv=10 写入，
  只保证**历史回放**区分（缺失按 1 走旧语义）；它不阻止运行中的旧 cv=10（甚至旧血缘 cv=11）
  写入方忽略该字段而与新节点混跑分叉。启动水位是事后防降级，不证明提交前的成员能力。
  可复用的提交前门控是 `commandVersionAcceptedForSubmission`（按已提交配置的 voter/learner
  已上报 cv 裁决，不足返回 `503 cluster_version_too_old`），cv=10 写入已受其约束；但它只证明
  **命令版本能力**——旧 cv=10 进程同样上报 10、能通过门控，仍可能不写解释版本字段。
  因此“全体成员支持 cv=10”≠“全体成员按解释版本 2 工作”，本轮不新增 cv 协议、不改门控算法。
  混跑风险**尚未闭环**：不得把历史回放兼容写成滚动升级已验证。全部节点停机升级到同一构建
  并禁止旧构建重新加入**只是可选待批准方案**（未批准、未演练），它不是本文件设定的发布前提。
  继续抬高最高版本，或启用预留 AI cv=12、血缘 cv=13，均须单独裁决，此处不授权。
- 旧模式项目（无激活记录）继续使用旧命令：提交 `submit_annotation_episode_v2`（cv=7）、
  旧领取命令（cv=1）；新任务带 `required_capabilities`，旧 Worker 领取不到。

### 质检配置校验（cv=9，422 `invalid_request`）

- `config` 必须是非空对象，只接受：`qc_rule_version`、`extractor_version`、
  `ontology_version`、`robot_profile_version`、`qc_config_version`、`template_versions`、
  `evidence_max_file_bytes`、`evidence_max_total_bytes`、`purge_retention_days`；未知字段拒绝。
- 四个版本字段与 `qc_config_version` 必须是非空字符串；`qc_config_version` 仅接受
  `quality_workflow_defaults_v1`。
- `template_versions` 必须是非空对象，键与值均为非空字符串（不接受嵌套对象或 null）。
- 两个证据上限必须是正整数（拒绝浮点、布尔、负数、0），且
  `evidence_max_file_bytes <= evidence_max_total_bytes`。
- `purge_retention_days` 是非负整数（允许 0），上限 `INT64_MAX / 86400000`（避免毫秒换算溢出）。
- 非法补丁不写配置、不写成功幂等记录；存量配置的已知字段非法时，新质检任务返回
  409 `config_unavailable`（不静默改用缺省值），管理员用合法补丁修正后方可恢复。

### 项目质量配置与激活（cv=10）

不可变项目配置与项目激活使用独立资源，不扩展现有 `quality/config/v1` 九字段白名单：

| 方法与路径 | 说明 |
|---|---|
| `POST /v1/admin/quality/project-configs` | 创建不可变配置；请求体 `{"config": {...}}`，返回 `config_id`、`config_digest` |
| `GET /v1/admin/quality/project-configs/{config_id}` | 读取配置 |
| `GET /v1/admin/quality/project-configs?cursor=` | 分页列出（`items` + `next_cursor`） |
| `GET /v1/admin/quality/activation` | 当前模式与修订号 |
| `POST /v1/admin/quality/activation` | `expected_revision`、`enabled`、`config_id`、`config_digest`；CAS 冲突 409 |

- `config` 必填 `mode="annotated_multimodal_v1"`、`rules_version`、`extractor_version`、
  `report_schema_version="2"`、`mapping_version`、`labels[]`（`label_id` 唯一 + `name`）、
  `layout.cameras`（1–3 个，`role` 唯一 + `file`）、`robot/time/thresholds/training/evidence`
  对象；`layout.arms`、`layout.grippers` 可选。结构非法 422 `invalid_request`。
- 同内容 canonical JSON 幂等返回同一 `config_id`；不同内容生成新 id；已存在 id 不覆盖。
- 激活启用要求配置存在且摘要一致；暂停只改 `enabled` 并递增 revision，不取消在途任务。
- 已启用新版后暂停：新标注提交返回 409 `quality_submission_paused`。

### 新版提交冻结（cv=10）

项目激活为新版后，提交标注使用 `submit_annotation_episode_v3`（cv=10），并在同一复制批次
冻结：`quality_mode`、`quality_config_id`、`quality_config_digest`、
`quality_report_schema_version`、`quality_generation`、`quality_attempt`（flow 另写 `generation`）。
质检任务顶层写 `required_capabilities`（converter/modes/report_schema_versions/
qc_rule_versions/extractor_versions/config_contract_versions），供能力领取过滤。

配置正文随任务冻结在 `parameters.quality_config`（规范化 JSON，≤128 KiB），Worker 必须
重算摘要并与 `quality_config_digest` 比对。`config_contract_versions` 取 `["1"]`（有
`config_contract_version` 的配置）或 `["0"]`（存量配置）；旧模式不写这些字段。
配置契约见 [配置契约 v1](ai-annotation-qc-config-contract.md)。
无激活记录时保持旧模式：命令仍为 `submit_annotation_episode_v2`（cv=7），任务与 flow 不含
上述新键。apply 复核激活记录仍为同一配置；不一致返回 409 `invalid_state`（激活配置已变化）。

### 能力查询增量（2026-11-12）

`GET /v1/quality/capability` 在原 `{enabled, command_version}` 上增加：
`quality_mode`（未启用新版为 `null`，否则 `annotated_multimodal_v1`）、
`report_schema_version`（`"1"`/`"2"`）、`activation`（`enabled`、`revision`、`config_id`、
`submission_paused`）。`command_version` 改为服务端当前最高命令版本（与项目无关）。
Worker 就绪数由 CV48 的项目级 opt-in 登记/心跳提供。未启用登记的项目返回
`worker_readiness.known=false`，不能据此推断没有 Worker。字段与原因码见下文
“能力查询的 Worker 就绪语义”。

### POST /v1/admin/quality/project-configs

在当前项目创建不可变质量配置（管理员）。请求体 `{"config": {...}}`，返回
`config_id` 与 `config_digest`；同内容幂等，不同内容生成新 id，已存在 id 不覆盖。
写入使用 cv=10，必须提供 Idempotency-Key。结构非法返回 422 `invalid_request`。

### GET /v1/admin/quality/project-configs

分页列出当前项目配置；`cursor` 可选，返回 `{items, next_cursor}`（管理员）。

### GET /v1/admin/quality/project-configs/{config_id}

读取指定配置；不存在或不属于当前项目返回 404 `not_found`（管理员）。

### POST /v1/admin/quality/activation

启用配置或暂停新提交。请求体 `expected_revision`、`enabled`、`config_id`、
`config_digest`；CAS 冲突 409，启用不存在的配置 404，写入使用 cv=10。

### GET /v1/admin/quality/activation

读取当前项目模式与修订号：`{enabled, revision, config_id, config_digest, updated_at}`。

### GET /v1/quality/packages/{id}/episodes/{episode}/issues

读权限 `data.read`。

| 参数 | 说明 |
|---|---|
| `qc_ref` | 当前报告身份。可传完整 URL 编码 JSON 对象，或 64 位十六进制 `report_sha256`（紧凑形态，推荐） |
| `cursor` | 上一页返回的不透明游标；缺省从 0 开始 |
| `limit` | 每页条数，1–200，缺省 50 |

响应 `{items, next_cursor, total}`：`items` 与报告 `issues[]` 同序、不去重；`next_cursor`
在末页为 `null`；`total` 为报告内问题总数。服务端把请求身份与流转当前 `qc_ref` 比对
（紧凑形态只比 `report_sha256`，完整对象里出现的字段逐一比对），不一致返回 409
`qc_stale`；游标只编码 `{report_sha256, offset}`，跨报告或报告被替换同样返回 409；非法游标/偏移/limit 返回 400
`invalid_request`。报告读取沿用 4MiB 上限与 Blob 摘要校验，不返回服务端路径。

**`total` 口径（三个计数不得混用）**：

| 符号 | 来源 | 用途 |
|---|---|---|
| **P** 审核项数 | 报告内联 `issues[]` 长度 = `issue_summary.count`（合并报告为合并投影数） | 正文 `total` 口径（带过滤时为过滤后计数） |
| **M** 需处理审核项数 | `issue_summary.must_handle_count` | 审核上限门控（5000）、ACCEPT 逐条覆盖与批量处置 |
| **R** 原始明细数 | `issues_ref.count`（= Σ part.count） | 明细查看与审计，**不是**分页 `total`，不参与 5000 门控 |

- 5000 上限只作用于 **M**（合并后的需处理审核项数）：6000 条原始问题合并成少量审核项属正常
  接收；只有合并后仍 >5000 才拒绝并转 `NEEDS_CONFIRMATION`。原始明细 R 只受附件预算约束，
  不得另设 5000 阈值。

- `must_handle=1`、`rule=` 过滤后的列表决定 `total` 和游标偏移。客户端改变筛选时从首页重新读取。
  服务端仅验证报告与偏移，收到同一报告的旧游标时会按当前筛选解释偏移，偏移超出当前 `total`
  返回 400 `invalid_request`。
- 合并报告（`issues_merged=true`）：`items`/`total` 取内联合并投影，与 `must_handle_ids`
  一致；`issues_ref` 只做明细核验与追溯，不参与分页计数。服务端不得用明细条数冒充 `total`，
  也不得另加含明细总数的同名字段。
- 合并投影与原始明细不一致（`Σ merged_count ≠ issues_ref.count`、投影条数与复算不符，或明细含
  硬拒绝/需处理而投影声明可接受）整份报告无效（`QC_FAILED`）。服务端从明细复算期望投影并逐位
  比对，再用明细重建正文做一次完整核验，两份结论分开验证、不双计；该路径已落地但**未取得
  本轮测试证据**，不能据此认为契约已通过验收。

### 证据索引、候选与人工语义确认（2026-11-16）

schema=2 报告的 `evidence_index` 条目可引用 QC 结果版本内文件（证据契约 §2）：
`path` 为 Manifest 精确条目，`sha256`/`size` 必须与清单一致；必填
`evidence_id/kind/episode_index/event_id/streams/range_us/timebase/source_refs/config_digest/extractor_version`。
`candidates_ref` 指向 `qc/candidates/<集号>/index.json`，索引与 parts 的路径、摘要、计数
必须自洽（Σpart.count = index.count = ref.count）。服务端按 4MiB 上限读取正文复核摘要，
单集证据合计 ≤16MiB；scheme=1 报告路径不变。

`POST …/annotation/episodes/{episode}/reviews`（新版 flow）新增：
`event_confirmations[]`（逐条覆盖已提交事件：`event_id/semantic_status/start_status/
end_status/arm_status/evidence_ids/reason`）与空事件集的 `empty_event_basis`。
ACCEPT 必须完整覆盖事件；`evidence_ids` 必须存在于当前报告 `evidence_index`；审核记录
保存 annotation digest、qc_ref、generation 与服务端时间。依据变化后旧确认不得沿用。
旧 schema=1 / cv=7 兼容流转没有报告证据索引，但人工 `ACCEPT` 同样必须提交 `event_confirmations`，逐条覆盖已提交事件，并提供语义、起止、手臂结论与理由。该清单由服务端从本轮冻结标注读取并随审核命令记录；无法读取事件集时拒绝确认。旧规则 issues 仍是机器提示，不能替代这份逐段人工审核。
契约见 [证据与候选](ai-annotation-qc-evidence-contract.md)。

### 清单身份保护与幂等 TTL（2026-11-10）

`POST /v1/training/snapshots` 除幂等记录外，同一 WriteBatch 写入身份记录
`training/snapshot-id/<project>/<snapshot_id>`（`schema_version`、`project_id`、
`snapshot_id`、`create_key_sha256`、`create_fingerprint`、`created_by`、`created_at`、
`lifecycle=RESERVED|PURGED`）。身份记录随 meta CF 快照复制，不随幂等 TTL 回收。

创建缓存被正常回收后，同键重发按以下顺序裁决（拒绝分支不写身份、清单、证据、pin 或成功
幂等记录）：

| 主记录 / 身份情况 | 结果 |
| --- | --- |
| 主记录不存在但身份为 RESERVED，或 PURGED 身份与主记录同时存在 | 409 `snapshot_identity_inconsistent`（保留现场，禁止用创建覆盖修复） |
| 可确认的创建指纹不同 | 409 `idempotency_conflict` |
| 主记录存在（指纹相同或未知） | 409 `snapshot_exists`，`details.snapshot_id` 返回已有 ID |
| 主记录不存在、身份为 PURGED、无指纹冲突 | 410 `snapshot_purged`（创建新清单必须使用新键） |
| 二者均不存在 | 正常创建并原子保留身份 |

缓存尚在时仍回放首次创建响应（历史响应）；当前状态通过 GET 确认。旧清单缺身份记录时
主记录本身足以阻止覆盖；首次以 cv=9 purge 旧清单时同批生成 PURGED 身份，未知创建指纹
显式记为 null。旧版本已 purge、且主记录与缓存均消失的 ID 无法由补丁自动证明曾存在，
需要时从可信备份/交付台账导入。

### 撤回时间与保留期（2026-11-10）

- 首次 FROZEN/ACTIVE → WITHDRAWN：把命令 `now_ms` 写入 `withdrawn_at_ms`。
- 已 WITHDRAWN 且时间为有效正整数：保留原时间；新原因追加历史，不延后 purge。
- 已 WITHDRAWN 但时间缺失或非正整数：按本次确认撤回命令的 `now_ms` 保守补录，并在
  撤回历史标记 `retention_restarted=true`。
- 自动撤回（审核 `RETURN_FOR_EDIT`/`ESCALATE`/`REJECT_DATA` 等实际影响冻结清单的分支）
  与手动 `snapshot-withdraw` 使用同一规则；非冻结清单或非法命令时间返回业务错误，
  不产生部分写入。
- purge 先检查 `now_ms >= withdrawn_at_ms`，再比较经过溢出检查的保留期毫秒数；时间缺失
  仍拒绝直接 purge，不能把 0 当作早已到期。

### 新增/变更错误码

| 状态 | code | 含义 |
| --- | --- | --- |
| 409 | `snapshot_exists` | 创建编号对应的清单已存在；`details.snapshot_id` 给出 ID |
| 410 | `snapshot_purged` | 该创建编号对应的清单已被彻底清除；创建必须换新键（终态，不重试） |
| 409 | `snapshot_identity_inconsistent` | 身份记录与主记录矛盾；保留现场，需人工调查/修复 |
| 409 | `config_unavailable` | 存量质检配置的已知字段非法；阻止新质检任务，需管理员修正 |
| 422 | `invalid_request` | cv=9 配置补丁未知字段、类型/范围/跨字段约束不满足 |


## 主动学习验证反馈与人工计划

先经现有包 API 保存并发布外部报告，再通过下列接口检查固定文件。两条路由使用当前项目的
`data.read` 会话权限；支持 Cookie 或程序会话 Bearer，不接受旧项目令牌。

- `GET /v1/active-learning/capability`：返回主工作流 `enabled`、独立的 `feedback_inspection_enabled` 和检查上限，以及 `recollection_proposal_enabled`（cv=41）、`recollection_annotation_proposal_enabled`（cv=43）、`recollection_settlement_enabled`（cv=42）三个独立能力位。客户端仅在工作流启用且有项目写权限时显示写入操作，并按对应能力位区分复采提案、待标注提案与结算入口。
- `GET /v1/active-learning/feedback/inspect`：用 `package_id`、`version`、`manifest_digest`、`path`、`sha256` 固定一个已发布版本文件；验证实际字节摘要，分任务×场景返回报告声明的计数、指标和缺口。

检查不会登记反馈或生成计划。成功读取不代表证据权威、可比或可规划；独立测试报告仅供审计。
请求、响应和错误详见[反馈只读检查接口](active-learning-feedback-intake-contract.md)。

主工作流包括报告登记、固定库存、生成和修订草稿、确认、取消、交接和结果记录、固定版本导出。
写操作使用当前项目的 `data.manage` 写会话、`Idempotency-Key`，Cookie 写操作另要求 CSRF。
确认只冻结人工决定和选中名单、登记工作占用，不执行训练、部署或采集派发。

- `GET /v1/active-learning/feedback`：分页查看已登记反馈。
- `POST /v1/active-learning/feedback`：登记固定反馈文件和复核理由。
- `GET /v1/active-learning/inventories`：分页查看已冻结库存。
- `POST /v1/active-learning/inventories`：冻结固定库存文件，保留复核依据。
- `POST /v1/active-learning/recollection-preview`：只读计算接口，使用当前项目的 `data.manage` 与 `training.deliver` 会话权限。请求体包含 `feedback_ref`（`feedback_id` 与 `revision`）、`input_artifact`、`inventory_id`、`policy_ref`；文件引用固定包版本、Manifest 和文件摘要。预览读取已登记反馈、训练冻结证据、逐案例评估、已确认策略和库存，返回逐组决策、数量、依据与诊断原因。计算不创建计划或占用采集额度。[回传和策略设计](active-learning-recollection-design.md)
- `GET /v1/active-learning/plans`：分页查看计划。
- `POST /v1/active-learning/plans`：从固定库存和人工分组要求创建计划草稿。承接建议时额外提交 `proposal_ref: {preview, proposal_digest}`，分别取原四字段预览请求和选中分组的 `groups[].proposal_digest`。服务端重跑预览决定 `recollect_demo`（复采）还是 `annotate_existing`（待标注），客户端不能自选；类别与请求额度不符返回 `422 invalid_evidence`。一次承接一个薄弱分组。复采提案使用 cv=41 的历史 8 字段绑定：`annotation_quota` 为零、`recollection_target` 为建议范围内的正数并带 `instruction`；待标注提案使用 cv=43 的扩展绑定：`recollection_target` 为零、`annotation_quota` 为 `1..suggested_annotation_count` 且无 `instruction`，确认只预留精确候选、不承诺采集。两类提案操作都额外需要 `training.deliver`，详情与导出保留服务端核验的 `proposal_binding`。
- `GET /v1/active-learning/plans/{plan_id}`：查看计划及所选版本；已确认版本提供绑定正文摘要的 `plan_ref`，已确认且带 `proposal_ref` 的版本还返回 `recollection_work_items`。
- `GET /v1/active-learning/plans/{plan_id}/export`：导出一个明确指定的确认版本，受同样的 `recollection_work_items` 语义约束。
- `POST /v1/active-learning/plans/{plan_id}/revisions`：追加新的草稿版本，不重写已确认版本。
- `POST /v1/active-learning/plans/{plan_id}/confirm`：人工确认并冻结名单。复采提案确认时重跑预览，按项目、任务和场景原子登记承诺。证据变化或范围冲突返回 `409`。复采提案对应 `recollection_proposal_enabled`（`cv=41`）；待标注提案对应 `recollection_annotation_proposal_enabled`（`cv=43`），确认沿用原计划流程冻结候选，不创建采集任务或复采承诺。
- `POST /v1/active-learning/plans/{plan_id}/cancel`：人工取消，保留历史。提案承接计划须先处置全部绑定采集任务：执行单安全结束（已报告完成或已确认取消）、待处理回流/交付已处置、每个合格批次已通过固定结项反馈入账（credited/receipted）并完成额度结算；仍有未结清任务或扫描不可读时返回 `409 recollection_conflict`。待标注提案没有采集任务或复采承诺，取消不释放采集额度。此路径由 `recollection_settlement_enabled`（`cv=42`）启用。
- `POST /v1/active-learning/plans/{plan_id}/records`：登记交接、复采及标注、质量复核、训练消费和后续验证等固定记录；类型化结果使用 `cv=15`，已登记复采的当前证据复核使用 `cv=16`。接收外部报告不改写标注、质量、实际训练或验证状态。

`recollection_work_items` 只读投影该 `plan_ref` 绑定的采集任务：`status` 为 `available` 或 `unavailable`，并给出 `task_count`、`settled_task_count`、`unsettled_task_count`、`items`、`truncated` 和 `max_items`。`items` 最多 128 条；超过时只截断明细并置 `truncated=true`，计数仍覆盖全部匹配任务，每条含 `collection_task_id`、`task_id`/`scene_id`、状态、`target_count`、`allocation`、`settlement`、`unsettled` 及结项摘要。项目内扫描超过 4096 个任务、分页失败、任一记录不可解析或引用不一致时整体返回 `{"status":"unavailable","items":[]}` 并失败关闭，不按零任务、已结清或空列表推断。

已确认版本的详情与 JSON 导出保留原始引用及类型化结果。
计划分组仍拒绝 `condition_id`、`condition_ref`、`condition_target`；当前额度与提案范围只到 `task_id`×`scene_id`，不提供条件级配额。
端点和升级边界见[主动学习人工工作流契约](active-learning-workflow-contract.md)，外部文件见
[主动学习固定证据格式](active-learning-evidence-artifacts.md)。

## 采集任务与执行单

可以人工建立独立任务，或明确承接一个已确认主动学习计划分组。接口使用已选择项目的 Cookie 或程序会话，不接受旧项目令牌。
读需要 `data.read`，写需要 `data.manage` 和项目写权限；写必须提供 `Idempotency-Key`，
Cookie 写另要求 CSRF。每次用户操作使用一个新幂等键；原请求重试复用原键和原正文。
可用 `X-Project-ID` 指定会话当前项目的预期值；不一致返回 `404`，该头不能切换或覆盖项目。
基础采集写入和交接使用 Raft `cv=17`；任务修订及进入修订模型后的相关写入使用 `cv=18`；计划来源创建与计划反馈使用 `cv=19`；归属差异审计（hold/no_credit）使用 `cv=20`；归属纠正 resolve/credit 与 correction-aware close 使用 `cv=21`；`reported_done` 执行方报告汇总使用独立的 `cv=22`；完成生命周期（pending_acceptance/resume/cancel）、pending 回流提升和只读观察导出使用独立的 `cv=23`。以上均为独立固定字面量，最高版本漂移不改变既有命令语义；滚动升级须等集群成员支持对应版本。

以下路径以 `/v1/collection-tasks` 为前缀，`{id}` 是平台生成的采集任务 ID，不是语义 `task_id`。
除创建、回流登记和固定结项反馈外，每个 POST 都须在 JSON 对象中提供上次详情返回的 `expected_state_version`；版本过期返回
`409`，客户端重新读取后由人决定是否提交。POST 正文至多 16 KiB；不接受指定项目、登录操作者、状态或验收数量。

- `GET /v1/collection-tasks/capability`：返回 `enabled`、`handover_enabled`、`revisions_enabled`、`order_lifecycle_enabled`、`order_report_enabled`、`plan_source_enabled`、`plan_feedback_enabled`、`attribution_enabled`、`attribution_resolve_enabled`、`attribution_receipt_resolve_enabled`、`task_lifecycle_enabled`、`pending_returns_enabled`、`observation_export_enabled` 和回流 `limits`。Web 仅在对应能力显式启用时显示入口。`attribution_receipt_resolve_enabled` 是回执条目 resolve 的增量能力；旧服务不返回该键时按未开启处理，不显示回执 resolve 入口，也不影响既有 hold/no_credit 审计。`task_lifecycle_enabled`、`pending_returns_enabled`、`observation_export_enabled` 是 cv23 完成生命周期、pending 回流和只读观察导出的独立能力位；任一为 `false` 或缺键时 Web 不展示对应入口，不能由一次请求成功推断支持。
- `GET /v1/collection-tasks`：`limit`（1–200，默认 50）和不透明 `cursor`；返回 `{items,next_cursor}`。
- `GET /v1/collection-tasks/{id}`：默认返回生效任务版本；可选 `revision=N` 查看该版本的要求、执行单、Episode、计数和结项。项目外 ID 返回 `404`，旧版本不作为当前计数。
- `POST /v1/collection-tasks`：`task_id`、`scene_id`、`instruction`、`target_count`（1–512）、`owner_id`、人工需求 `reason`；创建草稿。单任务最多登记 512 次尝试。
- `POST /v1/collection-tasks/{id}/confirm`：冻结任务要求及固定 `ref`，不派发或启动机器人。
- `POST /v1/collection-tasks/{id}/orders`：`operator_id`、`robot_id`、`allocated_count`（正整数）；`planned_start_at`、`planned_end_at` 可选，使用带时区的 RFC 3339。返回含固定执行单引用的新任务状态。
- `POST /v1/collection-tasks/{id}/episodes`：`execution_order_id` 和 `artifact: {package_id,version,manifest_digest,path,sha256}`。登记当前项目已发布的固定 Episode JSON；同一尝试可随证据到齐更新固定入口，不增加尝试数。
- `POST /v1/collection-tasks/{id}/refresh`：重查现有固定证据及质量流程，更新验收观察。已结项也可复核，不重写历史结项。
- `POST /v1/collection-tasks/{id}/dispositions`：`execution_order_id`、`disposition`（`reported_done` 或 `cancel_unconfirmed`）、`reason`；登记人工获知的结果，不确认机器实时状态。
- `POST /v1/collection-tasks/{id}/close`：`reason`；须已处理所有执行单、已登记证据可完整复核，且合格数仍达标。保存结项时的依据。
- `POST /v1/collection-tasks/{id}/reopen`：`reason`；人工重新开启已结项任务，保留历史结项。
- `POST /v1/collection-tasks/{id}/pending-acceptance`（cv=23）：`expected_state_version`、`reason`；仅 `in_progress` 可登记本轮现场工作结束，进入 `pending_acceptance`。待验收期间不得分配新执行单、签发新交接、创建/激活/丢弃修订或替换执行单；既有执行单的处置、逐条登记/交付、取消请求/确认仍按原规则处理。
- `POST /v1/collection-tasks/{id}/resume`（cv=23）：`expected_state_version`、`reason`；仅 `pending_acceptance` 可返回 `in_progress`，不改变已登记交付、验收和观察记录。
- `POST /v1/collection-tasks/{id}/cancel`（cv=23）：`expected_state_version`、`reason`；仅 `in_progress`/`pending_acceptance` 且当前合格数未达目标。取消是终态，保存当时 `cancel_counts` 与 `cancel_observed_at`，不声称设备停止；取消后的迟到事实只保留回执/审计，不增加合格数，也不能重开或结项。
- `GET /v1/collection-tasks/{id}/observation/export`（cv=23）：只读；只接受查询参数 `expected_state_version=N` 且必须等于当前任务状态版本。返回 `schema_version=1`、`kind="observation"` 的完整观察快照；版本过期 `409 version_conflict`，读取期间任务/执行单/证据守卫变化 `409 evidence_changed`，任务已取消或证据不可复核时拒绝，不返回部分名单。下载文件可交给既有 `sp-admin collection export`。

创建成功为 `201`，其余写入成功为 `200`。上述写入返回任务详情；下列交接路由返回交接信封或回流回执。
详情中的 `ref` 是固定要求引用（ID、`revision`、`sha256`），和并发控制用的 `state_version` 不是同一个值。
`orders`、`episodes` 可按 `execution_order_id` 归集；`counts` 分列已登记、已保存、已交付、待处理、拒绝、
排除、合格和缺口等数量。没有证据的现场尝试不纳入统计。`observed_at` 是最近一次全量核验时间，不是实时状态；
个别 Episode 可有不同观察时间，`observation_complete=false` 表示至少一集未能复核。
`target_met` 代表观察时达标，不等于 `status=completed`。已结项后的新核验不会修改 `closures` 中的历史数量。
结项摘要包含执行单处置、证据条数和 `episode_evidence_sha256`；原始逐集依据可按 `closure_id` 下载。

### 完成生命周期与观察导出（cv=23）

`task_lifecycle_enabled`、`pending_returns_enabled`、`observation_export_enabled` 都要求当前节点为 voter、无在途 conf，且 cv22/cv23 支持门控满足；能力位为 `false` 或缺键时，Web 不展示对应入口。完成生命周期使用独立固定字面量 `collection_task_completion_v1`，不回写 cv17..22 的历史命令。

- **待验收与恢复**：`POST .../pending-acceptance` 只接受 `in_progress`，正文仅 `expected_state_version` 和 `reason`；成功写入 `pending_acceptance` 并把 `state_version` 加一，审计标记 `equipment_status_asserted=false`。`POST .../resume` 只接受 `pending_acceptance`，恢复 `in_progress`；两条路径都不改写此前交付、登记或观察。待验收期间新分配、新签发、修订/激活/丢弃和替换执行单均 `invalid_state`；既有执行单处置、逐条登记/交付及取消请求/确认继续。
- **取消**：`POST .../cancel` 只接受 `in_progress`/`pending_acceptance`，且当前 `qualified_count < target_count`；已达标应按结项处理。取消固定当时计数和观察时点（`cancel_counts`、`cancel_observed_at`），是终态，保存 `equipment_status_asserted=false`。取消后的迟到 Episode/事件只进入回执或审计，不增加合格数、额度或设备状态，也不改写原结项依据；取消任务不能重开或结项。
- **pending 回流**：`POST .../returns` 只在已签发出站记录被证明不存在（读取错误不降级为缺失）、且清单固定任务/执行单引用能绑定当前任务与执行单时，进入 `pending_reference` 暂存。请求仍是完整五字段 `artifact` 固定引用（`package_id`、`version`、`manifest_digest`、`path`、`sha256`）；服务端按项目维护 `transfer_id` 归属，其他任务不能用同一 ID 另起 pending 或最终回执。首次 pending 返回 `affects_counts=false`、`missing_dependency.code=outbound_reference_missing`，不增加尝试、交付、合格或额度，`GET .../returns/{transfer_id}` 可读该 pending 回执。若 Leader 预检时出站尚不存在、apply 时权威出站已到达，则不写 pending/回执/成功幂等记录，返回可重试 `409 evidence_changed`；同一请求和同一 `Idempotency-Key` 可安全重试。该情况尚未形成 pending 回执，不要按已持久化 pending 换新键。
- **最终提升**：实际签发出站到达后，只有**同一五字段 artifact** 加**新的 `Idempotency-Key`** 才重新求值并写最终回执；沿用 pending 请求的旧键只重放 pending 回执。已持久化 pending 的最终提升必须换新键；上条竞态返回的 `409 evidence_changed` 不是已持久化 pending，同一键重试即可重新准备。服务端重新校验签发引用、任务/执行单固定引用、清单字节、Episode 证据与事件。最终回执保留首次 pending 的 `received_at`/artifact 于 `pending_reference`，首次 pending 记录不覆盖；最终回执本身按首张重放，不重复计数。不同已发布包即使清单字节相同也返回 `transfer_conflict`，pending 阶段和重放不产生合格数，最终接收只计一次。
- **历史签发**：已存在的签发出站记录仍是回流依据；迟到数据按其签发时的固定任务/执行单引用接收并保留原归属，pending 分支不得替换、补发或改写已签发交接。旧 cv17/18/22 命令不能创建 pending，未启用 cv23 时缺失签发仍按 `reference_mismatch` 拒绝。
- **观察导出**：`GET .../observation/export`（查询参数 `expected_state_version=N`）只读，要求恰好一个查询参数且等于当前任务状态版本；服务端在慢读取后重新核对任务版本、执行单报告投影和 Episode 固定 pin/守卫，变化返回 `409 evidence_changed`，版本过期返回 `409 version_conflict`。响应为完整 `schema_version=1`、`kind="observation"` 快照，`observation_complete=true`、`truncated=false`、`has_more=false`；已取消任务 `409 task_cancelled`，证据不可复核时拒绝，不返回部分名单。页面下载后交给既有 `sp-admin collection export --input ... --output ...` 生成 `evidence.json`、`worklist.csv` 与校验文件；导出不推进状态、不改变计数。

后端/HTTP 覆盖仍在进行中，本节只声明当前静态路由与契约，不据此声明验收通过。

### 不可变任务修订与结项证据

- `GET /v1/collection-tasks/{id}/revisions`：返回 `active_revision` 和各版本的 `items`，包含 `revision`、状态、`ref` 与变更原因。
- `POST /v1/collection-tasks/{id}/revisions`：`expected_state_version`、`reason`，并提供至少一项有实际变化的 `task_id`、`scene_id`、`instruction`、`target_count` 或 `owner_id`。只创建新草稿，不改变生效版本。
- `POST /v1/collection-tasks/{id}/revisions/{revision}/activate`：`expected_state_version`、`reason`。明确切换生效版本，旧要求、执行单和结项保留，旧合格数不自动迁移。
- `POST /v1/collection-tasks/{id}/revisions/{revision}/discard`：`expected_state_version`、`reason`。放弃未生效草稿，不复用其版本号。
- `GET /v1/collection-tasks/{id}/closures/{closure_id}/export`：返回固定任务引用、结项时的 `observed_at`、`state_version`、`counts`、逐集 `episodes` 及 `episode_evidence_sha256`，不是当前有效性查询。结果可以交给 `sp-admin collection export --input closure.json --output evidence-dir` 生成原始 JSON、CSV 与校验文件。

### 执行单改派与取消确认

用 `order_lifecycle_enabled` 判定能力。以下写入均需要 `expected_state_version`、与路径执行单一致的 `execution_order_ref`（`execution_order_id`、`revision`、`sha256`）和 `reason`。

- `GET /v1/collection-tasks/{id}/orders/{order_id}/revisions`：读取执行单链，含固定引用、`supersedes` 和取消状态。
- `POST /v1/collection-tasks/{id}/orders/{order_id}/revisions`：另传实际计划的 `operator_id`、`robot_id`、`allocated_count`，可选 `planned_start_at`、`planned_end_at`。创建新的执行单 ID 并以固定引用替换原单；原单记录和既有交付不改写，替换不表示设备已停采。
- `POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-request`：另传 `request_id`（与 `transfer_id` 同形状），只登记取消请求，等待执行方回执；新到达的条目保留在收据但不进合格计数。
- `POST /v1/collection-tasks/{id}/orders/{order_id}/cancel-confirm`：另传 `request_id`、`cancel_record_id`、`producer: {component,version}`、`occurred_at`。必须引用已登记的 `cancel_received`，其 `cancel_request_id` 必须等于请求 ID，回执不得早于请求。未携带请求 ID 的旧事件只作现场报告，不可据此确认取消。

### 主动学习来源与固定结项反馈

依据 `plan_source_enabled` 和 `plan_feedback_enabled` 显示相应入口。创建时可额外提交 `source: {kind: "active_learning", plan_ref: {plan_id, revision, sha256}}`。
`plan_ref` 取自已确认计划详情，其 `sha256` 是不可变计划正文的摘要，不是 `selection_digest`；`task_id` 和 `scene_id` 须匹配有复采目标的同项目分组。创建和确认不会自动派单或增加计划额度。

只有复采提案（cv=41）产生采集承诺；待标注提案（cv=43）没有采集来源或复采额度。承接复采提案的采集任务须使用承诺中的精确 `plan_ref` 和 `instruction`。创建草稿时校验剩余额度，确认时原子分配 `target_count`，在详情中返回 `recollection_allocation`。同一承诺下任务的累计分配量受计划目标约束。超额返回 `409 recollection_quota_exceeded`，来源、指令或已占用范围冲突返回 `409 recollection_conflict`。

**复采结算（`recollection_settlement_enabled`，cv=42）。** 已确认但未派单的提案任务可直接取消，释放未使用额度；已派单任务必须先处置全部执行单。若不能完成目标，可在 `/close` 正文中加 `accept_shortfall: true`，由平台重验已交付证据并固定实际合格数量和缺额。合格交付通过原结项反馈回写；只有可证明未填补的额度可释放。取消、缺额结项与额度更新同批提交，保留原分配和历史回执。提案计划级取消另要求全部绑定任务的执行单、回执和结项反馈已结清；现有人工计划和普通采集任务沿用原生命周期规则。

- `GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template`：用 `batch_id` 查询一个真实结项批次，返回包含 `.artifact` 的固定反馈模板。`.artifact` 是供发布的 JSON 正文，不是固定平台文件引用。
- `POST /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback`：`batch_id`、已发布反馈文件的固定 `artifact` 引用和 `reason`。在同一事务提交采集回执及主动学习入账结果，返回 `record_seq` 等追溯字段；只由既有主动学习账本裁决新入账。
- `GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback`：用 `batch_id` 读取历史首张回执。相同批次、固定文件引用和原因重传返回首张回执，异内容冲突。历史回执不证明证据当前有效，当前状态仍按主动学习复核判断。

### 归属差异审计

`attribution_enabled` 表示可以登记和读取差异；`attribution_resolve_enabled=false` 时已登记 Episode 只能登记审计决定，`attribution_receipt_resolve_enabled` 缺省或为 `false` 时回执条目只保留 hold/no_credit 审计流；两者都不能改变当前合格数。未从执行方获得可靠尝试总数时，执行单的 `reported_attempt_count` 保留 `null`；`remaining_allocated_count` 是平台按执行单口径计算的剩余额度，不表示还有多少未交付尝试。

- `GET /v1/collection-tasks/{id}/assignment-differences`：返回 `items`、`next_cursor`、`has_more` 和 `authoritative_watermark`。支持 `limit`（1–200）；有 `cursor` 时须提交上页水位作为 `expected_watermark`。水位变化后从第一页重读。
- `POST /v1/collection-tasks/{id}/assignment-differences`：`expected_state_version`、`record_id`、可选 `supersedes_record_id`、`subject`、`review`。`subject` 是 `{kind:"registered_episode_pin",episode_id,source_group_id?}` 或 `{kind:"receipt_item",transfer_id,episode_id,item_sha256}`；`review` 至少含 `decision` 和 `reason`。审计模式接受 `hold` 或 `no_credit`，返回固定 `event` 及 `affects_counts:false`，不接受客户端自填实际采集事实、合格结论或计数。重放同一决定不追加记录；异内容或前驱不符返回冲突。
- `POST /v1/collection-tasks/{id}/attribution-corrections`（cv=21）：`attribution_resolve_enabled` 表示已登记 Episode 的 resolve/credit 与撤销入口是否可用，`attribution_receipt_resolve_enabled` 是 `receipt_item` 的独立增量能力；对应能力为 `false` 或键缺失时只能登记 hold/no_credit 审计决定，Web 只在 `attribution_enabled` 与对应 resolve 能力同时为真时展示 resolve/撤销入口；写入还要求全部 Raft 成员支持 cv21，否则按版本门控拒绝。本路由只是既有归属纠正路由的 subject 分支，没有新增路由。写入口要求项目 `data.manage` 权限和 `Idempotency-Key`，正文只接受 `expected_state_version`、`record_id`、可选 `supersedes_record_id`、`subject`、`review`。`subject` 与 cv=20 相同：`{kind:"registered_episode_pin",episode_id,source_group_id?}` 或 `{kind:"receipt_item",transfer_id,episode_id,item_sha256}`；`review` 只接受 `decision`、`reason`、`resolved_task_ref`、`resolved_order_ref`、`credit_task_ref`。服务端以 `expected_state_version` 做 CAS，版本不符返回 `409 version_conflict`；同一 `record_id` 与相同内容的重放先于 CAS 返回首次 `event`（`status:"replayed"`、`affects_counts:false`），异内容或前驱不符返回 `409 content_conflict`/`409 predecessor_conflict`。`resolve` 必须同时给出原始执行的 `resolved_task_ref`、`resolved_order_ref` 和当前生效修订的 `credit_task_ref`。对 `registered_episode_pin`，前两者必须精确等于该不可变登记行中的原始任务修订/执行单；对 `receipt_item`，外层回执上报的任务/执行单 A 保持不可变，服务端不据此改写回执或验收事实，前两者必须精确等于服务端按固定引用重新核验的嵌套 Episode/来源 pin 所证明的实际任务/执行单 B。两种 subject 的 `credit_task_ref` 都必须精确等于当前生效修订，只允许同任务等效修订记 credit。错选回执外层 A、缺少或不匹配的 support pin，或把 credit 指向历史修订，均拒绝且不改变计数；嵌套 Episode/来源 pin 缺失或格式错误时不能建立 resolve 绑定，只能 hold/no_credit 审计；事件中的 `original_reported` 原样保留外层上报（包括错误的 A；上报缺失时为 `null`），不重写原始采集声明。证据必须是已按标准上传/发布流程固定的 Episode JSON 引用（`artifact: {package_id,version,manifest_digest,path,sha256}`），本路由不接受上传；服务端按固定引用重读实际字节、清单摘要、交付状态和当前质检守卫，只有已保存、已交付且当前质检合格的字节才可记 credit，其余返回 `evidence_changed`、`evidence_not_qualified` 或 `reference_mismatch`，不采信客户端自填实际事实、合格结论或计数。`resolve` 写 `resolved` 覆盖并返回 `affects_counts:true`；`hold`/`no_credit` 追加审计决定并撤销该 Episode 当前的 `resolved` 覆盖（`credit_task_ref` 置空），仅当确实撤销既有 credit 时 `affects_counts:true`，否则为 `false`。`affects_counts` 是服务端实际结果字段，不是客户端可指定的输入；当前合格数只在服务端按固定引用重新核验并重算投影后才变化，撤销不会重写原执行单、原始采集声明、历史结项导出或既有主动学习结果。`supersedes_record_id` 必须精确指向该 Episode 当前记录。响应含 `event`、`overlay`、`record_id`、`content_sha256` 和 `state_version`。当前已验收的后端/HTTP 与本地真实浏览器路径覆盖已登记固定 Episode，以及错误外层回执 A、由已保存/已交付且当前质检合格的嵌套 Episode/来源 pin 证明实际 B 的回执条目；回执 item 无需已有登记 Episode 行，候选执行单只能取自同项目/同任务已授权精确修订中该 Episode 的绑定。缺/坏嵌套 pin 仍只能审计，客户端显式等效声明和真实物理批次验收仍未完成。

固定 Episode 文件格式、归属、去重与首批范围见[采集任务设计 §7](collection-task-management-design.md#7-web公开-api-与实现边界)。

### 执行方报告汇总（cv=22）

`order_report_enabled=true` 时，回流清单的 `reported_done` 执行事件可携带执行方声明：
`reported_attempt_count`（0–1000000）、`reported_saved_count`（0..attempt）、`coverage`
（新提交仅 `complete`/`partial`）、可选 `attempt_ids`（最多 512 个唯一 attempt 身份）和可选
`supersedes_report_id`。这些字段只允许在 `event_type=reported_done` 时出现，且只出现在
`POST /v1/collection-tasks/{id}/returns` 的 `manifest.execution_events` 中；一旦出现任一
汇总字段，`reported_attempt_count`/`reported_saved_count`/`coverage` 必须同时给出，其他事件
类型携带这些字段按 `manifest_invalid` 拒绝。完全没有汇总字段时请求仍按 `cv=17/18` 处理。

报告事件身份由同一源组件 `producer.component` + `record_id` 组成，并在首次落盘时绑定
不可变的项目/任务/转移/`execution_order_ref`；`supersedes_report_id`
是替换时必须显式给出的前驱报告 ID。同一 `transfer_id` 的完全相同回执重放幂等；事件身份
首次落盘后，同一 `producer.component`+`record_id` 即使内容相同，也不得跨不同 `transfer_id`、
任务或执行单复用；此类复用按 `transfer_conflict` 或 `content_conflict` 拒绝，且不写事件、
不覆盖任何执行单的报告投影。`record_id` 与 `supersedes_report_id` 都按执行事件的
业务 ID 语法校验：1..256 个 UTF-8 字节、非空、不含 ASCII 控制字符（U+0000–U+001F、
U+007F），允许 `/`；不要套用 `transfer_id` 的 1..64 位 ASCII 字母/数字/`-`/`_` 规则。

声明按提交值 append-only 保留：`producer`、`record_id`、计数、`coverage`、`attempt_ids` 与
`supersedes_report_id` 均不被平台观测值改写；平台只另行投影 `observed_attempt_count` 等
观测值，不用观测值回填或覆盖外部声明。`coverage=complete` 表示执行方声明已枚举全部尝试
（0/0 也是合法声明），`partial` 表示只覆盖部分尝试；`unknown` 不是可提交值，只表示没有
可信、完整分母的缺失/历史投影，绝不能被强制当作 0。没有签名报告时读取投影同样保留
`reported_attempt_count:null` 与 `coverage:"unknown"`。

最小声明可以如实给出零次尝试；`attempt_ids` 是可选的，缺失时不得补造身份：

```json
{
  "schema_version": 1,
  "record_id": "collect-order-20261126-a/reported-done/1",
  "producer": {"component": "robot_007/collection", "version": "1.2.0"},
  "event_seq": 2,
  "event_type": "reported_done",
  "occurred_at": "2026-11-26T09:00:00Z",
  "operator_id": "operator_001",
  "robot_id": "robot_007",
  "execution_order_ref": {
    "execution_order_id": "collect-order-20261126-a",
    "revision": 1,
    "sha256": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "reported_attempt_count": 0,
  "reported_saved_count": 0,
  "coverage": "complete"
}
```

替换当前报告时必须显式给出前驱 `supersedes_report_id`（精确等于当前 `report_record_id`）；
`event_seq` 必须严格大于当前报告，`occurred_at` 不得早于当前报告（相等允许）：

```json
{
  "schema_version": 1,
  "record_id": "collect-order-20261126-a/reported-done/2",
  "producer": {"component": "robot_007/collection", "version": "1.2.0"},
  "event_seq": 3,
  "event_type": "reported_done",
  "occurred_at": "2026-11-26T10:00:00Z",
  "operator_id": "operator_001",
  "robot_id": "robot_007",
  "execution_order_ref": {
    "execution_order_id": "collect-order-20261126-a",
    "revision": 1,
    "sha256": "5555555555555555555555555555555555555555555555555555555555555555"
  },
  "reported_attempt_count": 4,
  "reported_saved_count": 3,
  "coverage": "partial",
  "attempt_ids": [
    "robot_007/batch-a/attempt-000001",
    "robot_007/batch-a/attempt-000002"
  ],
  "supersedes_report_id": "collect-order-20261126-a/reported-done/1"
}
```

报告只是生产者声明，不是平台验收：它不替换 `registered_attempt_count`、`delivered`、
`qualification`、`assigned_quota`、执行单状态或设备状态，也不推断成功或停止。回执逐事件标记
`report_only=true`、`affects_counts=false`、`device_state_changed=false`、
`order_status_changed=false`；`reported_done` 本身仍只是现场报告，不证明设备已停止。
任务详情的执行单分列 `reported_attempt_count`、`reported_saved_count`、`coverage`、
`report_record_id`、`reported_at`、`report_event_seq`、`report_supersedes_report_id`、
`report_attempt_ids` 和 `report_only`。没有签名报告时保留 `reported_attempt_count:null`、
`coverage:"unknown"`。

执行单详情另给出平台侧只读投影：`observed_attempt_count` 是该执行单在查看版本下已接收的
Episode 行数（含 `not_saved`），与执行方声明的 `reported_attempt_count` 独立；
`remaining_allocated_count` 为 `max(allocated_count - observed_attempt_count, 0)`。
后者只是按分配额度计算的显示余量，不是补采建议、目标缺口或验收结论；目标缺口看
`counts.shortfall`。任务级 `counts.reported_attempt_count`/`reported_saved_count` 只有在
至少一个当前有效执行单有报告、且所有当前有效执行单都有报告时才给出数字；任一执行单缺报告
时为 `null`，已有其他报告时任务级 `coverage` 为 `partial`，完全没有报告时为 `unknown`。
所有当前有效执行单都有报告时，任一当前报告为 `unknown` 则任务级 `coverage` 为 `unknown`，
否则任一报告为 `partial` 则降为 `partial`，全为 `complete` 时才是 `complete`。
`null`/`unknown` 表示没有可信完整分母，不能按 0 处理，也不能由已观测尝试数反推。示例投影：

```json
{
  "orders": [{
    "execution_order_id": "collect-order-20261126-a",
    "allocated_count": 4,
    "reported_attempt_count": 4,
    "reported_saved_count": 3,
    "coverage": "partial",
    "report_record_id": "collect-order-20261126-a/reported-done/2",
    "report_event_seq": 3,
    "report_supersedes_report_id": "collect-order-20261126-a/reported-done/1",
    "report_only": true,
    "observed_attempt_count": 1,
    "remaining_allocated_count": 3
  }],
  "counts": {
    "reported_attempt_count": 4,
    "reported_saved_count": 3,
    "coverage": "partial",
    "registered_attempt_count": 1,
    "qualified_count": 0
  }
}
```

事件身份按同一源组件 `producer.component` + `record_id` 稳定存取，并整体绑定首次落盘的
项目/任务/转移/`execution_order_ref`：绑定完全相同且内容一致才幂等返回
`already_received`，不追加事件、不改变 current；换任务、换转移或换执行单固定引用返回
`conflict/content_conflict`（普通事件为 `event_conflict`），不写事件，也不能改变第二个
执行单的报告投影；绑定相同但内容不同同样冲突。该判重先于当前报告竞争，旧事件重放不会因
current 已前移被误判为前驱冲突。同一执行单同一时间只有一个当前报告投影；新 `record_id`
必须显式给出 `supersedes_report_id` 且精确等于当前 `report_record_id`，服务端另校验
`event_seq` 必须严格大于当前报告、`occurred_at` 不得早于当前报告（相等允许），否则返回
`conflict/report_conflict`。被替换报告不删除、不改写，仍以 append-only 执行事件保留；
详情只投影 current，历史可由事件记录复核。`producer` 只是报告来源声明，不认证操作员；
实际 `operator_id`/`robot_id` 也按事实记录，不改变分配或设备状态。事件和清单不携带凭据、
令牌、密钥或 Cookie；`operator_id`/`robot_id` 只是声明，不是认证凭据。

离线打包与复核使用 `sp-admin collection`（`pack-return` 接受 0/0 的 `complete` 报告，
要求 `saved<=attempt` 且 `coverage` 为 `complete`/`partial`；`attempt_ids` 可选、唯一且
不超过 512 项；`coverage=complete` 时若提供 `attempt_ids`，其长度必须等于
`reported_attempt_count`）：

```bash
sp-admin collection pack-return \
  --input ./collection-handover/outbound-20261126-001 \
  --episode ./collector/attempt-000001.json \
  --events ./collector/execution-events.jsonl \
  --transfer-id return-20261126-001 \
  --created-at 2026-11-26T10:00:00Z \
  --output ./collection-handover/return-20261126-001 \
  --json

sp-admin collection verify \
  --input ./collection-handover/return-20261126-001 \
  --direction return --json
```

`pack-return` 只复制 Episode 描述与执行事件，不复制原始 HDF5、控制或凭据文件；
`verify` 只读核验清单、校验和、固定引用与事件字段，不联网、不判定采集成功或验收合格。
`pack-return` 与采集端的 `pack-capture → publish-capture` 链路现在都原样透传
`supersedes_report_id`；替换当前报告无需绕开 CLI 或等待额外字段支持。

### 离线交接与批量回流

`transfer_id` 为 1–64 位 ASCII 字母、数字、`-`、`_`，
首位须为字母或数字；在项目内按出站和回流方向分别唯一。

- `POST /v1/collection-tasks/{id}/handovers`：`{execution_order_id, transfer_id, expected_state_version}`。仅为进行中的任务和未处置的执行单签发。响应的 `files` 将相对路径映射为精确 UTF-8 文本，含 `tasks/task.json`、`orders/order.json`、`manifest.json` 与 `checksums.sha256`；不含凭据。相同任务和执行单用同一 ID 重试时返回首次信封。
- `GET /v1/collection-tasks/{id}/handovers`：当前任务的签发摘要，每项含 `transfer_id`、`manifest_sha256`、`execution_order_id`、`created_at`。
- `GET /v1/collection-tasks/{id}/returns`：当前任务的回执摘要，每项含 `transfer_id`、`manifest_sha256`、`status`、`received_at`。最终回执先于仍待补引用的记录，同一笔的最终回执覆盖暂存列表项。
- 两个列表均要求项目会话与 `data.read`，接受 `limit`（默认 50，范围 1–200）和 `cursor`，返回 `{items, next_cursor}`。每个阶段按存储键顺序扫描。即使当前页无匹配项，只要 `next_cursor` 非空就可以继续。游标绑定项目、任务和列表类型，各页分别捕获快照。
- `GET /v1/collection-tasks/{id}/handovers/{transfer_id}`：读取原签发信封，供重新下载和核验。
- `POST /v1/collection-tasks/{id}/returns`：`{artifact: {package_id, version, manifest_digest, path, sha256}}`，只接受当前项目已发布的 `manifest.json` 固定引用，不传 `expected_state_version`。签发记录存在时按其固定任务/执行单引用接收，首次登记会核验已发布包的文件集合和实际字节，最多 16 集、64 个声明文件及 256 条执行事件。`reported_done` 可携带上述 cv=22 汇总声明。已签发出站被证明不存在且 cv23 可用时，按 `pending_reference` 暂存（见[完成生命周期与观察导出](#完成生命周期与观察导出cv23)）；pending 只保存完整五字段 artifact pin，不计数，最终提升必须使用同一 artifact 和新的 `Idempotency-Key`。相同任务和 ID 重传相同清单返回首次回执；同 ID 异清单或异任务返回 `409 transfer_conflict`。
- `GET /v1/collection-tasks/{id}/returns/{transfer_id}`：读取首次持久化回执；`pending_reference` 阶段返回 pending 回执，最终提升后返回最终首张回执。`items` 和 `execution_events` 分列 `accepted` / `already_received` / `conflict` / `rejected` 及原因；接收不等于验收合格。`received`、`started`、`reported_done`、`cancel_received` 是执行方报告，不改变执行单状态，也不证明设备已停止；携带汇总的 `reported_done` 仍标记 `report_only=true`。已登记取消处置或任务已结项时，迟到条目保留在回执中、但不计数。已签发交接不存在且未进入 cv23 pending 时按 `reference_mismatch` 拒绝；暂态证据不可复核时整批重试，不生成最终回执。
- 回流接收最多 16 集、64 个声明文件及 256 条执行事件；任务 capability 返回服务端 episode/event 上限，`collection_capture` 打包器按同一上限拒绝超限输入。大批数据需拆分为多个 transfer。
命令与人工交接步骤见[采集任务交接与联合验收](collection-task-acceptance-plan.md#首版交接步骤)。

## 线上反馈批次接收

`sp-admin feedback receive` 通过 `POST /v1/feedback/episodes/reserve` 确定完整 Episode 的原始包，
再使用上传、包/Manifest/发布与 `POST /v1/lineage/imports`。操作步骤见
[线上反馈设计 §5.3](online-episode-feedback-design.md#53-已实现的接收工具与状态)。

- 写操作要求绑定目标项目的专用程序用户会话。工具在写任何回执日志或发布任何包之前调用
  `GET /v1/auth/session`，校验 `current_project_id` 与 `--project` 一致，并检查返回的
  `projects[]` 中该项目存在且 `can_write` 不为 false（顶层 `can_write` 只在
  `POST /v1/auth/project` 返回，不能作为预检依据）。旧项目 Token 不是可验证项目范围的凭据；
  工具不会自动切换会话当前项目。
- `--state-dir` 必须位于反馈输入目录之外。它按项目持有 `flock`、原子写恢复日志并追加本地历史。
  完整 Episode 的首个固定原始包由服务端按项目保存，独立接收目录重传时核对版本和 Manifest 摘要。
  证据包及逐批回执继续使用接收目录中的恢复记录。
- 升级前已发布的原始包需要用原目录的固定引用接管。更换接收目录前，用
  [`sp-admin feedback migrate-pins`](online-episode-feedback-design.md#55-旧目录固定引用迁移) 盘点并接管；
  未完成的原始包操作仍从原目录重跑。未接管的历史包不在服务端预留索引内。
- 完整项发布一个 raw 包（恰好一个 HDF5，tags `online_feedback_episode_id`、
  `online_feedback_raw_sha256`）。摘要/日志/侧车/原清单/校验和与 `receipt.json` 发布到
  tagged `kind=online_feedback_receipt` 的不可变证据包；证据包不携带 HDF5，`receipt.json`
  是唯一 `raw` 角色、其余为 auxiliary，不构成数据集，也不自动触发转换。
- 同一 `transfer_id` 绑定清单字节摘要：不同字节登记为逐项 `conflict` 并发布只含冲突
  回执的证据包，返回 `batch_status=partial`（`rejected` 仅为保留词汇；根不可信直接退出 2）；
  不发布/覆盖任何 raw，原 transfer 的已发布 pin 保持不变。不同摆渡的同一稳定 episode 与相同 raw SHA-256 复用既有 raw 包（按包内路径核验，
  不按新摆渡路径重复上传）；不同 raw 字节登记 `conflict`，不覆盖。
- 证据不变时重放同一版本；实质变化追加新版本并保留历史。证据发布失败显式记录
  `publish_failed`，已发布 raw pin 保留。`--skip-lineage` 先发布证据，随后用同一固定
  证据版本重跑提交血缘。
- 血缘导入使用固定证据版本。`202`/`QUEUED` 只表示任务被接受，不是逐项接收成功；
  回执保留 `import_id`、状态和失败原因。`used_by_episode` 仅来自哈希核验侧车中实际
  `bound_runtime_session` 的声明；接收器不从日志或 `model_version` 推断模型加载，
  也不承诺服务加载已核验。血缘关闭时只发布 raw/证据包，启用后仍需按血缘设计启用功能
  并执行已有补登记流程。
- 工具不调用主动学习接口；成功摘要/验证报告登记到主动学习仍由独立人工流程完成。

Web 的「线上反馈」页从 `GET /v1/packages?tags.kind=online_feedback_receipt` 分页发现已发布回执，并读取各包当前命中的固定发布版本的 `receipt.json`；可查看批次状态、待补全和冲突计数及关联 raw 包。该视图依赖已发布证据包，不是 transfer 台账：发布失败、未发布冲突与本地恢复日志不会出现；服务端暂无按 `transfer_id` 的 receipt 详情 API。

`sp-admin feedback receipts` 只读本地 `--state-dir`。

| 退出码 | 含义 |
| ---: | --- |
| 0 | 整批 `complete`，且没有请求步骤失败 |
| 1 | `batch_status=partial`（含逐项冲突/缺失/发布失败）或仍需在线发布重试；仍打印完整逐项状态与已发布 pin，不代表回滚 |
| 2 | 参数、输入根、认证或会话项目范围校验失败 |

请求字段、状态码及 `adopt` 格式见[原始包预留接口](#post-v1feedbackepisodesreserve)。

## AI 辅助标注与质检

当前支持正式项目级 AI 标注和 AI 质检，默认关闭，分别授权。下文列出已注册接口；开发规格中的 cv=12 是历史草案，不是生产协议。

### GET /v1/ai/capability

返回当前会话项目的标注和质检能力、授权代际、模型绑定及窗口限制。能力启用不代表 Worker 在线，也不代表任意数据可以外发。

### GET /v1/admin/features/ai

查看管理员 AI 功能开关。项目生产授权和 Worker 状态须分别读取。

### POST /v1/admin/features/ai

修改 AI 功能开关。需要管理员身份、幂等键和对应命令版本；开关不能代替项目授权。

### GET /v1/admin/ai-workers

查询 AI Worker 登记。

### POST /v1/admin/ai-workers

登记绑定项目和专用用户的 AI Worker；登记不启动进程、不签发令牌。

### GET /v1/admin/ai-workers/{id}

读取单条 Worker 登记及当前修订。

### PUT /v1/admin/ai-workers/{id}

按修订更新 Worker 登记。改变授权时应核对项目策略及专用凭据。

### POST /v1/admin/ai-workers/{id}/credential

签发任务专用凭据。明文只在首次成功响应中返回，不写入源码、浏览器或日志；质检使用 `purpose: "qc"`。

### POST /v1/admin/ai-workers/{id}/credential/revoke

撤销指定 Worker 的专用凭据。撤销不会收回已外发的请求。

### GET /v1/admin/projects/{id}/annotation-labels

读取指定项目的标注标签，供管理员配置项目 AI 标注授权。

### GET /v1/admin/projects/{id}/ai-activation

查询当前项目的 AI 标注授权和修订。

### PUT /v1/admin/projects/{id}/ai-activation

使用管理员会话和幂等键保存项目标注授权；绑定模型配置摘要、Worker、相机、标签、预算和批准材料。

标注授权的标签白名单可以为空（2026-12-09）：此时模型只输出自由文本 `note`，不再引用项目标签；
`labels[]` 仍受 64 项上限与逐项 `label_id`/`kind` 校验约束。AI 标注结果项的 `label_id` 可省略，
省略时 `note` 必须非空；携带 `label_id` 的旧结果可以省略 `note`，导入时用该标签的名称补齐。
既无 `label_id` 又无非空 `note` 的候选被拒绝。窗口与输出预算按授权记录执行（标注上限 60 秒、输出 4096）。

### POST /v1/admin/projects/{id}/ai-activation/disable

按当前修订停用项目 AI 标注，不影响独立的质检授权。

### POST /v1/ai-tasks

由具有相应项目权限的标注员或审核员明确发起任务。创建会冻结输入版本、授权代际和预算，但不会直接调用模型。

### GET /v1/ai-tasks/{id}

读取项目内指定任务的状态。

### GET /v1/ai-tasks/{id}/result

读取项目内入库的任务结果。质检结果仅供审核参考。

### POST /v1/ai-tasks/{id}/claim

专用 Worker 领取指定任务并绑定租约。任务范围之外的文件和权限不随租约授予。

### POST /v1/ai-tasks/{id}/windows/{window}/begin-call

在发出模型请求前核验任务、授权、租约和固定请求摘要。请求结果不明时不自动重发模型调用。

### POST /v1/ai-tasks/{id}/windows/{window}/result

专用 Worker 提交该次调用结果；服务端检查租约、固定请求及结果结构。

### POST /v1/packages/{id}/annotation/episodes/{episode}/ai-import

把已验证的同项目候选导入当前标注草稿；需要标注权限、租约和草稿版本。导入不发布，仍须人工确认并提交。

### 历史原生 API 草案（预留 cv=12）

[AI实施规格v1.1](ai-annotation-qc-design.md)及其[Schema与示例](examples/ai-v1/README.md)
定义这一组原生入口的请求、授权、租约和事务。已交付的标注、规则 QC、Worker 能力匹配和证据
仍通过标注、转换与质检章节的接口验收。下表仅记录 `cv12` 原生接口草案。

**版本声明**：cv=12 仅是**未实现**的预留号，没有相应 op 登记或 apply 分支；不得据此放行 AI 写入
或宣称混跑安全。实际发布使用独立的生产命令版本和全体成员门控，见下文。

| 接口面 | 冻结入口及行为 |
|---|---|
| 能力/配置 | `GET /v1/ai/capability`、`/v1/ai-model-profiles`、`/v1/ai-prompt-templates`；管理员管理端点批准、Profile、Prompt、Worker及能力开关 |
| 配置检查 | 管理员发起Profile check；专用Worker合成输入检查，结果不代表真实数据准确率 |
| 任务 | `POST/GET /v1/ai-tasks`、详情及windows/results/history；claim/heartbeat、窗口begin-call/result、complete/fail/cancel/retry |
| 标注采纳 | `POST /v1/packages/{p}/annotation/episodes/{e}/ai-import`、候选reject、ai-adoptions查询；导入只合并草稿，统一submit才原子生成正式采纳事实 |
| QC补充证据 | `POST/GET /v1/quality/packages/{p}/episodes/{e}/ai-findings/{fid}/acknowledge`；既有review增量接受ai_ack_refs，但不改变现有质量/训练闸门 |

创建标注任务及采纳要求annotation.edit，AI QC要求quality.review；管理员管理配置，
AI Worker为项目绑定、受任务lease约束的程序会话。Cookie非安全方法核验CSRF，所有写入幂等。
两协议固定为Responses/Chat Completions，Profile显式选择输出模式；只传inline图像/文本，
批准公网端点可用，不能发送任意外部URL或模型工具请求。

[公共契约](data-loop-common-contract.md)与专项规格记录草案状态。已交付能力按相应接口和实际证据验收。

### POST /v1/admin/ai/openai-models

管理员会话，Cookie 认证时要求 CSRF。请求
  `{"base_url":"https://api.r4.codes/v1","api_key":"…"}`。只查询 OpenAI 官方或 R4 的 `/models`，不执行推理。
  返回 `{"models":[{"id":"deepseek-v4.1-flash"}]}`（最多 128 项），不推断容量。目录不证明模型支持平台任务所需的模态或输出协议。
  浏览器须通过 HTTPS 或使用本机回环访问平台；目录服务需要构建时检测到 libcurl 7.85 或更新版本。
  设置页的 API Key 输入只供本次目录请求使用；客户端以敏感请求模式发送并在发起请求后清空输入。
  服务端不保存、不返回密钥，也不代替 Worker 的本地密钥。
### GET /v1/admin/ai/openai-config

读取全局模型连接参数及当前修订；不返回供应商密钥。

### PUT /v1/admin/ai/openai-config

保存全局模型连接参数。可选字段为
  `reasoning_effort`（`default|none|low|medium|high`，`default` 表示不发送覆盖参数）、
  `context_window_tokens`、`max_output_window_tokens`。窗口值为 `null` 或 1–10000000 的整数，两者都有值时
  最大输出窗口不得超过上下文长度。PUT 沿用 `Idempotency-Key` 和 `expected_revision`，不接受 `api_key`。
  PUT 替换当前配置，省略思考等级表示 `default`，省略窗口表示未填写。模型容量不是项目单次调用额度；
  修改已绑定的模型配置需按现有流程更新项目授权。

### GET /v1/admin/projects/{id}/ai-qc-activation

读取项目的独立质检授权与当前修订。

### PUT /v1/admin/projects/{id}/ai-qc-activation

设置项目的独立质检授权。使用管理员会话、幂等键和修订检查；沿用模型配置与专用 Worker 绑定，`profile.kind` 为 `qc`。

### POST /v1/admin/projects/{id}/ai-qc-activation/disable

关停质检不会改变标注授权，也不会删除已经写入的结果。

### GET /v1/ai-tasks/next-qc

专用项目 Worker 发现在当前授权范围内可领取的质检任务。候选不是租约。

### 正式 AI 分段质检（cv=35）
- `POST /v1/admin/ai-workers/{id}/credential` 签发质检凭据时带 `purpose: "qc"`、
  `expected_registration_revision` 和 `expires_at_ms`；不带 `purpose` 的原请求仍是标注凭据签发。
  明文凭据只在首次成功时返回。
- `GET /v1/ai/capability` 用 `qc_enabled` 表示项目授权是否可执行；同时返回对应的
  `qc_activation_policy_digest`、`qc_activation_generation`、`qc_camera_key`、`qc_max_window_us`、
  `qc_max_items`。授权不表示 Worker 正在轮询，也不等于某集可运行。
- 审核员通过 `POST /v1/ai-tasks` 显式创建 `QC_ADVISORY`。以可用的项目信息固定模型配置、已发布
  源版本和窗口；请求额外绑定 `activation_policy_digest`、`activation_generation`、当前审核
  `lease_token` 及 `qc_target: {submission_id, round, annotation_digest, qc_ref_sha256}`。流转
  改变或租约不符时拒绝创建；使用与正式标注一致的模型配置和具名端点，但外发授权独立。
- 专用项目 Worker 以 Bearer 凭据调用 `GET /v1/ai-tasks/next-qc`。仅返回 `{task_id}`、
  `{next_cursor}` 或 `204`。选填 `X-AI-Queue-After`（32 位小写十六进制）继续分页，不接收查询串
  或项目覆盖。候选不是租约：Worker 必须通过已有 by-ID 领取、窄范围 Blob 读取及 `begin-call`
  获得一次性外发许可。保留原有的结果校验及 `GET /v1/ai-tasks/{id}/result`。
- 每次任务仅复核选定窗口内完整包含的段落；将该单路相机抽帧与这些段落的标签和时间送交模型，最多
  调用一次。不发送整段视频；切换流转后旧结果不得冒充当前结果。
  AI 证据只辅助人工审核，不改变规则质检状态、审核决定或训练准入。

#### 整集模式（cv=36）

独立质检授权将 `window.window_us` 提高到大于 5 秒、至多 20 秒时，进入整集模式；须发出新授权代际，
不会自动扩大已有项目的外发范围。能力接口返回 `qc_scope: "episode"`、`qc_max_window_us` 和任务协议容量
`qc_max_items`。创建任务仍使用同一接口和审核租约，仅接受从 0 到权威集时长的一个整集窗口，包含
所有已发布标注段。任何一段不在授权内时不创建部分任务，不自动切回分窗。单次确认最多发送一个模型请求，
不发送视频原文件：输入是指定相机的采样帧以及这些段落的标签、时间和已冻结的标注属性。
旧质检授权（cv=35）的 5 秒/3 段上限不变。独立标注授权（cv=33）的窗口上限为 60 秒、
单次输出预算为 4096 token；标注任务窗口只需满足 `0 ≤ start < end ≤ 集时长`、跨度不超过
已批准授权窗口，不要求等于整集。标注的整集能力不改变 QC 的 5 秒/20 秒分类与 opt-in 阈值。
宽标注记录要求整套节点已升级后再写入：不支持混合版本滚动，也不要在提交此类记录后仅回退
二进制；旧二进制可能在 apply 阶段拒绝已提交的 cv33 记录。

#### 三路同步整集模式（cv=37）

在独立 QC 授权材料里，使用 `camera_keys` 代替 `camera`，按发送顺序列出恰好三个不同的预览相机键。
例如 `["base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb"]`。更改外发范围必须重新签发授权代际；
单路授权不会自动扩大。能力接口返回 `qc_scope: "episode_sync"`、`qc_camera_keys`、已批准的
`qc_max_window_us`（至多 20 秒）和任务协议容量 `qc_max_items`。创建任务仍须审核员确认并绑定完整审核基线；
确认后创建请求必须显式发送 `qc_scope: "episode_sync"`，旧客户端的单窗确认不能触发三路外发。
任务创建请求不能自选相机。窗口必须是 `0..权威集时长`，包含固定已发布版本的全部标注（时刻 0 的点包括在内，
终点的点不属于集）。段落、相机、时序或请求预算不满足时不发送部分任务或请求。

支持该模式的专用 Worker 通过 `X-AI-Claim-Schema: 3` 发现任务。该模式的队列项包含
`claim_schema_version: 3`，领取时使用 `{"schema_version":3}`；旧 Worker 无法发现或领取此类任务。
该模式的 `begin-call` 同样带 `X-AI-Claim-Schema: 3`，证据清单使用 `schema_version: 2`，请求体上限 32 KiB。
描述符冻结索引及三路相机各自的 Blob 和摘要。Worker 在共同源时间轴上取真实采样帧（最多 20 组三路图），按时间排序，每个
采样时刻携带三个视角和各自的证据身份；同步指按同一个可信预览索引对齐，不是实测各相机的曝光时钟。
不发送原始视频。一个调用同时包含三个视角和全部冻结标注，结果
必须为每个事件返回一条结论。旧单路授权及旧版任务的请求与结果保持不变。上线时先升级服务节点与 QC
Worker，再签发新的项目授权；撤销授权可阻止未获许可的外发，不应降级已写入新版本日志的节点。

两种整集模式都按固定提交的标注工件读取全部事件，审核员确认的是本集实际段数，不是固定的 4 段或 12 段。
原短窗模式仍为最多 3 段。整集仍受共用任务协议容量（当前 200 个冻结标注）、图片证据覆盖、模型请求体和输出预算约束；
不截断、不拆成多个模型请求。按扩大后的段数开始创建任务前，应先升级所有能领取此类任务的 QC Worker，避免旧 Worker
领取后因旧客户端限制拒绝任务；既有任务保留原冻结清单。

## 数据血缘追溯（已实现，验收未闭环，cv=11）

[血缘实施规格v1.4 §9–17](data-lineage-design.md#9-首版闭环权责与公共规则)及其
[Schema与合成样例](examples/lineage-v1/README.md)定义下列入口；当前后端已实现并可按 cv=11 调用，
验收边界见[实施状态](lineage-implementation-status.md)。完整请求/响应使用Schema同名`$defs`，
全部路径、错误和分页规则以专项§11–13为准。

| 接口面 | 已实现入口及行为 |
|---|---|
| 能力/解析器 | `GET /v1/lineage/capability`、`GET /v1/lineage/parsers`；项目能力、水位、限制和固定解析器表 |
| 外部证据导入 | `POST/GET /v1/lineage/imports`、详情、`/{id}/items`及`/{id}/cancel`、`/{id}/retry`；已发布固定包版本、根索引和交接清单摘要，202异步逐项登记 |
| 来源/影响 | `POST /v1/lineage/trace`或`/impact`；保存固定报告，`GET /v1/lineage/queries/{id}`续页，`/{id}/export?format=json\|csv`导出，POST `/{id}/purge`清理 |
| 采集闭环 | `GET /v1/lineage/collection-trace?plan_id=…&revision=N`；项目会话 `data.read`；查询固定计划修订、任务修订、执行单和结项 |
| 证据/矛盾 | `GET /v1/lineage/evidence/{id}`、`GET /v1/lineage/conflicts[/{id}]`、`POST /v1/lineage/conflicts/{id}/resolve`；处理外部声明，保留决定历史 |
| 历史补登记 | `POST /v1/lineage/backfills`、`GET /v1/lineage/backfills/{id}`；恢复可读取的内部历史，显式报告不可恢复空档 |
| 管理员 | `POST /v1/admin/features/lineage`、`POST /v1/admin/lineage/rebuilds`、`GET /v1/admin/lineage/rebuilds/{id}`；默认关闭、cv=11 成员门控；重建公开任务固定 `kind=REBUILD`（CV46 投影代重建已应用） |

data.read可查询、导出及读取任务；data.manage可导入、取消/重试、补登记、处理矛盾和清理报告。
管理员配置不替代项目隔离。写入及trace/impact POST要求Idempotency-Key，Cookie非安全方法核验CSRF，
状态修改带expected_revision；同键异内容和并发过期返回409。
平台业务事实经原事务outbox自动登记，不开放客户端任意写边接口；外部材料移动介质交接、普通上传发布后显式导入。

只声明来源时，交付100条不等于实际使用100条；消费记录允许后补，未记录显示unknown。
报告分页固定query_id及registration_seq，当前文件可读性使用独立覆层；JSON/CSV保留缺口和截断。
权重可不回传，离线 check/pack 已由 `sp-admin lineage check/pack` 实现。采集闭环追溯读取任务的权威历史记录。

[实施决策附录§17](data-lineage-design.md#17-引擎实施决策附录2026-11-11)另固定
400 lineage_watermark_out_of_range及本项目requested/current_registration_seq；下载为带charset=utf-8的JSON/CSV、
无BOM，attachment文件名为lineage-{query_id}-{水位}.{json|csv}，private/no-store且nosniff。
edges只返回有效关联，pending/conflict用gaps表达；单条关系矛盾不自动使两个端点变成CONFLICT。

### 采集闭环追溯

请求必须指定 `plan_id` 和正整数 `revision`，可附 `limit`（1–50，默认 25）和 `cursor`。
以曾确认的计划修订为根，返回项目内固定任务修订、执行单及结项的节点和关系。结项保留当时的
执行单处置和 Episode 证据摘要。历史执行单没有显式任务引用时，仅在固定摘要能证明其绑定
原任务修订时建立关联，否则在 `gaps` 标识缺口。
计划取消后仍可读取已确认修订。按采集任务分页，使用返回的 `pagination.next_cursor` 继续查询，
并检查截断状态。每页读取自己的元数据快照。快照收录与训练运行读取需查各自的证据。

### 评审修复增量（2026-11-16）

- **流转问题投影（§7.4）**：schema=2 流转不再内联完整 `issues`，改为
  `issue_summary{count,must_handle_count,by_rule,id_digest}`、
  `must_handle_issues[]`（最多 200 条完整对象）、`must_handle_ids[]`（全量，≤5000）、
  `issues_truncated`、`issues_ref`（报告分块时）。完整问题仍从报告 Blob 分片读取。
- **ACCEPT**：`issue_resolutions` 必须逐条覆盖 `must_handle_ids`；新增
  `rule_resolutions:[{rule,status:verified|false_positive,reason}]` 覆盖
  `issue_summary.by_rule` 的全部规则；`accepted_limitation` 仍逐条校验且截断时只能用于已内联问题。
- **事件语义**：ACCEPT 要求 `semantic_status=confirmed`、起止/手臂不为 rejected；
  rejected 只能 RETURN_FOR_EDIT，unsure 只能 ESCALATE；审核记录新增 `config_digest`、
  `label_definitions_digest`。
- **recheck**：已有当前报告时传入该流转的 `qc_ref` 对象。没有当前报告时省略 `qc_ref`。
  请求可带 `config_id`+`config_digest` 更换配置；generation+1、任务参数与
  required_capabilities 重冻结，旧 limitations/training_evidence/review 归档为 `previous_*`，
  历史记录 old→new 配置。
- **问题分页**：`GET …/issues` 支持 `must_handle=1`、`rule=` 过滤，`total` 为过滤后计数；
  报告分块时仍按 parts 顺序拼接后分页。
- **问题字段**：schema=2 问题新增 `stream`（必填）、`camera`、`arm`、
  `measure{value,unit}`、`threshold{value,unit}`、`evidence_ids`、`attribution(raw|derived|unknown)`；
  服务端校验形状，非法整份报告无效。
- **可接受限制证据**：支持 `{path,sha256,size}`（QC 结果 Manifest 精确条目、4MiB 上限），
  保留旧 `{blob_id}` 兼容。

### 能力查询的 Worker 就绪语义

`GET /v1/quality/capability` 返回 `worker_readiness`。CV48 把原先固定的
`known=false` 升级为项目级 opt-in 登记/心跳计数；路由与命令已注册在本工作树。不能把
未知当成 0。

- 已知结果：`{"known": true, "compatible_workers": N}`，`N` 为 0..16 的整数，按已登记
  账户去重；只统计当前 Leader 任期、90s 内、凭据未到期、项目授权仍有效且能力与当前激活
  配置兼容的心跳。`known=true` 且 `N=0` 只表示“没有最近上报的已登记兼容账户”，不表示
  集群没有 Worker，也不改变领取/调度/激活判定。
- 未知结果：`{"known": false, "reason": "<稳定码>", "compatible_workers": null}`。原因码
  包括 `worker_readiness_disabled`（未 opt-in/已停用，不是已知 0）、`worker_readiness_paused`、
  `worker_readiness_config_invalid`、`worker_readiness_config_mismatch`、
  `worker_readiness_enrollment_invalid`、`worker_readiness_leader_unresolved`、
  `worker_readiness_clock_unresolved`、`worker_readiness_state_unresolved`、
  `worker_readiness_term_transition`、`worker_readiness_auth_unresolved`、
  `worker_readiness_capability_unresolved`。Follower、读屏障/快照失败、任期未定或换主期间
  不返回旧缓存 known。
- `worker_presence` 保持独立：仍只观测当前 Leader 最近 300 秒收到的领取轮询（含 204），
  `scope=leader_local`、`source=claim_poll`、`self_reported=true`、`authoritative=false`；
  `observed_workers` 按领取 ID 去重，省略 ID 时使用领取分配的临时 ID。它与
  `worker_readiness` 不能互相推导。

**CV48 状态**：登记/心跳的 op、路由与字段契约已注册在本工作树；CV48 三节点换主、真实
限流、Follower 与 native 统一 gate 验收仍 pending，本文不宣称最终运行通过。

### GET /v1/admin/projects/{id}/qc-worker-readiness

管理员会话读取项目级 QC Worker 就绪登记（CV48，已注册）。成功 200 返回
`{project_id, enabled, generation, account_ids}`；未登记返回 `enabled=false`、
`generation=0`、空数组。登记损坏或读取失败返回 503 `state_unresolved`，不返回旧缓存。
管理员身份/会话在引擎内复核；非管理员 403、无效会话 401。

### PUT /v1/admin/projects/{id}/qc-worker-readiness

管理员会话更新登记；Cookie 写请求仍过 CSRF，必带 `Idempotency-Key`。请求体必须精确为
`{expected_generation, enabled, account_ids}`；服务端固定新代次为
`expected_generation+1`，不接受客户端自报新代次。`enabled=false` 必须带空
`account_ids`；`enabled=true` 的空列表表示“已启用、当前 0 个在册账户”。账户最多
16 个唯一项，且必须已存在、未禁用、非管理员并在 apply 时仍有该项目 `data.convert`；
任一不合格整批拒绝。成功返回同一登记形状；过期代次 409 `conflict`，非 Leader
409 `not_leader`，字段/账户非法 400，存储/状态不可读 503 `state_unresolved`。相同目标
的幂等重放不二次前进代次。

### POST /v1/quality/worker-heartbeat

CV48 心跳入口：只接受恰好一个原始 `Authorization` 头且值为 `Bearer <program 会话>`。
parse/尺寸/字段白名单与原始头计数发生在**任何会话读取之前**：

- 原始头严格性：`headerCount("Authorization") == 1`；任何 `Cookie`、`X-Project-ID`、
  `X-User-ID` 头（即使为空）一律拒绝；非空查询串一律拒绝。项目与账户只取服务端会话绑定，
  不接受客户端覆盖。`Authorization` 含逗号/多值或非 `Bearer` 形状返回 401。
- 正文：整个请求体最多 16 KiB；JSON 必须精确为 `{"capabilities": {...}}`，
  能力对象序列化后也须 ≤16 KiB；多余字段、非对象、超限
  在认证前即 400。该入口使用**不续期 `last_seen` 的会话读取**，准入前不产生会话 touch
  或 Raft 追加。
- 顺序固定为：正文解析/尺寸/白名单 + 原始头计数 → 唯一 Bearer 无 touch 认证 → Leader
  判定 → 登记/账户/30s 节奏检查 → 本地准入/限流 → 提交。拒绝路径零追加；提议结果未知时
  保留记账到 30s 自然过期。
- 同一 Leader 任期、同一登记代次内，两次被接受心跳至少间隔 30s（含 30s）；不足返回
  429 `rate_limited`。准入限流初始为 burst 8、refill 4/s，并维护 ≤256 个最近账户的
  有界表；表满无法回收过期行时 429 失败关闭。跨任期/跨代次的单调时刻不可比，允许覆盖
  旧行，由读路径按任期/代次过滤。
- 成功或相同内容重放返回 **204**，无正文、不设置 JSON Content-Type。未启用/不在册/
  代次不符/内容冲突等 4xx，非 Leader 409 `not_leader`，存储/状态不可读 503
  `state_unresolved`；401/403 分别表示会话无效/账户无项目 `data.convert` 或未在册。
- 90s 是心跳计数上限，凭据绝对到期是更短的 wall-clock 上限；两者都按“恰好到期即失效”。
  心跳只覆盖“每账户最后一条已接受心跳”，不写 claim 路径，不改变 `worker_presence`。

CV48 路由/命令已注册，最终 native 三节点换主、真实限流与统一 gate 验收仍 pending；
不得据此宣称最终运行通过。

### 评审后 A/B/C 增量（2026-11-17）

本节按**契约要求**书写；每项后的“状态”是 2026-11-17 对当前工作树的只读核对结论，
`待验收` 表示实现尚未补齐或尚无测试证据，不能据此认为已通过。

- cv=10 流转命令带 `quality_interpretation_version`（新命令 2；缺失按 1 重放旧语义）。
  **状态**：字段与按版本分支已落地（`engine_workflow.cpp` 的 retry/ACCEPT/recheck 分支）。
- ACCEPT 的 `issue_resolutions` 可对非内联（>200）问题申请 `accepted_limitation`：Leader 从报告分片
  读取并冻结 `review_issue_facts`（`issue_id/rule/category/hard_reject/acceptable_limitation`），
  apply **只读冻结事实**、不回读报告、不要求该问题先出现在流转内联列表；冻结事实缺字段即
  `invalid_request`，命中硬拒绝/身份/配置类即拒绝。
  **状态**：冻结与只读事实已落地。三条路径共用 `workflow::issueIdFor`；合并报告上核验、分页与
  冻结都按内联投影取 `n`。该结论来自静态阅读，**未执行测试**，一致性由测试固定。核对时点见
  [实施状态](ai-annotation-qc-p1-p2-implementation-status.md#代码核对快照)。
- 报告可带 `issues_merged=true`：内联 `issues` 为**非空**合并区间，`issues_ref` 指向原始明细；
  `merged_count` 是该投影覆盖的审核项成员数（≥2），吸收量为 `Σ(merged_count − 1)`，恒等式为
  `Σ merged_count = ref.count`；`must_handle`/`hard_reject`/`training_impact`/
  `acceptable_limitation` 由分组键隔离并取最严。问题分页默认返回合并列表（与
  `must_handle_ids` 一致），明细不参与分页计数。
  **状态**：复算投影逐位比对 + 明细重建正文的二次完整核验已落地，投影不能隐藏 hard/must/
  training 事实；**未取得本轮测试证据**。
- `must_handle_count`（合并后的需处理审核项数 M，**不是**原始明细数 R）`> 5000`：无法继续
  合并、必须逐项人工处理时，流转进入 `NEEDS_CONFIRMATION`，任务错误码
  `quality_issues_exceed_review_limit`；retry/restore 返回 409 `quality_issue_set_not_retryable`
  且不暴露可重试动作。可合法合并到 ≤5000 的报告正常接收（例如 R=6000 经合并后 M=少量），
  原始明细 R 只受附件预算约束（单片 300 条或 1 MiB、单文件 ≤4 MiB、合计 ≤16 MiB）。
  新代次结果落盘必须清理旧 `error`/`error_code`/`quality_issue_set_not_retryable`。
  解释版本 2 的显式 recheck 在同一批次清除流转上的这三个字段，同时清除新任务克隆继承的
  `error_code`，新任务的 `error` 在克隆时已置为 null。旧任务保留原始失败结论。
  完成回报按 `clear_stale_failure` 在 `SUCCEEDED` 落盘时清理流转，普通 retry 依赖该成功回报清理。
- 完成回报核对 converter 版本三方一致：**本次 HTTP 完成回报 body 的 `converter_version`**
  （Leader 冻结进核验调用）、结果包 `converted_by` 标签的 `@` 后段、报告
  `execution.converter_version`。三处均非空且一致时，`qc_ref.converter_version` 记录标签版本。
  第三腿不是任务记录里的 `converter_version`——该值由上一次结算写入，用它顶替会让旧值
  替代真实回报。
  schema=2 缺任一项或三方不一致时拒收。schema=1 缺项时沿用历史接收规则，
  新生成的 `qc_ref` 省略 `converter_version`，表示无法完成三方核对。schema=1 三项均存在而
  不一致时仍拒收。已保存的历史 `qc_ref` 保持原样。
- 包级 `qc/index.json` 的 `issue_summaries[]` 可带逐集 `counts`。`counts.version=1` 时，
  `review_rows` 是审核行数，`must_handle_rows` 是其中需逐项处理的行数，`detail_rows` 是合并前的明细行数。
  旧 `count` 和 `must_handle_count` 保留原始明细口径，合并后可能大于审核行数。旧索引缺 `counts` 时，
  读取固定 QC 版本中的逐集报告 `qc/episodes/<六位补零集号>.json` 获取审核口径。
  `issues_ref` 继续定位明细分片。包级计数仅用于展示，审核准入、上限与分页使用服务端核验后的逐集口径。
  Worker 输出的包级 `issues` 为空数组，索引 schema 仍允许该字段。包级汇总和超限索引分片另行设计。
- **内部指标标记不进入业务响应**：`recheck_created`/`late_result` 等标记只作 apply envelope
  一次性信号，供 Leader 在提交成功后计一次指标（幂等重放不重复），不得出现在缓存的 HTTP
  业务响应里，也不得写进幂等记录。
  本地 `commit()` 与节点 RPC `onPropose()` 成功完成 Raft 提交后，在提交节点读取成功信封并计数。
  同键复检重放、Follower 转发返回以及副本 apply 均不重复计数。以各节点独立的 `/metrics`
  核对归属，修复前构建的这两个计数器不得用于发布门禁。

## 数据血缘已注册路由（2026-11-20 核对 `handlers.cpp`）

> 本节补记当前已在 `src/api/handlers.cpp` 注册的血缘路由。上一节概览保留历史设计说明
> （原“冻结契约，尚未实现”），当前实现状态以本节及[实施状态](lineage-implementation-status.md)为准。
> 权限逐条固定，**不按 `/v1/lineage/*` 前缀泛化**：同一前缀混有 `data.read`、`data.manage`
> 与 `admin` 三类。所有路由要求认证项目；跨项目或不可见对象 404，已可见但无操作权 403。
> Cookie 非安全方法仍核验 CSRF；所有写入及 `trace`/`impact` POST 带 Idempotency-Key，
> 同键异内容 409。读接口要求 `data.read`；导入/取消/重试/补登记/矛盾处理/清理报告要求
> `data.manage`；开关与索引重建要求平台管理员（`admin`），项目仍须明确指定。`trace`/`impact`
> 虽为 POST，只要求 `data.read`。

### 读取（`data.read`）

- `GET /v1/lineage/capability` — 项目能力、命令版本、水位、开关、限制与补登记状态。
- `GET /v1/lineage/parsers` — 固定解析器注册表（全表有界，不分页）。
- `GET /v1/lineage/collection-trace` — 按固定计划修订读取项目的采集闭环。
- `GET /v1/lineage/imports` — `state`、`limit`/`cursor`；导入任务列表。
- `GET /v1/lineage/imports/{id}` — 导入任务当前状态与逐项计数。
- `GET /v1/lineage/imports/{id}/items` — `status`、`limit`/`cursor`；逐项接收结果。
- `POST /v1/lineage/trace` — 固定根实体、遍历限制、首屏 `limit`、可选 `as_of_registration_seq`；200 首屏，`query_id`+`cursor` 续页。
- `POST /v1/lineage/impact` — 同 `trace` 请求形状，方向固定为正向；200 直接/间接影响与用途过滤结果。
- `GET /v1/lineage/queries/{id}/export` — `format=json|csv`；固定报告与当前可读性覆层，不自动补采。
- `GET /v1/lineage/queries/{id}` — `limit`/`cursor`；读取固定报告续页。
- `GET /v1/lineage/evidence/{id}` — 平台不透明 `evidence_id`；来源引用、校验/修订历史与可用性。
- `GET /v1/lineage/conflicts` — `state`、`limit`/`cursor`；矛盾组列表。
- `GET /v1/lineage/conflicts/{id}` — 矛盾组详情、双方依据与处理历史。
- `GET /v1/lineage/backfills/{id}` — 历史补登记任务状态。

### 管理（`data.manage`）

- `POST /v1/lineage/imports` — 固定源版本、索引与交接清单路径/摘要、`transfer_id`；202 异步导入任务。
- `POST /v1/lineage/imports/{id}/cancel` — 取消导入；不接受客户端任意 action/op。
- `POST /v1/lineage/imports/{id}/retry` — 基础设施失败后的重试；与 cancel 是两个实际路由。
- `POST /v1/lineage/queries/{id}/purge` — 带 `expected_revision` 与原因。清理时同批写墓碑并归还一份报告配额（cv=24），后续读取墓碑返回 410。
- `POST /v1/lineage/conflicts/{id}/resolve` — 人工选择声明或整体拒绝；保留追加处理历史。
- `POST /v1/lineage/backfills` — 发起历史补登记；202 维护任务。

### 管理员（`admin`）

- `POST /v1/admin/features/lineage` — 功能开关；默认关闭，启用受命令版本门控。可选
  `atomic_outbox: true` 是 cv45 的一次性单调激活（见下）。
- `POST /v1/admin/lineage/rebuilds` — 指定 `project_id` 发起索引重建；成功返回 **202**，
  正文是严格的 `maintenance_task`：`kind` 只能为 `REBUILD`，字段集合为
  `maintenance_id`、`project_id`、`kind`、`state`、`revision`、`scan_watermark`、
  `covered_watermark`、`processed`、`gap_count`、`created_at`、`completed_at`、
  `error_code`，不返回 projection/job/cursor 等内部字段。同一 `Idempotency-Key`
  重放原任务，不同键可发起后续重建。
- `GET /v1/admin/lineage/rebuilds/{id}` — 读取同一严格 `REBUILD` 任务（CV46 已应用）。
  缺行或 `BACKFILL` 等其它 kind 按 404 处理；读失败、非 JSON、字段缺失/类型非法或身份
  不符返回 503；不把内部投影字段透出。

**CV45 原子 outbox 激活与只读语义**：`atomic_outbox: true` 要求非空
`Idempotency-Key`，只在当前 Leader 提交，并要求全部已提交 voter 与 learner 当前明确支持
cv45；Follower、旧成员或不满足条件的请求返回 503 `cluster_version_too_old`，且不写
marker、不推进 revision。标记单调：请求省略 `atomic_outbox` 或显式传 `false` **永不**
清除已置位标记；`enabled=false` 只把血缘置为只读/停用，marker 仍为 `true`，停用期间发布
的事实不会在重新启用后回填。激活成功返回 200，正文含 `enabled`、`revision` 与
`atomic_outbox: true`。

**该精确路由整体 no-touch**：CV45 seam 对 `POST /v1/admin/features/lineage`（包括普通的
`enabled` 变更，不只是显式 `atomic_outbox: true`）不续期会话 `last_seen`；角色、CSRF、
凭据解析顺序与错误优先级保持不变。CV48 心跳的“先有界解析/白名单、再 no-touch Bearer
认证”是另一条路由的独立契约，不能据此扩大为所有管理路由都不 touch。

**CV46 读投影重建（已应用）**：公开重建后端为 `lineage_projection_v1`
（begin/page/finish/retire），公开 `kind=REBUILD`、202 与 12 字段形状不变；严格 selector
永久拒绝旧 cv11 分阶段重建与 cv24 `reclaim_generation`，并在同一快照读 selector、登记
水位与投影行。内部 `PROJECTION_REBUILD`/retire 记录使用独立命名空间。CV46 已在 CV47
pin 上完成两轮公开 rebuild、closed `valid_to_seq=6` 与稳定导出；新 Leader 后以绑定
Bearer 重跑通过，旧 Leader 回归后旧 report/export 仍可读
（`cv46-retest/three-node-bound-auth.log`）。最终 frozen gate 与 failover 复跑仍是
pending，不把该本地 pin 证据写成最终统一验收。

**CV47 报告 Blob Phase A/B（已应用）**：

- Phase A gate：`POST /v1/admin/lineage/report-blob-gate/enable`（管理员会话，
  必带 `Idempotency-Key`；当前 Leader；全部已提交 voter/learner 明确支持 cv47）。请求体
  为 `{}` 或有界 `{"expected":{"mode":"absent"|"exact","value":"..."}}`；`exact` 需要
  非空 `value`（≤512），`absent` 不接受 `value`。成功 200 返回
  `{gate:{schema,enabled,activated_at_ms,activation_id,fingerprint},activated_at_ms,replayed}`；
  已用其它身份激活返回 409 `lineage_report_blob_gate_conflict`，`exact` 期望不存在同样
  409；Follower/旧成员/ Leader 配置在途返回 503 `cluster_version_too_old`。门控缺失时
  trace/impact/purge 保持 cv11/24 旧路径；启用后 trace/impact 走 report Blob
  stage/chunk-commit/publish，purge 只做逻辑清理。
- Phase A publish 以**实际物理 durable quorum** 为准：只登记可用且证明 durable 的冻结目标，
  达到 `min(kMinDurableReplicas=2, target_count)` 即可发布；不足 quorum 时按“任一目标
  存储不足 → 507、否则冲突、否则不可用”拒绝。只有 `kDurableFresh` 携带 fresh 证明位；
  `kDurableExisting` 计入 quorum，但不产生 fresh/gc 资格。stage/publish 的
  scoped Idempotency-Key 绑定同一 query/report；同键重放不新开 query_id/blob_id/report_sha。
- Phase B gate：`POST /v1/admin/lineage/report-blob-retire-gate/enable`，同管理员/CSRF/
  `Idempotency-Key` 与同形 `expected` 请求体；**额外前置**是 Phase A gate 已启用且
  `chunk_gc_v2` 已启用（否则 409 `lineage_report_blob_gate_disabled` / `invalid_state`）。
  成功响应形状与 Phase A 同构；冲突码为 `lineage_report_blob_retire_gate_conflict`。
  Phase B 没有公开 retire 端点：维护扫描在 gate 打开后提交
  `lineage_report_blob_retire_scan`，按精确 `(blob, chunk generation, replica)` 退役。
- Phase B 删除要求**每个冻结目标**都有物理锁内的 affirmative fresh-creation 证明
  （创建前无既有文件/侧车 tag、按 stage reservation 精确创建、逐字节核验）；缺任一目标
  证明即保留对象与全部 hold，**不能按 Phase A 的 quorum 降级删除**。同一 applyBatch 交换
  `chunkgc`/`max_gc`/`chunkgc_pending` 并删报告 object/holds/refs，owner 先置 `RETIRING`；
  只有逐目标 `ChunkRetireOutcome` 确认且 pending 清空后才置 `RETIRED`。
- **Legacy adoption 只保护**：Phase A 维护扫描只在报告记录、`report_blob_id`、对象
  tenant/COMMITTED/摘要/大小全部精确一致时写 `adopted=true`、`gc_eligible=false`、
  `state=HELD`；不改记录、revision 或配额，且永不授权 GC。v1 内联、已清理、损坏、缺对象、
  异项目或多报告共享同一 blob 等歧义只记 gap、保留对象。

Phase A/B 已进入当前树，但 native 三节点 stage/publish/purge、Phase B 逐副本 retirement、
容量 quorum/507 与换主仍未做验证性运行；不得据此宣称运行通过。

### POST /v1/admin/lineage/report-blob-gate/enable

CV47 Phase A gate 激活；管理员会话 + `Idempotency-Key`，请求体 `{}` 或
`{"expected":{"mode":"absent"|"exact","value":"..."}}`；当前 Leader 且全部已提交
voter/learner 支持 cv47。成功 200 返回 `gate`/`activated_at_ms`/`replayed`；冲突
409 `lineage_report_blob_gate_conflict`，Follower/旧成员/配置在途 503
`cluster_version_too_old`。门控缺失时 trace/impact/purge 保持 cv11/24 旧路径。

### POST /v1/admin/lineage/report-blob-retire-gate/enable

CV47 Phase B retire gate 激活；同管理员/CSRF/`Idempotency-Key` 与同形 `expected` 请求体，
额外要求 Phase A gate 已启用且 `chunk_gc_v2` 已启用（否则 409
`lineage_report_blob_gate_disabled` / `invalid_state`）。成功/冲突/版本拒绝形状与 Phase A
同构，冲突码为 `lineage_report_blob_retire_gate_conflict`。Phase B 没有公开 retire 端点，
退役由维护扫描按精确逐副本 fresh 证明执行；缺证明保留对象/hold。


### 通用读取与分页

`GET` 列表默认 50，`limit` 范围 1..200；列表与详情分开，不把整批记录塞进任务详情。
`trace`/`impact` 报告固定 `query_id` 与 `registration_seq`，`GET` 续页不重查图；导出为
带 charset=utf-8 的 JSON/CSV、无 BOM，附件名为 `lineage-{query_id}-{水位}.{json|csv}`，
`private/no-store` 且 `nosniff`。错误使用 `{error:{code,message},details?}`，不按 message 分支。
