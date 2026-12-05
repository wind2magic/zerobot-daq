# Web UI 用户名密码登录实现设计

> **口径修订（2026-10-15）**：现行账号管理以[管理 API](api.md#管理接口)和单节点离线入队流程为准。历史整改保留原背景，其他已知差异仍须逐项处理；本次未重新运行测试。

**状态：设计稿（全面切换到用户账号会话；核心已实现，与代码的偏差见文末“已知差异”与“待决设计问题”）**
**适用分支：`dev/store`**
**关联文档：** [api.md](api.md)（HTTP 契约与错误表的权威来源）、[store-design.md](store-design.md) §7、
[distributed-operations.md](distributed-operations.md)、
2026-09-25-client-architecture-design.md §3/§8、
[coding-style.md](coding-style.md)

本文档内的“§N”若无特别说明均指本文档章节；引用其他文档时会写明文档名。

> **浏览器传输修订（2026-10-10）**：浏览器经授权的 File System Access API 访问文件，
> 上传下载直接携带登录 Cookie + CSRF，以 `X-Project-ID` 与 `X-User-ID` 固定任务归属。
> 不再签发独立传输会话。详见 浏览器传输设计。

## 1. 目标与决策

### 1.1 目标

将 Web UI 当前的“API 端点 + 项目 ID + 项目 Bearer Token”连接配置改为：

1. 用户在 UI 输入用户名和密码；
2. 服务端验证账号，创建 Web 会话；
3. 用户选择自己有权访问的项目；
4. 后续 UI API 请求自动携带会话 Cookie，不再让用户复制项目 Token；
5. SDK、Worker 通过用户名密码登录取得程序会话；项目级 Token 在切换窗口结束后全部失效。

用户名密码只用于建立 Web 会话。密码不能作为 API Token、项目字段向后
传递。

### 1.2 非目标

- 第一阶段不接入 SSO、OIDC、LDAP、短信验证码或 MFA。
- 不把项目 Token 迁移成用户密码。令牌记录进入只读迁移期，最终吊销；切换完成后不再
  接受或签发项目 Token。
- 不允许浏览器直接调用 RocksDB、ChunkStore；本地文件访问必须由系统选择器授权。
- Worker 用用户名密码换取程序会话，不保存浏览器 Cookie。
- 不在 URL、localStorage、日志、错误消息或审计正文中保存密码、会话值或项目 Token。
- 不实现“记住我”长期登录；目标是关闭浏览器后会话失效（现状 Cookie 带 `Max-Age`，
  与该目标矛盾，见“待决设计问题”D-1）。

### 1.3 采用方案

采用服务端状态会话：随机高熵会话 ID 只以 `HttpOnly`、`Secure`、`SameSite=Strict`
Cookie 返回，服务端只保存会话 ID 的 SHA-256 摘要。会话记录关联用户、当前项目、
创建时间、最后活动时间和绝对过期时间。

选择该方案的原因：

- 浏览器 JavaScript 无法读取会话 Cookie，降低 XSS 窃取风险；
- 服务端可以立即注销单个会话（全部会话撤销目前仅有离线命令，见 §7）；
- 项目权限在每次请求从当前会话和用户项目授权计算，不把项目权限编码进可伪造的前端状态；
- 与现有 API 层“统一鉴权后填充 `RequestContext`”的边界一致。

## 2. 现状与切换边界

切换前（旧版）的实现要点，仅作迁移背景：

- `web/src/App.tsx` 的连接设置包含 `endpoint`、`project`、`token`；Token 只在内存，
  项目和端点存 `sessionStorage`。
- `web/src/api/client.ts` 为业务请求设置 `Authorization: Bearer ...`，指定项目。
- 旧 Token 为 64 位小写十六进制 Bearer，MetaState 的 TokenRecord 只保存摘要，写权限由
  `can_write` 决定；旧路径仍由 `EngineGateway::authenticate` 提供（仅 shadow 模式可达）。
- `src/http/server.cpp` 在路由层先执行认证，再调用 `ApiService`/`EngineGateway`。

切换规则：

| 调用方 | 认证方式 | 项目来源 | 说明 |
| --- | --- | --- | --- |
| 新版 Web UI | 用户会话 Cookie（+CSRF） | 当前项目；传输请求用 `X-Project-ID` | 登录后选择；传输项目逐次校验，不改会话 |
| Python SDK | 程序会话（Bearer） | `select_project` 选定 | `StorageClient.login(str_username, str_password)`；`opt_token`/`SP_TOKEN` 仍被接受（见 §6.5、已知差异） |
| Linux Worker | 程序会话（Bearer） | `SP_PROJECT_ID` | 每个 Worker 独立账号，不共享密码或会话 |
| 运维 CLI（`sp_admin`） | 不使用登录会话 | 无 | 走离线 `bootstrap-*`，须停机（见 §7） |
| 旧版 UI/旧 Worker | 旧项目 Token | 项目 Token | 仅 `AUTH_LEGACY_TOKEN_MODE=shadow` 时可用 |

认证解析规则（`ApiService::authenticate`）：

1. 登录、登出、会话查询：浏览器用 Cookie，程序客户端用 `Authorization: Bearer <session_token>`；
2. 同一请求同时携带 Cookie 与 Bearer 时，**以 Cookie 为准**；仅当两者都能解析为有效会话
   且用户或当前项目不同才返回 401 `auth_ambiguous`（Bearer 无法解析为会话时被忽略，
   不报错）；
3. `/v1/*` 在 `reject` 模式只接受用户会话；`shadow` 模式下无法解析为会话的 Bearer 会回退
   按旧项目 Token 认证；
4. “Bearer”只表示传输格式，值应是用户会话值，不是 `tokens.digest` 对应的旧项目 Token。

旧 Token 兼容模式的行为见 §9。

## 3. 认证与会话模型

### 3.1 用户记录与存储布局

用户、授权与会话记录存放于引擎 RocksDB 的 meta 列族（各段经 `encodeSegment` 编码，
键构造见 `src/engine/keycodec.cpp`，字段编解码见 `src/engine/webrecord.cpp`、结构见
`include/engine/types.h`），无关系型数据库表。运行期的创建/更新通过 Raft 命令的 apply
完成；离线 `bootstrap-*` 改状态命令停机入队，启动后也经 Raft 应用（§7）。

| 键 | 值（JSON 字段） | 说明 |
| --- | --- | --- |
| `user/id/<user_id>` | `user_id`、`username`（展示值）、`username_normalized`、`password_hash`（Argon2id PHC）、`display_name`、`disabled`、`failed_attempts`、`locked_until_ms`、`created_at_ms` | 用户记录 |
| `user/name/<规范化用户名>` | 同上，**整份用户记录再存一份** | 按名查找与唯一性判定；任何更新必须在同一批次写两个键 |
| `user/project/<user_id>/<project_id>` | `user_id`、`project_id`、`can_write` | 项目授权；撤销即删除该键 |
| `web-session/<会话摘要>` | `user_id`、`project_id`（空表示未选）、`session_kind`（`browser`/`program`）、`scope`、`csrf_digest`、`created_at_ms`、`last_seen_at_ms`、`absolute_expires_ms`、`revoked` | 会话；键为会话值的 SHA-256 摘要（64 hex），明文不落盘 |
| `login-attempt/<维度>/<主体>` | `dimension`（`ip`/`username`）、`subject`、`window_start_ms`、`count` | 登录限流窗口计数，仅 60 秒窗口 |

用户记录现已包含 `admin` 布尔字段；历史记录缺失时按 `false` 处理（见
[记录编解码](../src/engine/webrecord.cpp)）。此角色由管理入口维护，不由客户端自报。

语义说明：

- `session_kind` 仅接受浏览器与程序会话；`scope` 固定为 `metadata,transfer`，不参与授权。
- 用户创建的唯一性在状态机 apply 内判定。在线管理员接口和离线引导队列均使用管理命令层，
  入队成功不表示用户名冲突等业务校验已通过，现行入口见[管理接口](api.md#管理接口)。
- 会话读取每次重新计算当前项目：当前项目对应的授权键不存在时，会话仍有效，但当前
  项目被清空，未指定项目的业务接口返回 403 `project_required`。授权撤销只删除授权键，并不撤销已存在的
  会话（见 §7）。
- 禁用用户后，该用户的所有会话在读取时按“无效”处理（401 `unauthorized`）。
- Cookie、会话明文与密码明文永远不能写入 Raft 日志、审计日志或 RocksDB；Raft 命令只
  携带会话摘要、CSRF 摘要与密码哈希。
- `web-session/` 记录由 Leader 的 `sweepWebSessions` 回收：已撤销会话立即回收，已过期会话在宽限期后回收。

### 3.2 用户名规范

- 输入去除首尾 ASCII 空白；用户名按 Unicode NFC 后使用 Unicode case-fold 生成
  `username_normalized`（`normalizeUsername`，服务端与 `sp_admin` 一致，ICU 为必需依赖）；
  展示值保留去除首尾空白后的原样。
- 长度：4–64 个 Unicode 标量值；允许字母、数字、`.`、`_`、`-`、`@`，拒绝控制字符、
  空格和路径分隔符。该校验由 C++（`common/textutil.h` 的 `validateCreateUsername`）统一执行，
  `storage-server bootstrap-user` 与 `sp_admin user create` 两条入口一致（原先只有后者校验）。
- `username_normalized` 唯一；创建冲突时离线引导报错“用户名已存在”，不泄漏已有账号的
  其他字段。HTTP 错误码 `username_exists`（409）当前只在引擎 apply 路径中存在，无运行期入口
  可触发。
- 登录请求中用户名字段上限为 256 字节（字节数，不是标量值数），超出返回 400。

### 3.3 密码规范与存储

- 不限制长度；允许空格和任意可打印 Unicode，但拒绝空口令与控制字符。该规范同样由
  C++（`common/textutil.h` 的 `validateCreatePassword`）统一执行；`bootstrap-user` 在 TTY 下
  隐藏输入（`termios` 关回显后读一行），非 TTY（管道/CI secret）仍从 stdin 读一行。
- 使用 Argon2id（参数：内存 64 MiB、迭代 3、并行度 1，输出 32 字节，随机盐）；参数写在
  PHC 字符串中。若部署环境没有 Argon2 库，不能降级为 MD5、SHA-1、SHA-256、bcrypt 低成本
  配置或明文；服务照常启动，但账号登录每次返回 503 `service_unavailable`（见 §8.4）。
- 服务端只保存 `password_hash`；密码不写日志、不出现在错误文本、响应或命令行；这是可验证
  要求，不承诺清零内存缓冲。
- 登录成功且哈希参数低于当前策略时重新哈希写回：`update_web_password_hash` 命令按旧哈希做
  CAS 更新，成功计入 `sp_auth_password_rehashed_total`，失败只告警
  （`auth.password_rehash_failed`）且不影响本次登录；调高 Argon2 参数后旧哈希会随后续登录
  自动升级。
- Argon2 缺失时账号登录整体不可用：进程内告警一次，并累计
  `sp_auth_argon2_unavailable_total`（避免只表现为“登录每次都 503”而不被察觉）。
- 假用户（用户名不存在）的校验使用写死的哈希 `m=65536,t=3,p=1`，调整 Argon2 参数时必须
  同步修改，否则存在/不存在用户的耗时会出现差异。

### 3.4 会话参数

配置项（环境变量，默认值与范围以 `src/common/config.cpp` 为准）：

| 配置 | 默认 | 范围/约束 |
| --- | ---: | --- |
| `WEB_SESSION_IDLE_SECONDS` | `1800` | 300–86400；超过无请求自动失效，适用于浏览器/程序会话 |
| `WEB_SESSION_ABSOLUTE_SECONDS` | `28800` | 3600–86400；浏览器会话创建后硬过期 |
| `WEB_PROGRAM_SESSION_SECONDS` | `3600` | 900–28800；程序会话绝对过期 |
| `WEB_SESSION_GC_GRACE_SECONDS` | `3600` | 0–86400；会话过期后再保留多久才回收（`0` = 下次扫描即回收）；**已撤销（登出）的会话立即回收**，回收条数计入 `sp_web_sessions_swept_total` |
| `WEB_LOGIN_MAX_FAILURES` | `5` | 1–20 |
| `WEB_LOGIN_LOCK_SECONDS` | `900` | 60–86400 |
| `WEB_LOGIN_RATE_LIMIT` | `10/min` | 格式必须为 `<count>/min`；count 范围 1–1000；按 IP 与规范化用户名两个维度分别限流（固定 60 秒窗口） |
| `WEB_LOGIN_RATE_LIMIT_COUNT` | 取自 `WEB_LOGIN_RATE_LIMIT` 的 count | 隐藏变量，1–1000，设置后覆盖上一项的 count；仅供测试/应急，不建议同时设置 |
| `WEB_LOGIN_CONCURRENCY` | `8` | 1–256；登录并发上限（每次登录约占 64 MiB），超限 429 `concurrency_limit` + `Retry-After: 1` |
| `WEB_AUTH_COOKIE_NAME` | `sp_web_session` | 1–32 字符且允许 `-`；可显式配置 `__Host-<后缀>`（须 `Secure`、`Path=/`、无 `Domain`），见 D-4 |
| `TRUSTED_PROXIES` | 空 | 可信反代 IP/CIDR 列表；见 §8.3 |
| `AUTH_LEGACY_TOKEN_MODE` | `reject` | `shadow` 仅限切换窗口；`reject` 为最终值，且是**升级后的默认值**（见 §9） |
| `AUTH_LEGACY_SUNSET` | `Wed, 30 Jun 2027 23:59:59 GMT` | shadow 窗口回给旧客户端的 `Sunset` 头（IMF-fixdate，须为未来时间） |

会话 Cookie 固定属性（现状）：

```text
Set-Cookie: sp_web_session=<128 hex chars>; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=28800
```

`Max-Age` 取 `WEB_SESSION_ABSOLUTE_SECONDS`。该属性使 Cookie 成为持久 Cookie，与 §1.2 的
目标矛盾，处置见“待决设计问题”D-1。`SameSite=Strict` 要求 UI 与 API 同站（same-site）：
跨站部署时浏览器不会随请求发送 Cookie；同站不同源（不同端口/子域）可以，但需配置 CORS（§8.2）。

Cookie 值由 CSPRNG 生成 64 字节随机数并编码为 128 个小写十六进制字符（固定 64 字节）；
服务端只保存其 SHA-256 摘要。`Secure` 总是设置，不能为“方便测试”去掉；非回环监听必须
配置 TLS（`TLS_CERT`/`TLS_KEY`，见 AGENTS.md），服务端不单独检测明文 HTTP 下的登录请求。

会话刷新规则：每个认证请求都会提交一条 `touch_web_session` Raft 命令；命令 apply 内
只有距上次记录的 `last_seen_at` ≥60 秒才真正写 RocksDB。因此空闲判定粒度约 60 秒，且
每个认证请求都产生一次 Raft 提交（读路径的写放大由此而来）。空闲和绝对过期任一命中即
401 `session_expired`；浏览器（Cookie）会话同时收到 `Set-Cookie: ...; Max-Age=0`。

升级前写入的存量浏览器会话 `absolute_expires_ms=0`（旧代码的"无绝对期限"）：读取时按
`created_at_ms + WEB_SESSION_ABSOLUTE_SECONDS` 补界，闲置仍按 `last_seen_at_ms +
WEB_SESSION_IDLE_SECONDS`。缺 `created_at_ms` 等无法补界的记录 fail closed（按已过期
处理），因此这类旧会话可能需要重新登录；Cookie 的 `Max-Age` 只是浏览器侧提示，不能
替代服务端期限。

其他生命周期事实：

- 登录时若请求携带旧浏览器会话 Cookie，服务端在新会话提交成功后尽力撤销旧会话；旧 Cookie 已失效时不影响新登录。
- 登录响应固定 `current_project_id: null`；程序会话的 `csrf_token` 无用途。

## 4. HTTP API 契约

所有新端点前缀 `/v1/auth`。浏览器端点不要求 Bearer，程序端点返回用户会话值。
JSON 使用 UTF-8，错误使用 `docs/api.md` 的统一结构，响应继续附带 `X-Request-ID`。

### 4.1 POST `/v1/auth/login`

请求（`client` 必填）：

```json
{"username":"alice","password":"<password>","client":"browser"}
```

约束：字段只能是 `username`、`password`、`client`；缺失、类型错误、字段超长（用户名 256
字节、密码 1024 字节、`client` 16 字节）、未知字段或 `client` 取值非法返回 400
`invalid_request`。正文超过 16 KiB 返回 413 `request_too_large`（注意：该判定在整个正文
读入后才进行，读取前的限额是 `MAX_JSON_BYTES`，见 §8.3）。服务端**不强制**
`Content-Type: application/json`，客户端仍应发送。

成功（200）：

```json
{
  "user": {"id":"<32hex>","username":"alice","display_name":"Alice"},
  "projects": [
    {"project_id":"<32hex>","name":"capture","can_write":true}
  ],
  "current_project_id": null,
  "csrf_token": "<64 hex chars>",
  "expires_at": "2026-09-28T12:00:00Z"
}
```

`client` 只能是 `browser` 或 `program`。`browser` 同时设置会话 Cookie，响应正文不含
会话值；`program` 不设置 Cookie，响应增加 `session_token`，客户端只在内存或受控密钥
存储中保存它，其 `csrf_token` 无用途。`current_project_id` 登录时恒为 `null`，必须随后
调用 `POST /v1/auth/project` 选择项目。程序会话默认 1 小时绝对过期；程序会话**可以**调用
`POST /v1/auth/project`（见 §4.3）。

用户不存在、密码错误、用户禁用、账号锁定均返回同一个 401 `invalid_credentials`，消息
不区分原因，**也不附 `Retry-After`**：锁定与不存在的用户不能通过响应区分，也不泄漏剩余
失败次数或锁定时间。登录成功仅写一条 info 日志（见 §8.5）。

### 4.2 GET `/v1/auth/session`

要求有效浏览器会话 Cookie，或 `Authorization: Bearer <program_session>`；不要求 CSRF（只读）。
成功返回与登录相同的用户、项目和当前项目，并**每次调用
都轮换 CSRF Token**（旧 Token 立即失效，影响见“已知差异”）。无效/缺失会话返回 401
`unauthorized`，空闲或绝对过期返回 401 `session_expired`。

### 4.3 POST `/v1/auth/project`

切换当前项目：

```json
{"project_id":"<32hex>"}
```

- 浏览器会话：Cookie + `X-CSRF-Token`。
- 程序会话：`Authorization: Bearer <session_token>`，**不需要 CSRF**。程序客户端登录后
  `current_project_id` 为 null，通过本接口绑定项目。

服务端检查用户对该项目的授权键（`user/project/<user>/<project>`），通过后以一条
`select_web_project` Raft 命令更新会话 `project_id`。无授权或项目不存在统一返回 404
`not_found`，不泄漏项目存在性。成功返回 200：

```json
{"current_project_id":"<32hex>","can_write":true,"projects":[{"project_id":"<32hex>","name":"demo","can_write":true}],"csrf_token":"<新 CSRF>"}
```

切换会轮换 CSRF Token。该接口不改变用户授权。

### 4.4 POST `/v1/auth/logout`

要求会话 Cookie 与 CSRF Token，或程序会话值（程序会话不需要 CSRF）。撤销当前会话
（`revoke_web_session` 命令，仅置撤销标记）并返回 204；浏览器会话同时返回同名 Cookie 的
`Max-Age=0`。

**重复登出不是幂等 204**：会话已撤销后再次携带同一凭据，在认证阶段即被判定为无效会话，
返回 401 `unauthorized`（空闲/绝对过期的会话返回 401 `session_expired`）；只有引擎层的
撤销命令本身幂等。客户端应把“登出后再次登出得到 401”视为正常。登出只撤销当前会话；
撤销用户全部会话可通过在线管理员接口，或应急离线命令 `bootstrap-revoke-user-sessions`
（`sp_admin user revoke-sessions`）入队后应用，见 §7 与[管理接口](api.md#管理接口)。

### 4.5 浏览器传输项目绑定

传输直接复用登录 Cookie + CSRF，无额外会话签发端点。数据请求携带
`X-Project-ID` 指定本次项目、`X-User-ID` 绑定任务用户。引擎逐次验证项目授权，
不修改会话当前项目；无授权返回 404，只读项目写入与用户不一致返回 403。
程序会话继续使用选定项目。401 终止任务，CSRF 失效刷新会话供用户重试，不自动重放。

### 4.6 POST `/v1/auth/password`

第一阶段不在 UI 暴露改密入口，**当前没有该路由，也没有任何改密/重置命令**。若后续实现，
必须要求当前会话 + 当前密码 + CSRF，并撤销该用户所有其他 Web 会话；不接受 URL 参数中的
密码。

### 4.7 业务 API 的会话映射

`RequestContext`（`include/http/context.h`）相关字段：

```cpp
std::string m_strClientIp;        // 解析后的客户端来源（受 TRUSTED_PROXIES 影响）
std::string m_strSessionKind;     // browser / program
bool m_bWebSession = false;       // 认证为账号会话
bool m_bCookieSession = false;    // 经 Cookie 认证（需要 CSRF）
bool m_bCsrfVerified = false;
WebSessionInfo m_infoSession;     // 用户、摘要、指纹、CSRF 摘要、当前项目、过期时间等
```

认证成功后用会话当前项目与 `can_write` 填充既有 `m_strProjectId` 与 `m_bCanWrite`，业务
处理器无需读取用户表或会话表。没有当前项目且未指定请求项目的会话访问 `/v1/*` 业务接口返回 403
`project_required`；不自动选择第一个项目，避免误写。路由要求写权限而当前项目只读时返回
403 `forbidden`。

CSRF：Cookie 会话的非 GET/HEAD 请求（含 `/v1/auth/*` 的 POST）必须带 `X-CSRF-Token`，其
SHA-256 摘要与会话保存的摘要常量时间比较，**校验发生在 API 层**（`ApiService::verifyCsrf`），
不在引擎层。程序会话不要求 CSRF；程序会话与 Cookie 会话一样可访问所有 `/v1/*`
业务接口（含标注 claim/submit、转换任务），Worker 账号也是如此——不存在 `scope=worker` 之类的
服务端限制。

审计字段使用用户 ID 和会话指纹（会话摘要前 8 个十六进制字符），不记录 Cookie、CSRF、密码
或 Authorization 完整值；指标标签不能使用用户名。现状审计覆盖范围及应有的审计事件见 §8.5。

#### 与租约的交互

与标注工作台（标注租约，`ANNOTATION_LEASE_SECONDS` 默认 90 秒，范围 30–3600）的关系：

- 每次请求都重新解析会话：登出后同一凭据返回 401；授权被撤销后会话仍有效但当前项目被清空，
  业务接口返回 403 `project_required`。
- 登出、用户禁用、授权撤销**不会释放该用户已持有的标注租约**；租约只能自然过期（默认 90
  秒）后他人才能接管。依赖“登出即释放”的流程需要在客户端先显式释放租约再登出。
- Worker 的程序会话与浏览器相同，可以访问全部 `/v1/*`，因此也能调用标注 claim/submit；
  限制 Worker 权限只能靠项目授权（只读/最小项目），而不是会话类型。
- 同一用户多个浏览器标签页共享一个会话，CSRF Token 每次 `GET /session` 与切项目都会轮换，
  多标签页写请求可能 403 `csrf_failed`，与多标签标注冲突（见“已知差异”）。

## 5. 后端实现拆分

### 5.1 职责划分

引擎侧实现（唯一后端）：

- 用户名规范化、Argon2id 校验、登录失败计数、浏览器/程序会话创建与撤销、
  项目列表与切换都在引擎（`DistributedEngine::web*` + `engine/webrecord.*`）内完成。
- `src/api/auth_handlers.cpp`：解析请求、设置 JSON/`Set-Cookie` 响应。
- `src/api/service.*`：路由认证阶段识别 Cookie/Bearer、校验 CSRF 与请求用户绑定，经
  `WebAuthBackend`（由 `EngineGateway` 实现）解析会话并写入 `RequestContext`。
- 配置样例：`deploy/storage-server.env.example`；运维文档：`docs/distributed-operations.md`
  （账号初始化 `bootstrap-user`、密码文件权限、会话撤销与切换窗口）。

不得在 `src/api/gateway.cpp`、页面处理器或 SDK 中直接访问引擎存储细节（RocksDB 键、本地
路径）。所有项目访问必须继续经引擎按 `project_id` 过滤。

### 5.2 distributed 后端

`include/engine/storage_engine.h` 的实际接口：

```cpp
virtual EngineResult webLogin(const std::string &strUsername, const std::string &strPassword,
                              const std::string &strClient,
                              const std::string &strClientIp) = 0;
// 以下 strSessionDigest 均为会话值的 SHA-256 摘要；网关先做摘要，明文不进入引擎。
virtual EngineResult webSession(const std::string &strSessionDigest,
                                const std::string &strProjectId = "") = 0;
virtual EngineResult webSelectProject(const std::string &strSessionDigest,
                                      const std::string &strProjectId) = 0;
virtual EngineResult webRenewCsrf(const std::string &strSessionDigest,
                                  const std::string &strCsrfDigest) = 0;
virtual EngineResult webLogout(const std::string &strSessionDigest) = 0;
```

CSRF 在 API 层校验，引擎不接收 CSRF 令牌（`webRenewCsrf` 仅替换摘要）。

Raft 命令常量（`include/engine/command.h`）：`create_web_user`（当前无运行期调用方）、
`set_web_user_project`（同上）、`create_web_session`、`touch_web_session`、
`select_web_project`、`renew_web_csrf`、`revoke_web_session`、`record_login_attempt`、
`clear_login_attempt`、`record_web_login_failure`、`clear_web_login_failures`、
`clear_login_state`、`delete_login_attempt`。其中 `clear_login_state` 是登录成功后清理
失败计数的唯一入口：在一条命令的一个 WriteBatch 内原子删除用户名维度的限流窗口记录、
清零用户记录里的连续失败计数与锁定截止时间。调用方必须**先清理、后建会话**并检查提交
结果：清理未成功提交即返回 503（fail-closed），登录成功与"限流窗口/失败计数已清零"不可
分离，不存在"会话已建立而旧状态残留"的中间态；失败记 `sp_auth_login_state_clear_failed_total`
与日志 `auth.login_state_clear_failed`，不得静默吞掉。
`clear_login_attempt` / `clear_web_login_failures` 保留用于重放升级前写入的日志。
密码哈希校验在服务节点（接收请求的节点）完成，Raft 只复制哈希
（仅离线引导写入）和会话元数据；密码明文不得进入 `Command` JSON。时间戳由发起节点写入命令，
apply 不读本机时钟；失败计数与限流计数在 apply 内自增。

Leader 不可用或元数据未追平时，登录、项目切换、登出及 CSRF 轮换返回 503
`service_unavailable`，不能在单节点本地写入造成会话分叉。读取会话先过 `ensureFreshRead()`
屏障。

### 5.3 路由顺序

在 `ApiService::buildRouter()` 中先注册字面量认证路由，再注册 `/v1/*`：

| 路由 | 认证 | Body 模式 | 说明 |
| --- | --- | --- | --- |
| `POST /v1/auth/login` | 无（处理器自行认证） | kBuffered | 读取前限额 `MAX_JSON_BYTES`；16 KiB 在读完后判定 |
| `GET /v1/auth/session` | Cookie 或程序会话 | kNone | 只读，不要求 CSRF |
| `POST /v1/auth/project` | 浏览器 Cookie+CSRF，或程序会话 Bearer（无 CSRF） | kBuffered | 4 KiB 上限（处理器内判定） |
| `POST /v1/auth/logout` | 浏览器 Cookie+CSRF，或程序会话 Bearer | kBuffered | 已失效会话 401 |

认证端点不应被 `/v1/*` 的业务认证分支捕获。业务认证接受浏览器 Cookie 或用户会话 Bearer；
旧项目 Token 仅在 `shadow` 模式接受。健康检查和 metrics 规则保持不变。

## 6. Web UI 改造

### 6.1 状态模型

替换 `web/src/state/settings.ts` 中的 Token 状态为：

```ts
export interface WebUser {
  id: string;
  username: string;
  display_name: string;
}

export interface WebProject {
  project_id: string;
  name: string;
  can_write: boolean;
}

export interface AuthSession {
  user: WebUser;
  projects: WebProject[];
  current_project_id: string | null;
  csrf_token: string;
  expires_at: string;
}
```

只在 React 内存保存 `AuthSession` 与 CSRF Token。端点仍可存 `sessionStorage`；项目 ID
只作为最后一次选择的非敏感 UI 偏好，服务端每次仍校验授权。浏览器刷新后先调用
`GET /v1/auth/session`，Cookie 有效则恢复；无效则回到登录页。

### 6.2 文件职责

- `web/src/auth/client.ts`：`login`、`loadSession`、`selectProject`、`logout`；所有请求
  使用 `credentials: "include"`，统一解析 `SpApiError`。
- `web/src/auth/types.ts`：上述 DTO 和错误码联合类型。
- `web/src/auth/AuthProvider.tsx`：启动恢复、登录/登出、当前项目切换、401 事件广播。
- `web/src/pages/Login.tsx`：用户名、密码、提交状态、统一错误提示；密码输入使用
  `type="password"`，禁止回显服务端详情。
- `web/src/components/ProjectPicker.tsx`：只展示登录响应中的项目，切换调用认证 API；
  没有项目时展示“请联系管理员授权”，不允许手工输入项目 ID。
- `web/src/api/client.ts`：移除项目 `token` 配置；对业务请求默认 `credentials: "include"`，
  Cookie 会话写请求自动附带 `X-CSRF-Token`。程序客户端另用 `Session` 会话适配器，不再
  暴露 `token` 字段。
- `web/src/App.tsx`：未认证只渲染登录页；认证后才渲染现有导航和页面。连接设置中删除
  项目 ID、Token 输入框，保留端点。

### 6.3 前端请求规则

```ts
fetch(endpoint + path, {
  credentials: "include",
  headers: {
    Accept: "application/json",
    ...(mutating && { "X-CSRF-Token": auth.csrf_token }),
  },
});
```

响应 401 时：

1. 清空内存会话和当前项目；
2. 停止页面轮询；
3. 跳转登录页并显示“会话已过期，请重新登录”；
4. 不自动重放原写请求，避免重复创建包、版本或转换任务。

响应 403 `project_required` 时打开项目选择器；其他 403 只显示服务端的非敏感消息。
`csrf_failed` 时刷新会话获取新 CSRF，供用户重试，不自动重放原写请求。

### 6.4 浏览器传输边界

浏览器直接通过公开 API 上传下载，文件访问由系统选择器授权。
统一使用 Cookie + CSRF，传输固定用户与项目；后端验证凭据、授权、容量与完整性。
关闭网页会中止任务，恢复需重新授权文件。实现见 `web/src/transfers/`。

### 6.5 SDK、Worker 与 CLI 接口

Python SDK（`python/sp_client`，`StorageClient`）的登录接口：

```python
client = StorageClient(str_endpoint)
client.login(str_username, str_password)          # client="program"，保存会话令牌于内存
client.select_project(str_project_id)             # POST /v1/auth/project（Bearer，无 CSRF）
client.logout()
```

`StorageClient` 在内存保存程序会话，并以 `Authorization: Bearer <session_token>` 发送。
登录失败、会话过期和项目无权访问映射为 `SpAuthError` 子类 `SpSessionExpiredError`
（`session_expired`）与 `SpProjectForbiddenError`（`project_required`）；另有
`SpLegacyTokenDisabledError`（`legacy_token_disabled`）。注意：选择项目无权返回 404，映射为
`SpNotFoundError`，不是 `SpProjectForbiddenError`。SDK 把 429/502/503/504 视为可重试，其中
503 包括“Argon2 缺失导致登录每次 503”的情形（会被无意义重试，见 §8.4）。

**未实现/与原设计不同**：`StorageClient` 仍接受 `opt_token` 参数与 `SP_TOKEN`/`SP_API_TOKEN`
环境变量（旧项目 Token 兼容路径，`login()` 成功后也复用同一字段保存会话令牌）——按设计在
**旧 Token 窗口结束后**删除。Worker 的 `--token` 命令行参数已删除：旧项目令牌只经
`SP_TOKEN`/`SP_API_TOKEN` 环境变量注入，推荐改用账号登录（`SP_USERNAME` + `SP_PASSWORD_FILE`）。

Worker 启动配置：`SP_USERNAME`、`SP_PASSWORD_FILE`、`SP_PROJECT_ID`（以及兼容的旧 `SP_TOKEN`）；
密码文件权限必须为 `0600`（组/其他可读即拒绝启动），只读第一行，读取后只保存在进程内存。
Worker 启动先登录、再选择项目，遇到 401 会重新登录；不使用浏览器 Cookie，使用程序会话。Worker 的程序会话可访问全部 `/v1/*`（服务端没有按 Worker 限制路由），实际调用
`claim/heartbeat/complete/fail`、输入 Blob 读取等由 Worker 代码自行约束。

运维 CLI `sp_admin` 的账号管理不经过公开 HTTP 登录接口，也不使用任何登录会话：它封装离线
`storage-server bootstrap-*` 子命令（§7）。命令行绝不接受 `--password`，避免 shell history
和进程列表泄漏。

## 7. 管理与初始化

运行期账号管理现状（务必区分离线与运行期）：

- **当前实现：离线初始化/应急**。在约定节点（默认 node-1）停机执行改状态的
  `storage-server bootstrap-*`，命令进入本地管理队列，启动后经 Raft 应用；不逐节点重复执行。
  队列不进复制快照，已应用的业务记录随日志与快照复制，操作步骤见
  [运维文档](distributed-operations.md) §1/§2.1。
- **当前实现：在线管理**。已有管理员用户会话与 `/v1/admin/*`。仅有效管理员用户会话可用，
  Cookie 写请求要求 CSRF，管理写请求要求 `Idempotency-Key`；apply 再核验权限。
  具体以 [API 契约](api.md#管理接口)为准，普通用户会话不具备管理权限。
- `sp_admin` 仍是离线命令封装，不是在线 HTTP 管理客户端；日常管理使用在线接口。

`sp_admin user` 命令：

```text
python3 -m sp_admin user create --username alice --project <id> --write
python3 -m sp_admin user list
python3 -m sp_admin user grant-project --username alice --project <id> --write
python3 -m sp_admin user revoke-project --username alice --project <id>
python3 -m sp_admin user disable --username alice
python3 -m sp_admin user enable --username alice
python3 -m sp_admin user revoke-sessions --username alice
```

对应 C++ 子命令：`bootstrap-user`、`bootstrap-list-users`、`bootstrap-grant-project`、
`bootstrap-revoke-project`、`bootstrap-disable-user`、`bootstrap-enable-user`、
`bootstrap-revoke-user-sessions`。`sp_admin user enable` 与 `bootstrap-enable-user`
对齐；仍没有解锁、改密命令。`sp_admin user create` 的 `--write` 对命令行中
所有 `--project` 同时生效。

约束与行为：

- 密码通过交互式 TTY 隐藏输入（`getpass`，两次确认）或 stdin 一行读取；禁止命令行参数、
  日志和 shell history；CI 初始化使用受保护的 secret 管道。`sp_admin` 校验用户名与密码规范
  （§3.2/§3.3），原生 `bootstrap-user` 同样校验；TTY 隐藏输入与 stdin 均不得记录明文。
- `user create` 必须指定至少一个项目引用；项目可已应用，或在同一节点先入队。
  创建用户与各项目授权分别入队，不承诺跨命令原子性；依赖和唯一性在 apply 核验。
  授权变更对新请求的影响以**实际应用**为起点，不以离线入队为起点。
- 撤销项目授权**只删除授权键**，不撤销该用户的任何会话（包括程序会话）：会话在
  下次读取时当前项目被清空（若撤销的是当前项目），业务接口返回 403 `project_required`，
  需重新选择有权项目。显式请求已撤权项目返回 404。
- 禁用用户的命令实际应用后撤销其所有会话（浏览器、程序）；
  `bootstrap-enable-user` 不恢复已撤销的会话。旧项目 Token 的撤销在切换窗口结束时统一完成。
- 账号处置优先使用在线管理 API；无人能登录时，在约定节点停机入队应急命令并启动核验，
  不要求各节点重复执行。入队退出码、队列清空及就绪恢复均不等于逐项业务成功。
- 第一个管理员账号只能在服务停止时创建，避免默认密码和服务运行期间竞态。
- 不提供默认用户名、默认密码或弱口令种子数据。
- 首次管理员使用原生 `bootstrap-user ... --admin`，见运维文档 §1.1；不假定 Python 封装
  已支持该参数。密码哈希在入口生成后随命令复制，各节点应用同一业务记录，不逐节点重建哈希。
- **已知未解决问题**：队列版本门控可能因成员永久不上报能力而持续阻断，见
  批次 4 整改记录 §10；本次不宣称修复。当前无逐项队列
  结果查询 CLI，须按现有接口核验业务状态，不把后续整改方案当作已实现工具。

## 8. 错误、限流与安全边界

### 8.1 错误码

HTTP 状态码与完整错误码以 `docs/api.md` 的错误表为准，本节不再重复维护整张表，只列
认证特有的码：

| HTTP | code | 触发条件 |
| ---: | --- | --- |
| 400 | `invalid_request` | 登录/切项目/换取会话请求体 JSON、字段类型、长度、未知字段或 `client` 取值错误 |
| 413 | `request_too_large` | 登录正文超过 16 KiB；切项目/换取会话正文超过 4 KiB；以及超过 `MAX_JSON_BYTES` |
| 401 | `invalid_credentials` | 用户不存在、密码错误、账号禁用、账号锁定 |
| 401 | `unauthorized` | 缺少/无效/已撤销会话；用户被禁用；认证端点收到非会话凭据 |
| 401 | `session_expired` | 空闲或绝对过期 |
| 401 | `auth_ambiguous` | Cookie 与程序会话均有效但指向不同用户或不同当前项目 |
| 401 | `legacy_token_disabled` | `reject` 模式下收到非会话 Bearer（含无效 Bearer，见“已知差异”） |
| 403 | `forbidden` | 请求用户不一致；会话当前项目写权限不足 |
| 403 | `project_required` | 会话没有当前项目（含授权被撤销后） |
| 403 | `csrf_failed` | Cookie 会话写请求缺少或错误 CSRF Token |
| 404 | `not_found` | 用户无权切换到该项目/项目不存在 |
| 409 | `username_exists` | 规范化用户名已存在；**仅离线引导触发**，HTTP 无入口 |
| 429 | `rate_limited` | 登录 IP/用户名限流；响应**不带** `Retry-After` |
| 503 | `service_unavailable` | 无 Leader/元数据未追平；Argon2 缺失导致登录不可用 |

登录错误响应使用统一消息，防止用户名枚举。日志不得记录密码、
Cookie、CSRF 和完整用户名。锁定的 401 带 `Retry-After`（秒）；429 不带。

### 8.2 CSRF 与 CORS

- Cookie 会话的所有非 GET/HEAD 请求（含 `/v1/auth/*` 的 POST）都要求 `X-CSRF-Token`。
- CORS 由 `CORS_ALLOWED_ORIGIN`（逗号分隔、精确匹配的列表）控制；未配置时不允许任何跨源。
  **只对白名单 Origin 的响应附加 CORS 头**；服务端**不会拒绝**非白名单 Origin 的状态变更
  请求（请求照常处理，只是浏览器读不到响应）。因此实际防护依赖 `SameSite=Strict` 与 CSRF
  令牌，而不是 Origin 校验。
- 白名单 Origin 的响应附加 `Access-Control-Allow-Origin: <该 Origin>`（不使用 `*`）、
  `Access-Control-Allow-Credentials: true`、`Vary: Origin`；预检响应的
  `Access-Control-Allow-Headers` 为 `Authorization, Content-Type, Idempotency-Key,
  X-Content-SHA256, X-Request-ID, X-CSRF-Token`。**不要**把 `Cookie` 加入允许头：它是浏览器
  禁止由脚本设置的头，Cookie 由 `credentials: "include"` 自动发送。
- `SameSite=Strict` 要求 UI 与 API 同站（same-site）；同源反代是生产部署首选，避免把 Cookie
  暴露给额外来源。
- 登录请求的 `Content-Type: application/json` 服务端不强制。

### 8.3 限流与锁定

**客户端来源**：登录限流的 IP 维度取 `RequestContext::m_strClientIp`。仅当直接对端落在
`TRUSTED_PROXIES`（IP 或 CIDR 列表，非法项启动期报错）内才采信 `X-Forwarded-For`，否则使用
对端地址。**经反代部署必须配置 `TRUSTED_PROXIES`**（nginx 同机写 `127.0.0.1`），否则所有浏览器
共享一个 IP 桶（见 distributed-operations 文档 §3）。解析结果一律**规范化**
（`canonicalizeIp`：IPv4 点分十进制、IPv6 压缩形式并小写）后才作为限流主体与审计来源；否则
`2001:db8::1` / `2001:0DB8::1` / 全展开写法会各占一个计数桶，同一地址只换写法即可绕过 IP 维度。

**限流**：按客户端 IP 与 `username_normalized` 两个维度计数，窗口固定 60 秒，任一维度超过
`WEB_LOGIN_RATE_LIMIT` 返回 429 `rate_limited`。计数与超限判定由 `record_login_attempt` 命令在
apply 内完成（超限不落盘）；Leader 侧的预检只是省写入的快路径，因此并发突发也不会超额准入。
成功登录清除用户名维度的窗口记录（IP 维度不清）。`login-attempt/` 记录由 Leader 维护线程回收：
窗口过期超过 1 小时后经 Raft 删除，删除命令携带扫描时看到的 `window_start_ms` 作 CAS，期间被
新请求刷新过的记录会跳过（GC 不删新鲜计数）。

**锁定**：对存在、未禁用的用户，每次密码错误由 `record_web_login_failure` 在 apply 内累加
`failed_attempts`，达到 `WEB_LOGIN_MAX_FAILURES` 后锁定 `WEB_LOGIN_LOCK_SECONDS`。“连续失败”
**没有时间窗口**：计数只在成功登录或锁定过期后清零。锁定期间即使口令正确也返回 401
`invalid_credentials`。

**请求体限额**：认证路由 body 模式为 `kBuffered`。读取前接入层按 `MAX_JSON_BYTES`（默认 8 MiB）
拒绝过大正文；登录 16 KiB、其他认证端点 4 KiB 的限制在正文读完后由处理器判定，因此不能
作为抵御大正文的手段。

设计要求：计数更新必须原子化且 fail-closed，多节点部署下计数一致（现状偏差见“已知差异”）。

### 8.4 Argon2 缺失与登录容量

- 服务端未链接 libargon2 时，服务**照常启动，ready 正常**；每次登录在运行期返回 503
  `service_unavailable`，且当前没有启动告警与指标（见“已知差异”）。SDK 把 503 视为可重试，
  会对这类永久性失败徒劳重试。
- 假用户哈希写死 `m=65536,t=3,p=1`（§3.3），调参时需同步。
- 每次登录校验占用约 64 MiB 内存（Argon2 内存参数），且**没有并发上限**：并发登录数乘以
  64 MiB 即峰值内存，限流只限制频率不限制并发。容量规划见 distributed-operations 文档 §9。

### 8.5 审计与日志

**现状**（如实）：

- 审计事件仅在请求有项目上下文（当前项目非空）且状态码 <500 时写入，字段含 `request_id`、
  `operation`、`status`、`duration_ms`、`client`、`project_id`、`token`（指纹）、`user_id`、
  `session`（会话摘要前 8 个十六进制字符）、`session_kind`、`csrf`（已校验时为 `ok`）及路径参数。
- 认证类事件按 §8.5 事件清单写入**审计流**（`AUDIT_LOG_PATH`），不受"必须有项目上下文"限制，
  且只含不可逆短指纹：`auth.login`（成功/失败 + `client` + 用户名指纹 + 失败原因）、`auth.locked`、
  `auth.rate_limited`（+ 触发维度）、`auth.logout`、`auth.project_select`、
  `auth.csrf_failed`、`auth.forbidden`、`auth.session_expired`（+ 过期类型）、`auth.legacy_token`、
  `auth.ambiguous`。失败原因/过期类型等经引擎错误的 `audit` 字段传给网关，**不会进入响应体**。
- 离线 `bootstrap-*`（创建/禁用/启用/授权/撤销/撤销会话）写 `<storage_root>/bootstrap-audit.jsonl`：
  每条含操作名、参数、操作者（OS 用户）与退出码，反映本地执行/入队，不证明业务成功。
  应用结果另由管理审计和去重记录保存（见 API 契约），不意味着已有公开队列结果查询接口。
  密码明文不落盘；用于认证的密码哈希会作为业务记录保存。

**设计要求：必须审计的事件**（缺口见“已知差异”）。每条至少包含 `ts`、`request_id`、`event`、
`result`、`client_ip`，已知时附 `user_id`、`session`（指纹）、`session_kind`、`project_id`、
`reason`（稳定的原因码，不含用户输入）；用户名只以不可逆短指纹出现，永不记录密码、Cookie、CSRF、
完整会话值或完整用户名：

| 事件 | 额外字段 |
| --- | --- |
| `auth.login` 成功/失败 | `client`（browser/program）、失败时 `reason`（`bad_credentials`/`disabled`/`locked`）、用户名指纹 |
| `auth.locked`（锁定触发） | `user_id`、`locked_until` |
| `auth.rate_limited` | `dimension`（ip/username）、主体指纹 |
| `auth.logout` | `session`、`session_kind` |
| `auth.project_select` | `project_id`、结果（含无权 404） |
| `auth.csrf_failed` / `auth.ambiguous` | `session`、`user_id` |
| `auth.forbidden`（用户不一致/只读写入） | `session_kind`、`operation` |
| `auth.session_expired` | `session`、过期类型（idle/absolute） |
| `auth.legacy_token`（shadow 命中/reject 拒绝） | 令牌指纹、模式 |
| 离线账号操作（`bootstrap-*` 创建/禁用/启用/授权/撤销/撤销会话） | 本地 OS 操作者、目标与退出码反映入队；业务应用结果按管理审计核验，不混同两个时点 |

## 9. 迁移与发布顺序

`AUTH_LEGACY_TOKEN_MODE` 的**默认值是 `reject`**。下列步骤 1 要求显式设置 `shadow`：升级后
若不显式设置 `shadow`，所有旧客户端（旧 UI、旧 Worker、SDK 的项目 Token）立即失效。

`shadow` 模式的实际行为是**完全放行**旧项目 Token（照常认证），仅附加 `Deprecation: true` 与
`Sunset` 响应头，并递增 `sp_auth_legacy_token_requests_total`；不是“只记录命中指标”。`Sunset`
`Sunset` 响应头由 `AUTH_LEGACY_SUNSET` 配置（默认 `Wed, 30 Jun 2027 23:59:59 GMT`），须为未来 IMF-fixdate。

1. 发布用户管理命令（`bootstrap-user` / `sp_admin user`）与会话认证，并**显式**设置
   `AUTH_LEGACY_TOKEN_MODE=shadow`：旧 Token 仍可用，但不再作为新账号的发放方式。
2. 为每个 SDK、Worker 建立独立用户，授予最小项目权限；通过隐藏输入或受控 secret 完成首次
   登录。口令来源规则：**禁止出现在命令行与日志**；允许经权限 `0600` 的密码文件
   （Worker 的 `SP_PASSWORD_FILE`）、`EnvironmentFile` 或环境变量注入（与 AGENTS.md 一致）。
3. 发布支持 Cookie 与程序会话的 Web UI/SDK/Worker 版本，旧客户端
   收到 `Deprecation`、`Sunset` 响应头并进入升级清单。
4. 观察 `sp_auth_legacy_token_requests_total` 为零且所有客户端版本达到最低版本后，切换
   `AUTH_LEGACY_TOKEN_MODE=reject`；旧项目 Token 返回 401（设计为 `unauthorized`，现状为
   `legacy_token_disabled`，见“已知差异”）。注意 reject 模式也会对该指标计数。
5. `reject` 稳定运行一个完整发布周期后，停止 `sp_admin token issue`，将令牌记录标记为只读；
   再经过备份确认后删除旧表及 distributed TokenRecord 迁移代码。

回滚（紧急窗口）：把 `AUTH_LEGACY_TOKEN_MODE` 临时改回 `shadow`，不得重新签发旧 Token；
已创建的用户会话继续有效。**回滚到 `shadow` 会重新放行所有未吊销的旧 Token**，因此回滚前必须
先吊销已知泄漏的旧 Token（`bootstrap-revoke-token` / `bootstrap-revoke-all-tokens`，离线执行）。
**删除旧 Token 表与迁移代码（步骤 5）之后回滚失效**——此后无法再回到 `shadow`；因此顺序必须是：
先确认不再需要回滚，再删除。若发现会话泄漏，优先在线管理员撤销；应急时在约定节点停机入队
`revoke-sessions`，启动并核验结果，必要时
轮换 Cookie 名；若发现旧 Token 泄漏，保持 `reject` 并吊销对应记录。

## 10. 测试与验收

现有测试覆盖（`python/tests/test_web_auth_integration.py`、`test_login_rate_limit.py`）：基本
登录与选项目、错误响应统一、无权项目切换 404、`legacy reject`、撤权后会话清空当前项目、
登录限流的用户名/IP 双维度与 429 错误码。**尚无测试**：Cookie 属性、CSRF、会话过期、账号
锁定、`auth_ambiguous`、登出（含重复登出）、SDK/Worker 重登。以下用例标注
“已覆盖/尚无测试”。

### 10.1 后端单元与契约测试

- 用户名规范化：给定 `Alice` 与 `ａlice`（NFC/case-fold 后相同）的创建请求，当后者在前者
  存在时创建，则离线引导报“用户名已存在”。（`engine_unit` 仅覆盖 trim/大小写规范化；NFC 与唯一性尚无测试）
- Argon2id：给定正确/错误口令，当 `passwordVerify`，则分别为 true/false；`passwordNeedsRehash`
  对低参数哈希返回 true。（`engine_unit` 已覆盖；登录路径的重哈希已实现，见
  `src/engine/engine_admin_http.cpp` 登录成功分支）
- 会话：给定一个会话，当超过空闲/绝对期限、被撤销或用户被禁用后再请求，则分别返回
  401 `session_expired`/`unauthorized`/`unauthorized`。（尚无测试）
- Cookie 属性：给定 `client=browser` 登录成功，当读取 `Set-Cookie`，则含 `HttpOnly`、`Secure`、
  `SameSite=Strict`、`Path=/`、`Max-Age=<WEB_SESSION_ABSOLUTE_SECONDS>`，且响应 JSON 不含
  `session_token`。（尚无测试）
- 登录错误：给定不存在用户与错误口令，当登录，则状态码、code、message 完全相同；锁定用户的
  差异按“已知差异”列出。（统一性已覆盖，锁定尚无测试）
- 项目切换：给定无授权项目，当 `POST /v1/auth/project`，则 404 `not_found`；给定授权项目，
  则 200 且返回新 `csrf_token`。（已覆盖）
- CSRF：给定 Cookie 会话，当 POST 缺少/错误 `X-CSRF-Token`，则 403 `csrf_failed`；GET 不要求；
  程序会话 POST 不带 CSRF 成功。（尚无测试）
- `auth_ambiguous`：给定两个不同用户的有效会话，当同时携带 Cookie 与 Bearer，则 401
  `auth_ambiguous`。（尚无测试）
- 登出：给定有效会话，当登出，则 204；再次使用同一凭据请求任意接口与再次登出，均 401
  `unauthorized`。（尚无测试）
- 响应形状：给定成功登录/`GET /session`/`POST /project`，则 JSON 键集合分别等于 §4 所列字段
  （登录无 `session_token`（browser）/有（program），`project` 响应含 `current_project_id`、
  `can_write`、`projects`、`csrf_token`）。（部分覆盖）
- SDK、Worker：给定会话过期，当发起请求，则 SDK 抛 `SpSessionExpiredError`、Worker 重新登录
  后继续；reject 模式下旧 Token 返回明确错误。（旧 Token reject 已覆盖，重登尚无测试）

### 10.2 Web UI 测试

- 首次打开显示登录页；刷新时有效 Cookie 恢复会话，无效 Cookie 回登录页。
- 登录中按钮禁用，错误不区分账号不存在/密码错误；密码不会出现在 DOM 文本、URL 或日志。
- 多项目用户可以切换；无项目用户不能进入数据页，写请求不会发出。
- 401 清理状态且不重放写请求；403 `project_required` 打开项目选择器。
- 所有变更请求带 `credentials: include` 和当前 CSRF；登出后 Cookie 清理。
- 端点切换与会话失效时取消传输，项目切换保留任务原项目。

### 10.3 集成与安全验收

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
python3 -m pytest python/tests/ worker/tests/ -q
cd web && npm run build && npm test
```

额外验收（给定-当-则；括号内标注覆盖情况）：

- HttpOnly：给定 TLS 下浏览器登录，当响应返回，则 `Set-Cookie` 含 `HttpOnly`，且响应 JSON
  与所有后续 JSON 正文中不含会话值（`document.cookie` 的行为由浏览器保证，无需服务端测试）；
  日志与审计输出中不出现密码、完整会话值、CSRF 或旧 Token（grep 断言）。（尚无测试）
- 锁定：给定存在的用户，当连续 `WEB_LOGIN_MAX_FAILURES` 次错误口令，则第 N+1 次（即使口令
  正确）返回 401 `invalid_credentials`，`WEB_LOGIN_LOCK_SECONDS` 后恢复。（尚无测试）
- 多节点计数：给定三节点集群、同一用户，当在不同节点各发起错误登录共 `WEB_LOGIN_MAX_FAILURES`
  次，则任一节点上随后的登录均被锁定（计数经 Raft，读自各节点状态机）。（尚无测试）
- 授权不被绕过：给定会话当前项目的授权被撤销，当服务重启或 Raft Leader 切换后再请求业务接口，
  则 403 `project_required`，显式指定已撤权项目返回 404；给定无 Leader/元数据未追平，则认证相关请求返回 503 而不是放行。
  （撤权后清项目已覆盖，重启/切主尚无测试）
- 旧 Token：给定 `reject` 模式，当使用任一旧项目 Token，则始终 401。（已覆盖，错误码见“已知差异”）
- Blob 上传/下载由浏览器流式处理，不把完整文件读入内存。

## 11. 明确边界检查清单

- [ ] API 层只翻译协议；用户、会话和项目授权查询位于领域/引擎层。
- [ ] Cookie 会话始终绑定一个用户和可选当前项目；项目权限每次服务端校验。
- [ ] 密码只在登录请求和内存校验过程出现；不进入数据库明文、Raft、日志、URL 或 Token。
- [ ] Web UI 不再让用户手工填写项目 ID 来获得权限；项目列表来自服务端。
- [ ] 切换完成后旧 Bearer 项目 Token 不再可用；令牌在迁移完成后统一吊销（`bootstrap-revoke-all-tokens`）。
- [ ] SDK/Worker 只使用用户程序会话；口令不出现在命令行与日志，不在配置文件保存项目 Token。
- [ ] 所有 Cookie 写请求有 CSRF；所有跨源来源采用精确白名单。
- [ ] 会话没有当前项目且未指定请求项目时拒绝业务请求，不自动选择第一个项目。
- [ ] 认证失败、锁定和限流不会泄漏用户存在性或失败次数。
- [ ] 迁移可回滚到 `shadow`（回滚前先吊销泄漏的旧 Token），但不重新签发旧 Token；用户会话和授权数据保留。

## 已知差异（2026-10-08 评审）

以下各条是“设计更合理、代码偏离”的项：正文保持设计原意，代码修复后逐条删除。格式：差异 +
设计应有行为。截至 2026-10-08 第十七轮已移除 13 条（失败计数 fail-closed、Argon2 缺失可观测、
`Sunset` 可配置、`scope` 只接受 `transfer`、`sp_admin user enable`、锁定响应不再泄漏存在性、
登录并发上限、reject 模式无效 Bearer 只算确认的旧 Token、`web-session/` 过期与撤销回收、
`bootstrap-user` 的规范校验与 TTY 隐藏输入、登录时低参数哈希自动升级、§8.5 认证审计全覆盖、
删除 Worker 的 `--token` 命令行参数）。

1. **任何人可锁定任意已知用户**：连续 5 次错误口令即锁定该用户 15 分钟。设计应有行为：锁定策略
   不能被未认证方低成本用于拒绝服务（见待决 D-6 的相关缓解建议）。
2. **CSRF 每次轮换**：服务端仍在每次 `GET /session`、切项目时轮换 CSRF；旧标签页写请求收到
   403 `csrf_failed` 后，前端自动刷新 `/session` 获取新 token，但不自动重放原请求。


## 待决设计问题

以下项均**待决**，设计尚未采纳，每条给出建议，由评审后定夺。

- **D-1 会话 Cookie 持久化**：§1.2 要求“关闭浏览器后会话必须失效”，但 Cookie 带
  `Max-Age=28800`（持久 Cookie），二者矛盾。选项 A：会话 Cookie 不设 `Max-Age`（仅绝对过期靠
  服务端强制）；选项 B：改写目标为“浏览器重启后会话保留至空闲/绝对过期”。待决，不预选。
- **D-2 用户名同形字（homoglyph）策略**：目前仅 NFC + case-fold，不防同形混淆（如西里尔字母
  与拉丁字母）。建议限制用户名为 ASCII 或加入混合脚本检测。待决。
- **D-3 解锁/改密命令缺失**：`sp_admin` 仍无 `user unlock`、`user set-password`，待决。
  `user enable` 与 `bootstrap-enable-user` 已存在，不再列为缺失。
- **D-4 `__Host-` Cookie 前缀**：**已实施（批次 5 §3.4）**——`WEB_AUTH_COOKIE_NAME` 支持显式配置
  `__Host-<后缀>`（放开了 `-`），设置与清除恒为 `Secure; HttpOnly; Path=/; SameSite=Strict` 且无
  `Domain`；解析时同名 Cookie 出现两次即 401 `unauthorized`（登录路由除外：其凭据在正文里，
  重复名只是"不使用旧 Cookie 清会话"，否则用户会连重新登录恢复的路径都没有）。
  **默认名仍是 `sp_web_session`**：未显式切换时同站子域仍可种同名 Cookie；该边界的真实浏览器
  固定变体复现尚未完成，属 G3 未验收项。
- **D-5 `Cache-Control: no-store`**：登录与 `GET /session` 响应含 CSRF 与用户数据，建议加
  `Cache-Control: no-store`。待决。
- **D-6 失败计数无时间窗口**：连续失败计数只在成功或锁定过期后清零；建议改为滑动窗口，并结合
  IP 维度降低“拒绝服务锁定”面（对应已知差异 2）。待决。
- **D-8 登录并发上限**：见已知差异 7，建议默认并发上限（如 CPU 核数）与指标。待决。
