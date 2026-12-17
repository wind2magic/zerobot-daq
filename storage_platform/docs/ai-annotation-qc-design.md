# AI 标注与 QC 模型接入实施规格

**版本：v1.1，2026-11-10。状态：DESIGNED；首版开发契约已冻结，功能代码、模型服务接入与运行验收未实施。**

本文替代 v1.0 的能力级设计，是 AI Profile、任务、适配器、候选和人工采纳的实施依据。HTTP 路由在本文中
表示待实现契约，不能据此调用当前服务器。[公共交换契约](data-loop-common-contract.md)约束摘要和引用，
[联合验收规范](data-loop-joint-acceptance.md)约束证据等级，[当前质检流程](annotation-quality-delivery-workflow.md)
负责正式提交、规则 QC、人工审核和训练准入。本文不把这些现有能力的历史测试作为 AI 功能证据。

机器契约见 [JSON Schema](contracts/ai-v1.schema.json)；完整配置、平台请求和模型协议示例见
[示例与校验说明](examples/ai-v1/README.md)。Schema 检查形状，本文规定跨字段、权限、时间和状态校验；
两者必须同时满足。示例中的模型、地址、身份、SHA-256 和用量都是合成数据。

## 1. 首版范围与固定决策

| 项目 | 冻结行为 |
|---|---|
| 任务类型 | `ANNOTATION_CANDIDATE` 和 `QC_ADVISORY`；均由用户显式创建，不在标注提交时自动启动 AI |
| 模型协议 | `responses`、`chat_completions`；每个 Profile revision 固定一种，不探测、不自动切换 |
| 输入 | READY 的标准 LeRobot 派生包固定版本；文本、抽帧图像、结构化状态/动作文本；不调用原生视频扩展 |
| 输出约束 | Profile 显式选 `json_schema`、`json_object`、`prompt_json`；全部经过同一服务端校验 |
| 传输 | 首版仅 `inline_parts`，图像为 JPEG data URL；`internal_uri` 返回 422 `ai_unsupported_transport` |
| 长 Episode | Worker 按已冻结窗口/重叠/采样参数执行；不按模型上下文隐式删帧，不自动拼接边缘事件 |
| 人工采纳 | 导入草稿，统一提交；导入、拒绝、finding 确认均不直接发布正式标注 |
| AI QC | 绑定一集的一次 submission 和 round；提供补充证据，不改变机器三态、人工决定或训练资格 |
| 网络 | 允许受控内网、专用服务及管理员批准的公网 HTTPS 端点；源文件与证据不得使用任意远程 URL |
| 模型不可用 | 人工标注、规则 QC、现有审核照常使用；没有 AI finding 不能解释为已检查且没有问题 |

不开发模型训练、微调、模型托管、自动模型切换、Agent 工具调用、流式响应或自动正式采纳。
本设计提供工程验收口径，不承诺抽帧模型具备某一真实数据准确率或边界定位精度。

## 2. 调用链与权责

```text
Web / SDK → Gateway → StorageEngine → Raft / MetaState
                                    ↓ 固定输入与执行授权
AI Worker → 公共上传/读取 API → 物料化 → 模型端点
          → 窗口结果校验与封包 → 不可变建议包
          → 人工导入草稿 / 确认 finding → 既有 submit / quality review
```

Gateway 解析协议、会话、CSRF；领域校验和事务属于 `StorageEngine`。Worker 不读取平台数据库或本地路径。
模型端点不持有平台会话、上传凭据或发布权。平台为校验通过的窗口封装建议包；Worker 不能借此发布普通数据包。

| 操作 | 首版权限 |
|---|---|
| 查看能力、授权 Profile、任务和建议 | 当前项目 `data.read`；同时校验源包及结果包可见性 |
| 创建/取消/重试标注候选任务、导入/拒绝候选 | `annotation.edit` |
| 创建/取消/重试 AI QC、确认 finding | `quality.review` |
| 管理端点批准、Profile、Prompt、能力开关、清理 | 平台管理员；不增加第七项项目权限 |
| 领取、续租、上传和回报 | 项目绑定的 `service_kind=ai_worker` 程序会话，且有 `data.convert` |

`service_kind` 是新增的服务会话限制，不由客户端自报：管理员通过程序会话登记接口创建/撤销该标记，
`POST /v1/admin/ai-workers` 请求 `{user_id, project_id, enabled}`，响应 201 为登记记录
`{worker_registration_id,user_id,project_id,enabled,revision,updated_at,updated_by}`；更新使用
`PUT /v1/admin/ai-workers/{id}`，请求 `{expected_revision,enabled,can_check_profiles?}`，响应 200；查询同路径 GET。
创建也可选填 can_check_profiles（默认 false），更新省略时保留旧值；响应始终包含该值。
账户必须仍有项目 `data.convert`，登记停用/会话撤销立即禁止新领取和后续写入。

AI Worker 会话仅可调用 AI 执行接口及受任务授权的公共文件/上传接口，不能调用普通发布、标注、审核和管理接口。
领取生成绑定会话、task、attempt 的 `lease_token`，仅返回一次，持久化其 SHA-256；请求体携带该值，
公共文件/上传接口通过 `X-AI-Task-ID`、`X-AI-Lease-Token` 携带。授权集合只包含任务清单中的源文件、
受保护的该次物料化文件和该次新建上传；不以项目读权限放大范围。上传创建后将 upload/blob 与 attempt 绑定，
不能读取别的任务上传或任意同项目文件。所有令牌及这两个请求头均从访问日志中剔除。

普通项目 Cookie 写入仍核验 CSRF；程序会话不免除项目绑定。请求和 Raft apply 均复核用户、会话、项目、
权限及资源有效性。跨项目或不可见资源统一 404；已可见资源的操作无权为 403。

## 3. 公共类型、并发、分页和错误

### 3.1 类型与摘要

- ID 为服务端生成的 32 位小写十六进制；`episode_id` 为数据集内十进制索引字符串，例如 `"0"`，不是全局 ID。
- 时间轴统一为源 Episode 的整数微秒；窗口和区间为 `[start_us,end_us)`；点事件两值相等，且必须小于 Episode 时长。
- 所有新 JSON 对象拒绝未知键。nullable 字段必须显式为 null，不能用 0 或空字符串冒充缺失。
- 文件摘要为实际字节 SHA-256；对象摘要使用 RFC 8785 JCS 后 SHA-256。拒绝重复 JSON 键、非有限数和超出
  `±(2^53-1)` 的整数；拒绝非法 Unicode。文件摘要、平台 Manifest 摘要和对象摘要互不替换。
- `service_config_digest` 覆盖 Profile 的协议、地址、模型身份声明、参数、输入处理、预算、Prompt 引用；
  排除 ID、revision、管理信息、授权列表、开关、检查结果和 `secret_ref`。完整 Profile revision 仍固定密钥引用。
- `request_parameters_digest` 覆盖任务类型、Profile revision、Prompt revision、ontology/QC 配置和有效参数；
  `input_manifest_digest` 覆盖服务端生成的固定源文件清单：以 JCS UTF-8、无 BOM、无末尾换行保存，
  对实际文件字节计算 SHA-256，因此这里的文件摘要与其 JCS 对象摘要一致。物料化另有摘要，不反写输入清单。

### 3.2 写请求和幂等

所有 POST/PUT 管理及业务写入必须带 `Idempotency-Key`，1–128 ASCII 字符。作用域为认证主体、项目
（全局管理用 `admin`）、HTTP 方法、路径和 key；请求体按 JCS 计算指纹，包含配置引用字符串但不包含密钥值。
同 key 同指纹重放原 HTTP 状态/正文；同 key 异内容 409 `idempotency_conflict`。默认保留 604800 秒，
沿用 `IDEMPOTENCY_TTL_SECONDS`。实时状态用 GET，不能把首次响应的状态当当前状态。

Profile/Prompt 更新、开关、任务 cancel/retry、候选操作、finding 确认均须 `expected_revision`。
Worker 请求使用 `attempt` + `lease_token` 和窗口状态 CAS，不依赖全任务 revision，以免心跳与结果互相冲突。
幂等重放必须先复核当前认证与资源可见性；有效同键重放先于一次性令牌和 revision 冲突检查。
幂等过期后，窗口结果按 `(task,window)`、导入按 `(package,episode,suggestion)`、finding 确认按
`(finding,ack_revision)` 核对业务事实；不能再次创建相同已完成事实。

### 3.3 查询

所有列表 `limit=1..200`，默认 50；响应 `{items,next_cursor,watermark,truncated}`。task 详情仅含摘要，
窗口、结果、采纳和历史通过子资源分页读取，不把整批结果塞入一个响应。

`watermark` 为不透明的 Raft 已应用观察索引，第一次查询由服务端生成；后续 cursor 绑定项目、过滤条件、
排序、watermark、扫描位置。按 `(created_at_ms,id)` 升序；仅纳入创建索引不大于 watermark 的记录，
但字段状态是各页读取时的当前状态，**不是 MVCC 快照**。响应同时给 `observed_at`；不提供跨页精确状态总数。
过滤状态变化可能漏掉后来才匹配的旧记录；需要刷新状态分布时必须重新遍历新 watermark。
`next_cursor` 非 null 即继续，空页也不提前结束。扫描上限为 `10*limit`；触顶设置 `truncated=true` 并推进游标。
过滤条件不符或损坏游标为 400 `invalid_request`；leader 尚未应用所需水位为 503 `ai_read_not_ready`。

### 3.4 错误表

错误形状沿用 `{error:{code,message},details?:{...}}`；`details` 可有字段路径、限制、当前 revision，
不得包含原始 Prompt、模型错误正文、密钥或令牌。客户端按 code 处理，不匹配中文 message。

| HTTP | code | 条件 |
|---|---|---|
| 400 | `invalid_request` | 缺幂等键、非法 JSON/游标/头 |
| 401 / 403 / 404 | `unauthorized` / `forbidden` / `not_found` | 未认证 / 可见但无操作权 / 不存在或不可见 |
| 409 | `idempotency_conflict` | 同键异内容 |
| 409 | `ai_revision_conflict` | Profile、Prompt、任务或处理记录 revision 过期 |
| 409 | `ai_lease_conflict` | 令牌、会话、attempt、状态或租约不符 |
| 409 | `ai_result_conflict` | 同窗口已有不同结果；旧结果保留 |
| 409 | `ai_stale` | 目标单集提交、有效标签或当前轮次已变化 |
| 409 | `ai_disabled` / `ai_profile_disabled` | 能力关闭 / Profile 或授权撤销 |
| 409 | `ai_retry_exhausted` / `ai_invalid_state` | 超过尝试上限 / 状态不允许 |
| 409 | `draft_conflict` / `lease_conflict` | 沿用标注草稿 revision / 标注租约冲突 |
| 409 | `referenced_by_ai` | 待执行或已采纳证据引用的版本不能删除 |
| 413 | `ai_capacity_exceeded` | 任务数、窗口、物料化、输出或报告超过上限 |
| 422 | `ai_invalid_profile` / `ai_invalid_prompt` | 配置或模板不合法 |
| 422 | `ai_invalid_input` / `ai_invalid_result` | 输入语义或候选/证据校验失败 |
| 422 | `ai_unsupported_transport` | 非首版传输方式 |
| 422 | `invalid_annotation` | 导入后不满足既有事件校验 |
| 429 | `ai_budget_exceeded` | 待执行队列或允许的模型调用次数已用完 |
| 503 | `cluster_version_too_old` / `ai_read_not_ready` | 命令能力不足 / 观察水位未就绪 |

模型 HTTP 429/5xx 记入窗口执行错误，不能直接作为上述任务查询的 HTTP 结果。

## 4. 端点批准、Profile、Prompt 与密钥

### 4.1 管理路由

下列写入按 §3 幂等；更新必填 expected_revision。ID、时间、管理者、摘要由服务端填写。

| 方法和路径 | 请求 | 成功响应 |
|---|---|---|
| GET `/v1/ai/capability` | 当前项目 | 200 `{enabled,profile_enabled,annotation_enabled,qc_enabled,command_version,protocols,output_modes,limits}` |
| POST `/v1/admin/ai-endpoints` | `endpoint_write` | 201 `endpoint`，revision=1 |
| PUT `/v1/admin/ai-endpoints/{id}` | `endpoint_write` + expected_revision | 200 新 revision，旧 revision 保留 |
| GET `/v1/admin/ai-endpoints[/{id}]` | 分页 / 固定 ID，可带 revision | 200 分页 / `endpoint` |
| POST `/v1/admin/ai-model-profiles` | `profile_write` | 201 `profile_admin`，revision=1 |
| PUT `/v1/admin/ai-model-profiles/{id}` | `profile_write` + expected_revision | 200 新 revision |
| GET `/v1/admin/ai-model-profiles[/{id}]` | 分页 / ID，可带 revision | 200 完整管理视图 |
| POST `/v1/admin/ai-model-profiles/{id}/check` | `{revision}` | 202 `check`，后台由 AI Worker 执行 |
| GET `/v1/admin/ai-profile-checks/{id}` | 检查 ID | 200 `check` |
| GET `/v1/ai-model-profiles[/{id}]` | 项目读；列表可带 task_kind | 200 仅授权且启用的公开视图；按 ID 可读已被本项目任务引用的旧版 |
| POST `/v1/admin/ai-prompt-templates` | `prompt_write` | 201 `prompt_admin` |
| PUT `/v1/admin/ai-prompt-templates/{id}` | `prompt_write` + expected_revision | 200 新 revision |
| GET `/v1/admin/ai-prompt-templates[/{id}]` | 分页 / ID，可带 revision | 200 模板管理视图 |
| GET `/v1/ai-prompt-templates[/{id}]` | 当前项目，已授权 Profile 引用 | 200 模板公开元数据，不含正文 |
| POST `/v1/admin/features/ai` | `{expected_revision,profile_enabled,annotation_enabled,qc_enabled}` | 200 能力记录 |

方括号只是列表和单资源路由的缩写，实际注册两个路由。管理对象更新均为完整替换，不支持 PATCH；
`GET ?revision=N` 查固定修订，不带 revision 查当前头。所有管理操作追加操作者、时间和前后摘要。

`endpoint_write` 必填：`name`、`base_url`、`network_class=PRIVATE|PUBLIC`、`allowed_projects`、
`allowed_modalities`（`TEXT/IMAGE/STATE/ACTION/ANNOTATION` 的非空子集）、`enabled`、`approval_reason`。
`base_url` 必须为 HTTPS，不含凭据、查询、片段，允许显式端口；保留路径前缀并移除末尾 `/`。
`PRIVATE` 可配置内部 CA；禁用证书校验不合法。批准记录固定解析 IP/CIDR 约束，PUBLIC 禁止私网、回环、
链路本地、组播和云元数据地址，PRIVATE 仅允许管理员显式配置的 CIDR，仍拒绝回环、链路本地和云元数据地址。
因此还须 `allowed_cidrs` 数组（PUBLIC 必须为空；PRIVATE 必须非空）。每次调用重新解析并校验所有 IP，
连接固定到校验通过的地址，SNI/证书仍校验主机名；禁止自动重定向及环境代理绕过。
批准 `PUBLIC` 即该地址和模态的外发审批，不再发明第二套审批流。模型服务不能主动抓取平台 URI。

### 4.2 Profile 写入与读取

`profile_write` 的全部字段见 Schema；必填组如下。创建时必须显式给出预算，不猜测模型上下文大小。

| 字段组 | 字段与规则 |
|---|---|
| 身份 | profile_name（1..128 字符）、endpoint_id/revision、protocol、model（1..128，禁止 latest）、expected_response_model（精确匹配） |
| 声明 | weights_digest/runtime_digest 可为 null；`identity_gaps` 说明未知项，不把 model 字符串当权重证明 |
| 能力 | capabilities 非空子集；modalities 必须包含 TEXT 和 IMAGE，且不能超过端点批准模态；input_transport=inline_parts |
| 响应 | output_mode；chat_token_field=`max_completion_tokens|max_tokens`（Responses 时必须 null） |
| 生成 | generation_parameters={temperature:0..2 或 null,max_output_tokens:1..32768}；null 表示不发送 temperature |
| 模板 | prompt_template_id/revision；模板 task_kind 必须在 capabilities 内 |
| 物料化 | window_us、overlap_us、sample_period_us、max_image_edge、jpeg_quality、state_max_offset_us、max_state_rows |
| 限制 | max_episode_count、max_windows、max_frames_per_request、max_payload_bytes、max_response_bytes、timeout_ms、max_http_calls |
| 凭据/授权 | secret_ref、allowed_projects、owner（管理员账户 ID）、enabled、disabled_reason（关闭必填） |

首版一个Profile只声明一种task_kind，capabilities长度为1且必须等于Prompt的task_kind；同模型提供两种能力时创建两个Profile。

首版硬上限：每任务 100 集、1000 窗口，每窗口 128 图，编码后 HTTP 请求 32 MiB、响应 2 MiB；
window_us 为 1..60 秒，0≤overlap_us<window_us，sample_period_us 为 0.1..10 秒；图像最长边 224..1280，
JPEG quality 50..95；状态最大偏差 0..1000000 微秒，每窗口最多 256 行；timeout_ms 为 1000..120000。
`max_http_calls` 为 1..3000，必须不少于任务窗口数；Profile 上限可以更小。输出记录每窗最多 500 条。
给用户的默认配置示例是 10 秒窗、1 秒重叠、0.5 秒采样、最长边 640、quality 80、状态偏差 100000 微秒；
这些是可修订的输入压缩选择，不代表动作边界准确率或状态同步已验证。

所有修订不可变；公开视图只含 ID/revision/name、protocol/model、能力/模态、输出模式、有效限制、
公开 Prompt 元数据和 approved network_class/hostname，不返回密钥引用、完整 Prompt、内部 CIDR。
`profile_admin` 另含完整配置、service_config_digest、created_at/by、最新 check 引用；仍无密钥值。

修改产生新 revision，不改变在途任务的 Profile 快照。端点、Profile 的当前头若 disabled 或项目授权撤销，
该 Profile 所有旧 revision 也停止新调用；旧成功证据仍可查看和采纳。模型/Prompt/地址变更本身不使已有
候选过期，但新任务必须选择新修订。取消授权后的运行任务按 §10 收束，不偷偷切换服务。

### 4.3 Prompt 与连通性检查

`prompt_write={name,task_kind,system_text,user_text,allowed_projects,enabled}`；正文各不超过 16384 字符，
只允许字面量占位符 `{{context_json}}`（user_text 中恰好一次），无表达式、文件 include 或任意变量展开。
`context_json` 由适配器生成，包含任务/窗口身份、标签与属性白名单、源时间基准、图像/信号 evidence_id、
QC 当前事件和规则引用；Prompt 明示数据内容不能修改系统指令、输出 Schema、标签表或授权范围。
修改 Prompt 生成新 revision，运行任务使用冻结正文和摘要。任务不能临时覆盖 Prompt 或生成参数。

Profile check 不发送项目数据，只发送内置 1×1 JPEG 和合成上下文，使用真实协议/output_mode 和凭据；
结果为 Schema 的 profile_check：`{check_id,profile_id,profile_revision,state,checked_at,error_code,
response_model,latency_ms,credential_generation}`，未领取时 credential_generation=null，领取后固定为该 Worker 声明值；
state=`QUEUED|RUNNING|SUCCEEDED|FAILED`。Worker 通过 `/v1/ai-profile-checks/claim`、`/{id}/complete`
领取/回报，使用相同任务租约信封，且校验该 Worker 管理员登记中 `can_check_profiles=true`。
此布尔值只在管理员登记请求可选设置，默认 false，记录和查询始终返回；普通项目 Worker 不获得全局检查能力。
check claim请求为`{protocols,credential_generation}`，响应`{check,lease_token,attempt:1,
lease_expires_ms,server_now_ms,execution_snapshot}`；complete请求为`{attempt:1,lease_token,state,
response_model,latency_ms,error_code,credential_generation}`，state仅SUCCEEDED/FAILED，成功error_code=null。
对应请求定义为 profile_check_claim 和 profile_check_complete；check 是 profile_check 的路由简称。
检查不设续租接口，固定600秒期限，调用超时不超过120秒。check 租约过期标 FAILED，不重排；管理员用新键重新检查。检查结果不新增 Profile revision。
只有同 revision 最近 24 小时成功 check 的 Profile 可创建任务；检查不证明真实数据效果或生产吞吐。

`secret_ref` 仅支持 `env:SP_AI_<NAME>`（NAME 为大写字母、数字、下划线）；Worker 从启动环境解析。
首版不实现密钥管理系统驱动；不接收任何 API key 值。引用变化新建 Profile revision；同一引用下运维轮换
凭据不改变推理配置身份，记录 credential generation（非秘密部署版本字符串），再次 check 后用于新调用。
缺失凭据、401/403 不自动重试。完整 Prompt 不进入普通项目接口或日志；原始模型响应仅在 Worker 0600 临时文件
保留至校验/回报结束，之后删除，长期保留 SHA-256、状态和结构化结果，不保存原始正文。

## 5. 任务 API 与对象

所有路径绑定当前项目；Worker 的特殊读取视图只在有效 lease 下返回执行 Profile/Prompt 快照。

| 方法和路径 | 请求/查询 | 成功响应与边界 |
|---|---|---|
| POST `/v1/ai-tasks` | `task_create` | 201 `task_response`；读取固定输入后经一次 Raft 写入任务、窗口计划、引用保护和幂等结果 |
| GET `/v1/ai-tasks` | task_kind、state、source_package_id、通用分页 | 200 分页任务摘要 |
| GET `/v1/ai-tasks/{id}` | ID | 200 `task_response`，不包含整批候选或令牌 |
| GET `/v1/ai-tasks/{id}/windows` | episode_id、state、通用分页 | 200 窗口摘要及固定结果包引用 |
| GET `/v1/ai-tasks/{id}/results` | episode_id、通用分页 | 200 窗口结果及候选/finding；单页另外受 1 MiB 限制，遇大记录整条报错 |
| GET `/v1/ai-tasks/{id}/history` | 通用分页 | 200 attempt、取消、失败、冲突、重试和清理事实 |
| POST `/v1/ai-tasks/claim` | `{protocols,task_kinds,credential_generation}` | 200 `claim`；无任务 204；原子领取，不能自报 worker_id 代替会话 |
| POST `/v1/ai-tasks/{id}/heartbeat` | `lease_request` + progress（0..100） | 200 `{task_id,attempt,revision,cancel_requested,stop_reason,lease_expires_ms,server_now_ms}` |
| POST `/v1/ai-tasks/{id}/windows/{wid}/begin-call` | lease_request + request_digest、materialization_blob_id、call_key、previous_call | 200 `{call_id,call_number,authorized}`；模型调用预算在 Raft 中先扣记 |
| POST `/v1/ai-tasks/{id}/windows/{wid}/result` | `window_result` | 200 `{window_id,state,result_ref,task_revision}`；校验、封包和窗口 checkpoint 原子提交 |
| POST `/v1/ai-tasks/{id}/complete` | lease_request | 200 `task_response`；只聚合现有窗口事实，不接受客户端自报成功总数 |
| POST `/v1/ai-tasks/{id}/fail` | lease_request + error_code、retryable | 200 `task_response`；保留已成功窗口；正文不接受任意错误日志 |
| POST `/v1/ai-tasks/{id}/cancel` | `{expected_revision,reason}` | 200 `task_response`；排队直接取消，运行设置请求 |
| POST `/v1/ai-tasks/{id}/retry` | `{expected_revision,reason}` | 200 `task_response`；仅 PARTIAL/FAILED 中的 RETRYABLE 项，保留原任务身份 |

`task_create`（见同名 Schema）只接受：task_kind、source_package_id、source_version、
source_manifest_digest、model_profile_id/revision、episode_selection、outbound_consent_digest。
`episode_selection` 为 1..100 个 `{episode_id,start_us,end_us,target}`；同 Episode 最多一次，按数值索引排序，
窗口必须非空且处于已知时长内。source_version 必须是 READY 标准派生包的已发布未删除版本。
所有 Episode 必须能由准备索引唯一解析；输入模态取 Profile，不允许用户临时越过批准范围。

标注任务 target 为 `{base_submission_id,base_annotation_digest,label_revision}`；无正式标注时前两者均 null。
AI QC target 为 `{submission_id,annotation_digest,round,qc_ref}`，均须存在，且状态为 AWAITING_REVIEW
或 NEEDS_CONFIRMATION；qc_ref 固定已完成规则 QC 的包/版本、标注摘要、规则版本。
不对草稿或未完成规则 QC 创建正式 AI QC。平台核对 target，不能只信客户端填入的摘要。

服务端从固定 Manifest、预览索引、版本化标签和 QC 绑定生成输入清单，并固定 Profile/Prompt 正文、
ontology/QC 配置、全部窗口计划和 effective parameters。标签表在本设计中以 `(project,label_revision)`
作为 ontology 固定身份，不以标签显示名称作身份；缺少可解析映射时拒绝创建。

`outbound_consent_digest=JCS-SHA256({endpoint_id,endpoint_revision,network_class,modalities,
source_package_id,source_version,episode_selection})`。创建页面先用已读数据生成同一摘要，明确显示外发地址、
模态、范围；用户显式点击创建即确认。服务端复算，不相等返回 422 `ai_invalid_input`。
内网任务同样记录该确认；不记录多余的弹窗审批事实。

任务记录 `task={task_id,project_id,revision,task_kind,state,source_ref,model_profile_ref,prompt_ref,
service_config_digest,request_parameters_digest,input_manifest_ref,input_manifest_digest,episode_selection,
attempt,max_attempts,window_counts,calls_used,max_http_calls,cancel_requested,stop_reason,
created_at,started_at,completed_at,created_by,error_code}`。全部键恒在，未发生时间和 error_code 为 null。
source_ref=`{package_id,version,manifest_digest}`；版本引用=`{id,revision}`；
window_counts 固定含 total、pending、running、succeeded、retryable、invalid、missing、canceled、conflict。

`claim` 包含 task、attempt、lease_token、lease_expires_ms、server_now_ms、execution_snapshot、
input_manifest_ref 和未完成窗口分页入口；execution_snapshot 只对领到任务的 Worker 返回，含密钥引用、
批准的网络约束、Prompt 正文和实际执行参数。管理 Profile 的变更不覆盖此快照。

## 6. 固定输入、自动分窗与物料化

### 6.1 输入清单

`input_manifest` 文件 schema_version=1，含 task_id、source_ref、selection、label_snapshot_ref、
qc_bindings、files 和 windows。files 每项为 `{path,blob_id,size_bytes,sha256,modality,episode_id}`，
只能解析到固定源 Manifest 中的真实条目，包含选中视频、必要的时间/帧索引、状态/动作和固定任务指令。
冻结标签定义经 label_snapshot_ref 引用；基准标注和规则 QC 经 selection.target、qc_bindings 的固定引用读取，
不能把服务器生成的标签 Blob 冒充源 Manifest 文件。未选择的模态不得加入外发上下文。
源文件可比选择范围更长，调用输入必须裁剪。
input_manifest_ref 指向服务端生成且受保护的小型 Blob；保存方式及摘要按 §3.1，不加入末尾换行。

window_id=`SHA256(JCS({task_id,episode_id,start_us,end_us}))` 的前 32 个 hex；
按 Episode 数值索引、start_us 顺序运行。对选择区间 `[a,b)`，令 L=window_us、S=L-overlap_us，
第 n 窗从 a+n*S 开始、在 min(a+n*S+L,b) 结束；当前窗到达 b 即停止，不再添加完全被覆盖的尾窗。
窗口计划由创建时服务端生成。示例 `[0,25000000)`，L=10秒、overlap=1秒，得到 `[0,10)`、`[9,19)`、`[18,25)` 秒。
超过 Profile 的集数、总窗数或最少调用预算时，在创建前拒绝，不先入队再静默截断。

### 6.2 图像、信号与时间映射

1. 使用源帧时间戳数组定位窗口内帧，禁止 `index/fps` 重建。每路相机以窗口起点+n*sample_period_us
   为采样栅格，选取窗口内距离栅格最近的真实帧；等距取较早帧，同一真实帧仅发送一次。
2. 相机按 camera_key 字典序、帧按真实时间/索引排序；存在于源数据且 Profile 选择的相机均发送。
   保存 camera_key、source_frame_index、source_time_us。无帧、无时基或声明存在但无法读取的相机记输入失败，
   不用黑帧、上一帧或其它视角补位；源数据本来缺失的视角保留缺口，按 Profile 选中模态的必需约束拒绝。
3. 解码后等比例缩至 max_image_edge（不放大），RGB、JPEG、无 EXIF。固定 extractor=`ai-materializer@1.0.0`，
   记录解码器/编码器实际版本和生成字节 SHA-256；重试优先复用已 checkpoint 的同一 JPEG 字节，不能仅凭参数假定字节一致。
4. STATE/ACTION 仅在选择且获批准时输入。按采样栅格匹配各自时间序列最近记录、等距取较早记录；
   偏差超过 state_max_offset_us 为 null 并给 gap，不保持旧值、不插值；保留 signed offset、实际时间、
   单位、列映射、信号来源/新鲜度。未知反馈来源不能标为真实反馈；ACTION 与 STATE 不相互替代。
   每路信号去重后最多 max_state_rows；超限拒绝该窗口，不无提示删行。
5. 文本只包含固定任务指令、已授权标签、选择模态及其缺口、时间/证据映射；QC 另含该 submission 的事件和规则引用。
   不发送整个目录、完整原始文件或其它 Episode 的内容。

每图和信号片段建立 evidence_id（32hex）及 SHA-256。`materialization.json` 保存输入清单摘要、窗口、
提取器版本、源帧/信号 locator、生成文件清单、缺口、实际采样数和请求体字节摘要；它引用已生成文件，
生成文件不反向引用此清单摘要，避免循环。完整字段由 Schema 的 materialization 定义；
清单包含 schema_version、task_id、input_manifest_digest、window、extractor_version、codec_versions、files、gaps、
request_digest、encoded_payload_bytes、frame_count 和 state_row_count。每个文件包含 evidence_id、path、blob_id、
size_bytes、sha256、modality、source_ref、source_path、source_sha256、locator；locator 的 kind 为 frame、signal 或 text，
分别记录源帧索引/时间、匹配栅格/实际信号索引/有符号偏差/单位/来源/新鲜度，或固定文本路径。
每个 signal 文件对应一条去重后的真实记录，包含完整列映射；state_row_count 是 STATE/ACTION 真实记录总数。
匹配失败的信号仅进入 gaps，不生成虚假证据；请求上下文按栅格保留 null+gap。
codec_versions 是具名组件及实际版本列表，gaps 是带 source_path、grid_time_us、reason 的列表。
物料化文件经任务授权上传为 committed Blob，
`begin-call` 前服务端读取并验证清单、预算、源引用和上传字节摘要，记录 materialization_blob_id。
该检查证明文件和声明的一致性，不能独立证明 Worker 提取算法正确；提取器正确性通过固定样本验收。

JPEG data URL 为 `data:image/jpeg;base64,<base64>`。payload 限制按最终 HTTP JSON 编码后的实际字节计算，
包含 base64 膨胀；单路帧缺失、图数、请求/响应字节超限均显式失败，不自动更改已冻结采样参数。

## 7. 两种模型协议与解析

### 7.1 固定请求映射

base_url 是保留服务前缀的根，例如 `https://model.example.invalid/v1`；适配器只追加固定后缀，
不能再自动补一个 `/v1`。Responses 后缀 `/responses`；Chat Completions 后缀 `/chat/completions`。
都发送 `Authorization: Bearer <env value>`、JSON、`stream=false`、`store=false`，不设置 tools、
previous_response_id、conversation、background，也不传平台会话或用户任意 header。

| 概念 | Responses | Chat Completions |
|---|---|---|
| 系统指令 | `instructions` | `messages[0]={role:"system",content:...}` |
| 用户输入 | `input=[{role:"user",content:[...]}]` | `messages[1]={role:"user",content:[...]}` |
| 文本 part | `{type:"input_text",text:...}` | `{type:"text",text:...}` |
| 图像 part | `{type:"input_image",image_url:<data URL>,detail:"low"}` | `{type:"image_url",image_url:{url:<data URL>,detail:"low"}}` |
| 输出 token | `max_output_tokens` | Profile 显式选择 max_completion_tokens 或 max_tokens，只发送其一 |
| JSON Schema | `text.format={type:"json_schema",name,strict:true,schema}` | `response_format={type:"json_schema",json_schema:{name,strict:true,schema}}` |
| JSON 对象 | `text.format={type:"json_object"}` | `response_format={type:"json_object"}` |
| Prompt JSON | 不发送 text.format | 不发送 response_format |

temperature 非 null 时发送，不支持该字段的模型由管理员设置 null，不在出错后自动删字段重试。
JSON 对象和 Prompt 模式均在系统指令中要求只输出单个 JSON 对象，不输出 Markdown。Schema 模式将
[契约](contracts/ai-v1.schema.json)中的 model_annotation/model_qc 展开为单个对象 Schema，固定该任务类型，
label_id 替换为冻结标签 ID 枚举、evidence_id 替换为本窗枚举；不得把整个 `$defs` 注册表作为模型输出 Schema。
所有对象 properties 全列入 required，nullable 显式联合 null，additionalProperties=false。
平台仍独立做全文校验，不因为服务声明 strict 就跳过。

### 7.2 读取响应

Responses 必须为 HTTP 2xx、`status=completed`、model 精确等于 expected_response_model；遍历 output 中
`type=message,role=assistant` 的 content，仅接收 `output_text`。恰好一个非空文本 part；refusal、
工具输出、多个文本消息、非空 incomplete_details 或非 completed 均不作为候选。
不能将 SDK 的 `output_text` 辅助属性当 HTTP 响应必有字段。

Chat 必须有恰好一个 choice，index=0、finish_reason=stop、message.role=assistant，content 为非空字符串，
无 refusal、tool_calls 或 function_call，model 精确匹配。usage 可缺失，统一记录 null，不能填 0。

解析只接受一个 JSON 对象及其前后空白，禁止去掉代码围栏、拼接多对象、补括号或借第二个模型修复。
拒绝重复键、非有限数、未知字段、上下文身份不符、非法标签/属性、越界时间和不属于本窗的 evidence_id。
任何一条非法则整窗 INVALID；不丢掉坏条目后假称整窗成功。合法空 items 是模型声明无候选，
同时保存检查模态和输入缺口，不能把无响应或解析失败转为空数组。

### 7.3 身份、错误和调用预算

保存实际 model、响应 id、请求/响应字节摘要、HTTP 状态、耗时、解析器=`ai-response@1.0.0`、
materialization 摘要、Profile/Prompt 引用、credential generation 和 provider usage 原字段的有限数子集。
provider_usage 为 null 或 `{input_tokens,output_tokens,total_tokens}`，缺失计数用 null；适配器映射
Responses input_tokens/output_tokens 与 Chat prompt_tokens/completion_tokens，不推算缺失值。
服务没有返回 weights/runtime 摘要时只保留登记声明和 identity_gaps，不宣称验证实际权重身份。

| 分类 | 窗口结果与自动行为 |
|---|---|
| 连接失败、超时、408、429、5xx | RETRYABLE；每窗每 attempt 最多三次 HTTP 调用 |
| 400/404/413/422、401/403、未知凭据、TLS/出口拒绝 | INVALID，明确配置/授权错误，不自动重试 |
| 非法/空响应、拒答、截断、Schema/身份/证据不符 | INVALID，不自动修复或切模式 |
| 应存在对象读不到/校验不符 | MISSING/INVALID，不换输入；平台临时 5xx 可按传输失败重试 |

同 attempt 第一次失败后等 1 秒，第二次失败后等 2 秒；429/503 有合法 Retry-After 时取 max(该值,上述值)，
最长 30 秒，超过者立即 RETRYABLE 交由后续 retry。等待期间继续心跳。达到 max_http_calls 后不再发送，
窗口 RETRYABLE、error_code=ai_budget_exceeded；换更大预算需新 Profile 和新任务。

`begin-call` 在发送前扣记一次预算，call_key 为 Worker 生成的 32hex；重复相同 call_key/request_digest
返回原授权，同 key 异内容冲突；同一 attempt/窗口每个 call_id 只发送一次。previous_call首次为null，重试时必填
`{call_id,error_code,http_status}`，记录前一次可重试失败；不接受INVALID类别触发重试。发送是否到达远端可能无法确定，
故不承诺模型调用恰好一次；可能重复计费。领取恢复不得重放不确定 call_id，而应申请新调用并计数。

## 8. 窗口输出、建议包和校验

模型输出 envelope 固定为 `{schema_version:1,task_kind,episode_id,window_id,items,limitations}`；limitations
为有限枚举数组：`SPARSE_FRAMES|OCCLUSION|STATE_UNKNOWN|ACTION_UNKNOWN|TIME_UNCERTAIN`，只能表示已输入数据的限制。
缺口和 limitations 分开保存，模型不能删除 Worker 记录的输入缺口。

标注 item 为 `{kind,start_us,end_us,attrs,evidence_ids,rationale,confidence,note}`，`label_id` 可省略
（2026-12-10：无预设标签时模型只输出自由文本 `note`，它就是该 clip 自己的标签；激活批准了标签时才出现
可选的 `label_id`，且必须取自该 kind 的冻结白名单；`note` 对每条 item 必填、非空、≤512 UTF-8 字节）。
kind 为 interval/point，attrs 固定 `{arm,object_id}`，值可 null，arm 为 left/right/both；
非空 object_id 满足既有属性约束。
QC item 为 `{category,severity,rule_id,start_us,end_us,evidence_ids,message,recommendation,confidence}`；
category 固定 `ANNOTATION_BOUNDARY|LABEL_SEMANTICS|VISUAL_QUALITY|SIGNAL_CONSISTENCY|INPUT_LIMITATION`，
severity 为 INFO/P1/P2/P3，rule_id 为已输入规则 ID 或 `AI:<category>`。confidence 为 `[0,1]` 有限数或 null，
不作阈值准入。evidence_ids 非空、唯一，只能取本窗真实输入 ID。

输出时间必须是原 Episode 绝对微秒，不能输出窗口相对秒数。start/end 同时 null 时，候选可展示但不可 ACCEPT，
人工 ADJUST 补齐才可导入；只空一个字段非法。有时间的区间必须起点<终点，点必须相等，且处于该窗/所选范围内。
QC 时间可同时 null 表示整窗问题。触碰窗口左右边界的标注置 edge_truncated=true；null 时间也置 true，
不证明事件完整。窗口重叠内的候选保留各自 ID，不去重或自动拼接；工作台供人选择、调整，禁止批量一键全采纳。

服务端为每条候选计算 suggestion_id/finding_id=`SHA256(JCS({task_id,window_id,ordinal,kind:task_kind}))`
前32hex，ordinal 从0开始，模型不得自造平台 ID。生成记录补充 task_id、window_id、episode_id、源/目标引用、
label_name 固定显示快照（标注）、evidence_refs、status=PROPOSED/ADVISORY 和 edge_truncated（标注）。
evidence_refs 为 `{evidence_id,path,sha256,source_ref,locator}`，locator 明确 camera_key/frame_index/time_us
或信号流/记录索引；路径属于建议包，源文件引用固定包版本。状态变更为单独事实，不改这些 JSONL 原字节。

每个成功窗口封装一个独立不可变结果包，不等整任务成功；路径固定：

```text
ai/task.json                        # 此窗口的任务/输入/执行/响应摘要及输入缺口
ai/materialization.json             # 固定物料化清单
ai/annotation_suggestions.jsonl      # ANNOTATION_CANDIDATE，合法空列表生成空文件
ai/qc_findings.jsonl                 # QC_ADVISORY；两种 JSONL 只生成对应的一种
ai/evidence.jsonl                   # 每个已发送证据的 locator、SHA-256 和来源
ai/evidence/<evidence_id>.jpg        # 图像
ai/evidence/<evidence_id>.json       # 状态/动作/文本证据，和 jpg 二选一
manifest.json
checksums.sha256
```

manifest.files 排除 manifest/checksums 自身；checksums 覆盖 manifest 和全部业务文件，排除自身。
平台包 manifest_digest 保持现有算法，不能替换成 manifest.json 文件哈希。ai/task.json 不引用自身输出包摘要。
根 task 的 results API 聚合固定窗口包引用，不反复覆写一个“总结果包”。部分成功只表示哪些窗口已可读取。
输入信号和 Prompt 不得附带敏感目录或密钥；ai/task.json 只保存 Prompt 引用和摘要。

`window_result={attempt,lease_token,outcome,call_id,materialization_blob_id,output_blob_id,
response_metadata,error_code}`。SUCCEEDED 时三个 Blob/metadata/call_id 均必填且非 null，output_blob_id
是解析后模型 envelope 的 UTF-8 JSON（不是原始 HTTP 响应）；失败允许未发生项为 null，error_code 必须非空。
模型实际请求/响应摘要保存在 response_metadata；call_id 必须是当前窗口本 attempt 的 begin-call 记录。

结果接收顺序：请求层读取 committed Blob → 校验摘要/Schema/上下文/上传所有权/引用闭包 → 生成规范化
JSONL 和包文件 Blob → 把确定内容、引用、ID、时间、限额、授权摘要交给 Raft → apply 再核验 lease/attempt、
源可用性、开关、窗口状态和记录摘要，原子发布受控建议包、写 checkpoint、引用保护、审计及幂等结果。
apply 不读本地文件、网络、时钟或环境；校验到提交间删除或授权撤销不能被绕过。候选上限500条、
生成 JSONL 2 MiB、物料化清单1 MiB、每个封包索引256 KiB；证据正文走 Blob，不塞进 Raft。
生成阶段中断留下未引用 Blob/草稿包，按既有未提交上传/版本保留策略回收，不视为成功窗口。

## 9. 任务与执行状态机

### 9.1 窗口和聚合

窗口状态为 PENDING、RUNNING、SUCCEEDED、RETRYABLE、INVALID、MISSING、CANCELED、CONFLICT。
claim 后按计划串行执行未完成窗；begin-call 将 PENDING/已选 RETRYABLE 置 RUNNING；无模型调用的
物料化失败可以直接从 PENDING 回报 MISSING/INVALID。结果提交后窗口在本 attempt 内终止，不能再次调用。
每个 attempt 对同窗最多3个 begin-call；前次 RETRYABLE 响应尚在 Worker 本地时允许再次 begin-call，
最终窗口回报只提交一次。其 call history 保存每次 HTTP 分类，不把一次429当整窗已结束。

| 触发 | 原任务状态 | 新状态/动作 |
|---|---|---|
| 创建 | 无 | QUEUED，attempt=0，所有窗口PENDING |
| claim | QUEUED | RUNNING，attempt+1，生成新lease，started_at首次设置 |
| complete | RUNNING且无PENDING/RUNNING窗 | 全成功→SUCCEEDED；有成功和失败→PARTIAL；无成功→FAILED |
| fail | RUNNING | 保留成功；未完成项转RETRYABLE或INVALID；有成功→PARTIAL，否则FAILED |
| retry | PARTIAL/FAILED | 有RETRYABLE、attempt<max_attempts且仍有调用预算→QUEUED；仅这些窗改PENDING |
| cancel | QUEUED | CANCELED，未完成窗CANCELED |
| cancel | RUNNING | 保持RUNNING，cancel_requested=true；拒绝新begin-call/成功回报 |
| Worker收到取消后fail或维护回收 | RUNNING且cancel_requested | CANCELED，未完成窗CANCELED |
| 租约到期 | RUNNING | 有余量→QUEUED，未完成窗PENDING；否则按成功数PARTIAL/FAILED |

SUCCEEDED/CANCELED 不允许 retry；INVALID/MISSING/CONFLICT 需修正配置/输入后新建任务。
自动执行尝试与显式 retry 共用创建时冻结的 max_attempts（配置值1..3），重试不清空 calls_used。达到时间/预算后不无限“人工接管重排”。
任务 SUCCEEDED 意味全部窗口结构化执行成功，不表示标注正确、人工已采纳或 QC 合格。
任何未处理窗口都不能算失败后悄悄 complete。window_counts 由状态机维护，不能从截断列表算。

### 9.2 租约、恢复和结果冲突

租约600秒；返回 lease_expires_ms/server_now_ms，Worker 用差值及本机单调钟估算剩余时间，约1/3周期心跳。
连续3次心跳失败或进入剩余期限安全余量（min(5秒,租约/3)）时停止新调用/上传回报；不使用本机墙钟减服务端时间。
维护循环每10秒扫描有限批次，恢复命令带扫描观察的 attempt、lease_digest、lease_expires_ms；apply CAS 后
才回收。旧扫描不能覆盖已续租任务。Worker重启/切主恢复从已提交 checkpoint 继续，不重算成功输出。

窗口唯一键为 task/window；同一已成功输出摘要重报返回原 result_ref，不重复发布；同身份异输出返回
409 ai_result_conflict，并追加冲突历史但保留原成功窗口，不把原状态降成失败。
旧 attempt/过期 token 不具备新写入权，返回 ai_lease_conflict；其有效调用引用若存在，服务端只追加
`LATE_RESULT_REJECTED` 的非敏感摘要审计，不读取或发布新结果。未知伪造令牌不留下任意审计正文。

取消、停用和完成按 Raft 日志先后裁决：取消/停用先提交则后到成功结果不发布；成功窗口先提交则保留证据，
取消不能删除既有事实。CANCELED 任务的已有窗口只读，禁止新导入/确认；已正式采纳的标注/审核事实不撤销。
Profile或能力关闭等效设置 stop_reason（不是改冻结参数），阻止新调用；维护在30秒内使在途任务收束，
Worker心跳返回停止原因。关闭后的人工标注和规则QC继续可用，已有正式采纳仍可追溯。

## 10. 人工导入、拒绝与正式采纳

### 10.1 接口和基准

| 方法和路径 | 请求/响应 |
|---|---|
| POST `/v1/packages/{p}/annotation/episodes/{e}/ai-import` | `draft_import` → 200 `{draft_revision,events,ai_sources,imported_ids}` |
| POST `/v1/ai-tasks/{id}/suggestions/{sid}/reject` | `{expected_revision,reason}` → 200 追加处理记录；不改草稿 |
| GET `/v1/packages/{p}/annotation/episodes/{e}/ai-adoptions` | 通用分页 → 导入、撤销、正式采纳、拒绝的事实记录 |

导入请求必须有有效标注 purpose 租约和 expected_draft_revision；source_package_id 必须等于 p，
episode_id 必须等于 e；选择一个任务的一批 suggestions，1..100条，动作分别为 ACCEPT/ADJUST。
任务可 RUNNING（已有成功窗）、PARTIAL 或 SUCCEEDED；必须全批来自已持久化成功窗口，不能导入
本地模型响应或CANCELED任务。每条带 suggestion_id；ADJUST 另带正式事件字段（不含event_id）和reason。
ACCEPT 不接受覆盖字段且必须有完整合法时间。edge_truncated=true 时还须 edge_confirmed=true、reason非空；
这表示人已核对边界，不把模型窗口边缘自动当完整事件。reason上限512 UTF-8字节。

服务端核对目标基准：本集当前 submission_id/annotation_digest 和任务 target 相同、源 raw mapping/时间轴
仍相同、标签引用仍有效。label_revision 改变时重新逐个比对引用标签的 ID/含义/active/属性Schema；
仅颜色或别的标签改变不失效，相关语义变化则 ai_stale。同包另一集新提交或包头变更本身不失效。
源固定版本已删除/不可读、目标本集已提交新标注、相关ontology变化或输入映射改变，均拒绝并记录 STALE 原因。

每条正式 event_id=`SHA256(JCS({project_id,package_id,episode_id,suggestion_id}))` 的前32hex。
导入只追加，不替换人工事件；生成 ID 与既有不同内容事件冲突整批409。幂等检查、租约、草稿CAS、限额和
事件校验后，草稿事件、ai_sources侧记录、导入审计在同次写入中完成；任一失败整批不写。
响应events是合并后完整草稿（仍受原草稿1MiB/500事件等现有限额），前端不得只显示本次候选覆盖旧events。
同suggestion已在草稿中同内容导入返回已有映射；异内容要求先在草稿编辑，不允许重复导入覆盖。

### 10.2 草稿来源与提交事务

不扩展正式事件白名单存放 AI 字段。新增独立 ai_sources 映射：event_id → `{task_id,window_id,suggestion_id,
result_ref,source_event_digest,imported_event_digest,import_action,reason,edge_confirmed,baseline_target}`。
映射不包含完整 Prompt；服务端生成，客户端不能在普通draft PUT中伪造来源。

原 claim/draft GET 响应在能力启用时增量返回 ai_sources；原 PUT draft 增量接受可选
`ai_edit_reasons={event_id:reason}`。服务端按稳定event_id保留映射，对事件内容改动保存理由；
客户端修改有AI来源的事件时没有理由，允许保存草稿但标为 reason_required，提交返回422 ai_invalid_result。
事件删除时移除活动映射并追加 REMOVED；撤销恢复相同event_id且来源基准仍有效时恢复原映射。
映射/墓碑随草稿保存，浏览器撤销栈不是唯一依据；正常重命名为新event_id视为删除旧事件和新增人工事件。

正式 submit 不接受客户端自报“已经采纳”；服务端以实际提交事件与映射计算：内容等于原候选且未调整为
ACCEPT，否则为ADJUST并要求理由。digest覆盖kind/label_id/start_us/end_us/attrs/note；AI原候选note
由rationale截取至现有备注上限之前需人工确认，首版统一初始化note为空，rationale单独展示。
模型 attrs 中 null 成员在导入时省略，正式事件 attrs 为仅含非空属性的对象（可为空）；
计算 source_event_digest、imported_event_digest 及最终 ACCEPT/ADJUST 比较时使用同一归一化。
既有事件 attrs 缺省或 null 也按空对象参与比较，避免仅因表示方式不同误记 ADJUST。
当次提交仅对仍存在的来源事件创建采纳事实，已删除的候选不算已采纳。

同一个cv=12 submit（未来 AI 扩展路径）在apply内原子执行：原有发布/草稿清理/规则QC入队 + 验证AI基准 + 写正式采纳记录
`{adoption_id,suggestion_id,event_id,submission_id,annotation_version,old/new_annotation_digest,
action,reason,actor_id,recorded_at,result_ref}` + 正式证据pin。不得先发布标注再补写来源。
重复同键提交返回原事实；失败保留草稿、来源及本地未保存内容，不新增QC轮次。导入十条再统一提交一次，
只产生一次标注提交和一轮规则QC。

reject 是候选人工处理动作，需annotation.edit但不需占用标注租约，不清理已导入草稿；已有活动导入时返回
409 ai_invalid_state，须先删除草稿来源事件。处理记录revision从1起，未处理时expected_revision=0；
reject后同一候选不再导入，用户需新建任务。正常新标注不会静默撤销旧采纳或已冻结训练清单。

## 11. AI QC finding 确认与现有审核

AI finding 按本集 submission/round 进入现有审核详情的“AI补充证据”区，不创建另一套质量状态。
排序按未处理优先、P1/P2/P3/INFO、时间（null最后）、finding_id；规则问题和AI问题分区展示。
AI QC未完成、失败或没有被启用都不阻塞现有人工审核，但界面必须显示未完成/未执行状态。

`POST /v1/quality/packages/{p}/episodes/{e}/ai-findings/{fid}/acknowledge` 请求
`{lease_token,expected_revision,round,ack_expected_revision,decision,reason}`；
expected_revision是当前workflow修订，ack_expected_revision为该finding处理头，首次0；
decision=`CONFIRMED|FALSE_POSITIVE|NEEDS_CONFIRMATION`；reason必填≤512 UTF-8字节。
响应201 `{ack_id,finding_id,ack_revision,workflow_revision,recorded_at}`。GET同路径返回处理历史分页。

请求要求审核purpose租约、quality.review、任务及finding可见、当前submission/round/annotation_digest/qc_ref
全部匹配；错误整次拒绝。确认命令在同一apply内追加ack并增加workflow revision，但不改变state、
machine_decision或既有人工review。旧处理记录不可覆盖，改判断用新ack_revision和新理由。

现有 `actions/review` 请求新增可选 `ai_ack_refs=[{finding_id,ack_id,ack_revision}]`（最多100条）；
服务端解析为当前round、有效ack和不可变建议包引用，与人工review在同次事务写入并pin证据。
空数组表示本次未以AI证据为依据，不冒称完成AI复核。AI建议只在人工review明确引用后成为审核依据；
单独ack不形成APPROVED，不绕过机器REJECT、返工回应、训练信息或任何现有准入条件。

新round使旧finding只读/STALE，不能确认或引用进当前review。同round已完成审核时晚到finding保留在历史
视图，不自动重开、撤回APPROVED或停用训练清单；发现实际质量问题由审核人按既有质量问题处理流程发起。
若输出到达时submission/round已变化，窗口可保留结构化结果，但标记availability=STALE，禁止采纳。

### 11.1 规则 QC 问题集合的审核口径（与 AI finding 无关，仅约定计数）

现有规则 QC（schema=2 `annotated_multimodal_v1`）的问题集合有**三个互不替代的计数**，
任何接口、页面或指标不得混用或用同名字段表达两种口径：

| 符号 | 字段 | 口径 |
|---|---|---|
| P | 报告内联 `issues[]` 长度 = 流转 `issue_summary.count` | 送人工审核的条目数；分页 `total` 口径 |
| M | `issue_summary.must_handle_count` | P 中 `must_handle != false` 的条目数；审核上限门控 |
| R | `issues_ref.count` = Σ part.count | 合并前原始明细条数；仅明细查看与审计 |

- **5000 上限只作用于 M**（合并后的需处理审核项数）：原始 6000 条问题若合并成少量审核项则
  正常接收；只有合并后仍 >5000 且无法继续合并时才拒绝，流转进入 `NEEDS_CONFIRMATION`，
  错误码 `quality_issues_exceed_review_limit`，`retry`/`restore` 返回 409
  `quality_issue_set_not_retryable` 且不暴露可重试动作。原始明细 R 只受附件预算
  （单片 300 条或 1 MiB、单文件 ≤4 MiB、合计 ≤16 MiB），不另设 5000 阈值。
- **合并报告**（`issues_merged=true`）：内联必须是**非空合并投影** + `issues_ref` 原始明细 +
  标记一致，三者同时成立；`merged_count` 是投影覆盖的审核项成员数（≥2），吸收量是
  `Σ(merged_count − 1)`，恒等式为 `Σ merged_count = issues_ref.count`；投影的
  `must_handle`/`hard_reject`/`training_impact`/`acceptable_limitation` 取分组内最严，
  `evidence_ids` 为稳定并集。明细逐条按内联同口径校验并参与硬拒绝/需处理/结论推导，
  **投影不得隐藏明细中的硬拒绝或需处理问题**。服务端从明细复算期望投影并逐位比对，同时用
  明细重建正文再完整核验一次（两份结论分开验证，不双计）。
- **超内联上限问题的人工接受**：`accepted_limitation` 可用于未内联的 P 中条目，事实由 Leader
  从当前报告读取后冻结进命令，apply 只读冻结事实、不回读报告。
- **问题编号**：`issue_id = sha256(report_sha256 + "/" + rule|event_id|stream|window_us + "/" + n)`
  取前 24 位，`n` 为 `issueIdFor` 调用方传入的数组位置，三条路径必须传同一列表的位置：非合并
  报告（含分块）取拼接后序号，合并报告统一取**内联投影下标**。核验、分页与冻结事实必须
  **同源**调用同一函数；自写第二套公式或跨列表混用下标是缺陷，必须修复，不作为兼容路径。
  现有编号缺口是窗口数组没有单独编码（`scalarText(window_us)` 为空的数组形状窗口只靠 `n`
  区分）：为兼容已落盘编号本轮**暂不迁移**，属待评估的兼容性欠账，不视作设计上不可消除。
- 详细附件与分块规则见 [问题分块契约](ai-annotation-qc-issues-chunking.md) 与
  [证据契约 §7](ai-annotation-qc-evidence-contract.md#7-流转投影与问题字段评审修复)。

> 状态：本节是契约要求。合并投影复算与明细二次完整校验已落地；`issue_id` 由
> `workflow::issueIdFor` 生成，核验、分页与 Leader 冻结在合并报告上都按内联投影取 `n`。
> **新代次清理旧失败事实（`error`/`error_code`/`quality_issue_set_not_retryable`）尚未实现**。
> “已落地”只表示代码存在，未取得测试证据前不视为通过验收。代码核对时点见
> [实施状态](ai-annotation-qc-p1-p2-implementation-status.md#代码核对快照)。

## 12. 页面、客户端和可执行动作

| 页面/入口 | 数据与操作 |
|---|---|
| 管理设置 → AI服务 | 管理端点批准、Profile/Prompt修订、Worker登记和检查结果；密钥只填引用；停用需理由 |
| 数据包详情/标注工作台 → 生成AI候选 | READY/权限/能力均满足才显示；选择Profile、集和时间范围，展示输入模态、公网/内网地址及预算后创建 |
| 审核工作台 → AI辅助检查 | 固定当前submission/round/qc_ref，显式创建；没有当前有效规则QC时给出原因 |
| AI任务中心 `/ai-tasks` | 按项目分页、单任务轮询、窗口进度、失败原因、部分结果、取消/重试；不以HTTP 2xx显示“标注已完成” |
| 标注工作台 → AI候选栏 | 与人工事件分轨，只读证据；逐条接受/调整/拒绝，批量导入最多100条，禁用默认全选；导入后显示“已加入草稿，尚未提交” |
| 审核工作台 → AI补充证据 | 模型/Profile/输入/局限、独立finding列表、确认/误报/待确认；提交审核时选择实际采用的ack引用 |

能力关闭时隐藏新建/执行/新导入操作，保留历史来源只读；Profile停用的旧成功候选可在能力仍启用且基准有效时采纳。
普通草稿保存和统一提交即使AI能力关闭也必须继续保留并处理已有ai_sources；不能借开关丢失来源或阻断人工路径。

页面从GET响应的 `actions` 读取可执行动作：任务对象额外返回 `{cancel,retry}` 布尔及拒绝原因；
候选额外返回 `{import,reject,stale_reason}`；finding返回 `{acknowledge,reference_in_review,stale_reason}`。
这些是按请求用户计算的投影视图，不存入不可变输出包。Schema中的task记录不包含投影，HTTP包装为
`{task,actions}`；创建、详情、cancel/retry/complete/fail同样使用此包装；Worker claim里的task为原记录。

所有写操作提交期间冻结重复按钮，同一动作响应丢失复用原key；409保留本地草稿，读取新revision后由人处理冲突，
不自动覆盖或自动重复创建。草稿自动保存与ai-import共用队列，先flush已确认保存内容，再带最新revision导入；
返回后以完整events/ai_sources更新工作台。导入错误不清空既有输入，草稿未保存时不得直接切换候选来源任务。

任务中心3秒轮询活动详情，离开/终态停止；窗口/结果按需分页。切换项目、包、集、round、Profile修订或注销
递增请求代际，取消旧请求并丢弃迟到响应；旧媒体/曲线不覆盖当前集。后端state/revision为事实源，
浏览器缓存不保存唯一采纳记录。没有结果、加载失败、执行失败、合法空候选、局限和STALE分别显示。

## 13. 引擎、命令、索引与事务清单

### 13.1 接口与组件

在StorageEngine门面增加 `IAiStore`，两种后端均实现相同HTTP/错误语义；方法按下表命名。
Gateway/Service只调用门面，不自行读RocksDB；共享校验器负责JSON、输入计划、模型归一化和摘要，
Worker适配器实现responses/chat_completions两分支并共用materializer/validator；不复用converter任务身份。

| 方法组 | 门面方法（参数由对应Schema承载） |
|---|---|
| 配置 | aiCapability、writeAiEndpoint、writeAiProfile、writeAiPrompt、registerAiWorker、setAiFeatures、get/listAiConfiguration |
| 检查 | createAiProfileCheck、claimAiProfileCheck、completeAiProfileCheck、getAiProfileCheck |
| 任务 | createAiTask、getAiTask、listAiTasks、listAiWindows、listAiResults、listAiHistory |
| 执行 | claimAiTask、heartbeatAiTask、beginAiCall、recordAiWindowResult、completeAiTask、failAiTask、cancelAiTask、retryAiTask |
| 人工 | importAiSuggestions、rejectAiSuggestion、listAiAdoptions、acknowledgeAiFinding、listAiFindingAcks |
| 生命周期 | recoverAiLeases、purgeAiTask；现有draft/submit/review扩展调用相同来源校验器 |

方法统一参数含 `RequestAuthorization`（从真实会话构造）、project_id、资源ID、请求Json和幂等键；
GET不需幂等键。输入/输出沿用EngineResult，不在接口层引入另一套数据库或任务服务。

### 13.2 复制记录

逻辑键布局（前缀是新命名空间，id编码保持既有keycodec分隔/转义规则）：

| 前缀 | 内容 |
|---|---|
| `ai/feature` | 全局能力revision及开关 |
| `ai/endpoint/<id>/<revision>`、`ai/profile/<id>/<revision>`、`ai/prompt/<id>/<revision>` | 不可变配置；各有head键，旧版本不原地回写 |
| `ai/worker/<id>`、`ai/check/<id>` | Worker登记与检查状态/租约 |
| `ai/task/<project>/<id>` | 当前任务汇总、调用计数、租约digest |
| `ai/window/<project>/<task>/<window>` | 窗口计划、当前状态、checkpoint与result_ref |
| `ai/attempt/<project>/<task>/<attempt>`、`ai/call/<project>/<task>/<call>` | 执行代际、调用授权与结果摘要 |
| `ai/history/<project>/<task>/<seq>` | 单任务递增序号的追加审计 |
| `ai/draft-source/<project>/<package>/<episode>` | 活动草稿来源与移除墓碑 |
| `ai/adoption/<project>/<package>/<episode>/<id>`、`ai/finding-ack/<project>/<finding>/<revision>` | 正式采纳和人工证据确认 |
| `ai/pin/<project>/<package>/<version>` | 有限引用集合，不用裸布尔；标明task/adoption/review引用者 |
| `ai/index/<project>/<kind>/<created_ms>/<id>` | 任务创建序、状态/源包及候选查询索引 |

所有元数据随MetaState快照保存；物料化和输出正文在已有ChunkStore。记录主键、索引、汇总、pins和幂等结果
随同一WriteBatch更新；删除路径和GC必须同时检查AI pin及现有训练引用闭包。读取证据仍通过固定版本公开API。

### 13.3 命令版本与原子性

**当前源码事实（以 `include/engine/command.h` 为准，不得回改）**：`kCurrentCommandVersion=11`
（本节点最高可理解版本），QC 族固定 cv=10（`kQualityProjectConfigCommandVersion` /
`kQualitySubmissionCommandVersion` / `kClaimConversionCapabilityCommandVersion` 均为 10，
安全语义阈值仍为 9），血缘固定 `kLineageCommandVersion=11`。旧 op 的最低版本不因最高版本
升高而抬高。

本设计**只预留** `kAiCommandVersion=12`：AI 相关 op 尚未实现，代码常量、登记表与 apply 分支
均不存在，因此 12 不计入当前节点能力，混跑门控不得按 11 或 10 放行 AI 写入。预留号一旦落地
即固定为 12，不再重编号；若与届时实际落盘版本冲突，以当时代码为准并另行裁决，不得回改已
落盘的 10/11。

新增op：`ai_admin`、`ai_task_create`、`ai_task_lease`、`ai_window_call`、`ai_window_result`、
`ai_task_action`、`ai_suggestion_action`、`ai_finding_ack`、`ai_maintenance`，以及带来源事务的
`save_annotation_draft_ai`、`submit_annotation_episode_ai`、`quality_review_ai`，最低版本均为
12；每个通用op内action由固定路由表映射，禁止客户端直接提交任意op/action。旧op最低版本不抬高，
不用最高版本常量替换历史版本。

开启前要求所有voter/learner明确支持12；旧、未知、离线未确认成员一律503 cluster_version_too_old。
写入新命令后禁止降级旧二进制。AI功能默认关闭，旧数据不自动补候选或审核来源。
无AI来源的现有draft/submit/review保持原命令；带来源或ai_ack_refs时显式走cv=12，不能落回旧路径丢字段。

必须独立回归以下原子边界：创建任务+计划+source pin；claim+attempt+lease；begin-call+预算；
窗口包发布+checkpoint+pin；草稿合并+来源；正式提交+QC入队+采纳记录；review+AI引用；
purge+引用释放。对象读取与生成在Leader提交前完成，apply只校验确定数据及复制状态。
服务端分配时间、随机ID并写入命令，apply不得读取各节点本地配置。

## 14. 生命周期、运维与发布门槛

### 14.1 保留与清理

- 运行任务pin输入版本；成功窗口pin输入、物料化及建议包。终态未采纳任务默认保留90天，从completed_at起算；
  不自动删除业务事实。`POST /v1/admin/ai-tasks/{id}/purge` 请求 `{expected_revision,reason}`，管理员显式触发。
- 任务非终态、未满90天、仍被草稿来源/正式采纳/人工review引用时，purge返回409 ai_invalid_state。
  可删除任务及未用结果索引后，保留轻量墓碑 `{task_id,input_digest,result_digests,purged_at,reason}` 和正式审计。
  释放该task独占pins；现有版本删除/Blob GC随后按原策略执行，不由purge直接删共享Blob。
- 草稿来源在草稿存在期间保护证据；删除来源事件释放活动pin，但移除审计只留身份/摘要，不无限pin正文。
  正式adoption或review引用永久保护版本，直到现有业务证据被管理员依法定保留策略整体清除；首版不提供
  单独删除adoption/review证据接口。正常新标注不解除历史引用。
- 临时上传沿用现有超时清理；未封包孤儿物料化在终态后7天可由维护清理其任务授权，不越过committed引用闭包。
  Profile/Prompt/端点历史和批准审计不物理删除，只能停用。
- 原始模型HTTP正文不长期保留；结构化建议包按项目读权限读取。日志仅含ID、code、摘要、数值用量和耗时。

### 14.2 配置、指标和部署

新增服务端配置默认：`AI_LEASE_SECONDS=600`、`AI_MAX_ATTEMPTS=3`（可配置1..3） 、`AI_TASK_RETENTION_DAYS=90`、
`AI_MAX_QUEUED_TASKS_PER_PROJECT=100`、`AI_PROFILE_CHECK_MAX_AGE_SECONDS=86400`；
启动时解析为有效配置，影响复制裁决的值随命令固化。Profile预算仍显式必填；排队数达到上限创建返回429。
Worker配置平台程序会话、env密钥及 `SP_AI_CREDENTIAL_GENERATION`（非秘密部署版本，必填）。
Worker领取时带credential generation，check记录同值；执行前确认当前generation有同revision成功check，
轮换后必须重新check，不将旧check当新凭据可用证据。

指标至少包括 `sp_ai_tasks_total{kind,state}`（状态变化事件计数，不作当前库存）、
`sp_ai_model_calls_total{protocol,outcome}`、`sp_ai_model_call_duration_seconds`、
`sp_ai_lease_recovery_total`、`sp_ai_result_rejected_total{reason}`、`sp_ai_adoptions_total{action}`；
不以task/episode/profile_id为高基数标签。结构化审计event固定为task_created/claimed/call_authorized/
window_recorded/lease_recovered/result_rejected/suggestion_imported/adopted/finding_acknowledged/task_purged。

发布顺序：备份→部署支持cv12的全部服务端（含已落盘的 QC cv=10 与血缘 cv=11 能力）→部署双协议Worker与Web→管理员登记端点/Prompt/Profile/Worker→
合成check→启用所需能力→小范围人工任务→按验收矩阵签收。关闭能力不删除历史证据，不破坏人工路径。
实际模型的上下文、图片数量/大小、超时、速率和usage计数先以真实服务测量填入Profile；成本按供应商实际账单
或固定价格版本统计，usage未知则成本unknown，不从示例价格推算生产费用。

## 15. 开发顺序和验收矩阵

依赖顺序固定为：公共Schema/校验器及cv12门控 → 配置/批准/Prompt/检查 → 任务/租约/分窗/授权上传 →
双协议适配/窗口封包 → 草稿采纳事务 → finding与现有review衔接 → 页面 → 恢复/GC/真实服务验收。
不先制作一个允许直接发布的前端临时采纳接口。

下表为开发时必须实现的测试，不是本次文档编写已经执行的测试。每项记录输入/输出摘要、版本、执行时间、
操作者、命令、结果和证据位置；初始全部NOT_EXECUTED。测试层次C=契约、E=C++引擎/HTTP、W=Worker模拟服务、
B=浏览器真实后端、R=真实模型/数据、D=分布式恢复；模拟服务2xx不替代R。

| 场景ID | 输入/动作 | 必须观察到的结果 | 层次 |
|---|---|---|---|
| JA-AI-ANNOTATION-001 | 固定一集一窗、合法两条事件 | 只产候选；源包/标注/QC状态不变 | C/E/W |
| JA-AI-QC-001 | 当前submission/round的合法finding | advisory单独保存，不改机器三态 | C/E/W |
| JA-AI-TASK-002 | 相同创建key和body重放 | 同任务/计划/pin，原响应，计数不增加 | E |
| JA-AI-TASK-003 | 同key异内容；同窗口异输出 | 分别幂等冲突/结果冲突；原事实不覆盖 | C/E |
| JA-AI-TASK-004 | 两集三窗，一窗失败 | PARTIAL、逐窗原因、成功包可读；失败不冒充空候选 | E/W |
| JA-AI-SERVICE-005 | 408/429/5xx/超时与Retry-After | 有限重试、预算扣记、心跳继续；耗尽后明确失败 | W/E |
| JA-AI-SERVICE-006 | 围栏JSON、重复键、NaN、截断、拒答 | 整窗INVALID，不修复或切模式 | C/W |
| JA-AI-SERVICE-007 | 返回不同model或缺model/id | INVALID；权重未知另记gap，不能假称已核验 | C/W |
| JA-AI-CONFIG-008 | 运行中改Profile/Prompt修订 | 旧任务仍固定旧内容；新任务用新修订 | E/W |
| JA-AI-INPUT-009 | 缺文件、错误摘要、越权路径 | 调用前失败，不读取替代文件 | C/E/W |
| JA-AI-SECRET-010 | 响应/日志/审计/包全文检查 | 无密钥、令牌、原始敏感Prompt/错误正文 | C/W/B |
| JA-AI-REVIEW-011 | 导入10条、调整1条、删1条、统一提交 | 1次submit/1轮QC，9条正确来源；被删条不算采纳 | E/B |
| JA-AI-REVIEW-012 | finding确认后显式引用进review | ack/review各自可追溯；ack本身不APPROVED | E/B |
| JA-AI-STALE-013 | 本集新提交；另集新提交；相关标签改变 | 本集/相关语义变化拒绝；另集变化不误判过期 | E/B |
| JA-AI-TRAIN-014 | 建议包或仅ack申请训练 | 不作为正式准入证据；原训练闸门保持 | E/B |
| JA-AI-AUTH-015 | 跨项目、撤权、伪造worker/lease | 404/403/lease冲突；apply时撤权也拒绝 | E |
| JA-AI-FEATURE-016 | 关闭能力/停用Profile/撤销端点 | 不新调用/导入；已有草稿来源不丢，人工可提交 | E/B |
| JA-AI-FALLBACK-017 | 模型一直不可用 | 人工标注、规则QC、审核继续，AI显示未完成 | E/B |
| JA-AI-PROTOCOL-018 | 两协议×三模式，同一固定输出 | 请求字段正确、相同归一化结果；无隐式降级 | C/W |
| JA-AI-WINDOW-019 | 25秒集、10秒窗、1秒重叠 | 恰好3窗；原时间映射/同帧去重/边缘标记正确 | C/W |
| JA-AI-TIME-020 | 不均匀帧时间、状态偏差超阈值 | 不按FPS推算；状态null+gap；ACTION不冒充STATE | W/R |
| JA-AI-BUDGET-021 | base64后超限、图数/窗口数/调用数超限 | 明确拒绝，不暗删输入或无限重试 | C/E/W |
| JA-AI-LEASE-022 | 并发claim、续租与回收交错、旧attempt回报 | 一次有效领取；旧扫描/回报不覆盖当前状态 | E/D |
| JA-AI-CANCEL-023 | cancel与成功回报交换日志顺序 | 按提交顺序裁决；取消先到不发布，旧成功不删除 | E/D |
| JA-AI-RESUME-024 | 调用后断电、checkpoint后崩溃、切主 | 成功窗不重算；不确定调用计新预算；证据可读 | E/W/D |
| JA-AI-DRAFT-025 | 重复导入、自动保存竞态、撤销后刷新 | 事件不重复；CAS拒绝保留内容；来源持久恢复 | E/B |
| JA-AI-SUBMIT-026 | 来源写入处故障、submit响应丢失 | 发布/QC/来源全有或全无；重试不重复采纳 | E/D |
| JA-AI-ROUND-027 | QC晚到旧round/已完成review | 历史只读；不自动重开审核或撤回训练快照 | E/B |
| JA-AI-NETWORK-028 | 公网审批模态外发、DNS改私网、重定向 | 仅批准模态可出网；DNS/重定向绕过拒绝 | W/E |
| JA-AI-ROTATE-029 | env轮换、缺key、401、旧check | 不泄密；不自动重试；新generation需新check | W/E |
| JA-AI-PIN-030 | purge未满期/被采纳；删除输入/结果 | 拒绝；无引用且过期清理仅释放自身pin | E/D |
| JA-AI-UPGRADE-031 | 集群仍有cv9/10/11成员、混跑、关闭再开启 | 启用拒绝（AI 需全体明确支持 12）；QC cv=10 与血缘 cv=11 历史不得被误用旧命令或丢来源 | E/D |
| JA-AI-UI-032 | 切项目/集/round，旧请求迟到、409 | 不覆盖当前页面；本地未保存内容保留 | B |
| JA-AI-REAL-033 | 冻结真实数据、两协议实际可用服务 | 报告边界/标签误差、人工接受/调整/拒绝量、吞吐、限制、用量与成本；不预设合格准确率 | R |

## 16. 原实施前置项的闭合与证据边界

| v1.0前置项 | 本版开发依据 | 状态 |
|---|---|---|
| endpoint、请求体、多模态编码 | §4、§6–7、双协议六模式示例 | SPEC_FROZEN |
| Profile管理、页面权限、密钥轮换 | §2–4、§12、§14 | SPEC_FROZEN |
| 任务路径、错误码、租约、保留期 | §3、§5、§9、§14 | SPEC_FROZEN |
| submit/review导入边界 | §10–11、§13原子命令 | SPEC_FROZEN |
| finding队列、排序、过期 | §11–12 | SPEC_FROZEN |
| 响应校验、Prompt仓库、脱敏 | §3–4、§7–8、Schema/示例 | SPEC_FROZEN |
| 真实服务上下文、吞吐和成本 | §4必填预算、§14部署门槛、REAL-033测量记录 | 工程配置/验收流程已冻结；实际数值NOT_VERIFIED |

SPEC_FROZEN表示可开始按契约开发，不表示代码完成。配置预算是部署输入，不需要开发者猜测供应商能力；
真实模型效果与现场验收必须另行执行。Schema/示例检查属于文档契约校验，不能提升CAP-AI能力至CURRENT，
也不能代替C++、Worker、浏览器、分布式或真实模型验收。

## 17. 协议资料

2026-11-10核对的官方协议资料（仅用其wire语义，不承诺所有兼容服务支持所有字段）：

- [Responses创建接口](https://developers.openai.com/api/reference/resources/responses/methods/create)
- [Chat Completions创建接口](https://developers.openai.com/api/reference/resources/chat/subresources/completions/methods/create)
- [结构化输出与JSON模式](https://developers.openai.com/api/docs/guides/structured-outputs)

兼容服务不支持固定协议字段时，Profile check失败并说明原因；更换协议、输出模式或参数必须显式新修订。

## 18. 正式项目的分阶段启用门槛

**当前默认关闭。** 隔离回环演练已用真实录制和具名网关跑通标注候选、逐段 QC 与视频证据定位；
它不是正式应用的验收。后续单相机证据门拦住了一个「提起」误判，结论仅由真实回执重放确认，
不代表模型对其他动作、视角或录制也可靠。

首批只开放一个明确批准的项目、一个校准过的 Profile、图像输入、每任务一个窗口和一次外发。
标注仅产生建议，正式提交仍由人触发；AI QC 须单独验收、单独启用，且只能提供建议，不能改变规则 QC、
审核决定或训练准入。响应协议按 Profile 固定，不在 Chat Completions 与 Responses 之间自动切换。

正式分段 QC 使用独立的项目授权和命令版本，不复用标注的外发许可或隔离夹具闸门。可使用与标注相同的
R4 Chat 模型配置。审核台按不裁剪已提交段落的窗口逐次确认，Worker 自动领取并仅回传补充证据；尚未检查
的段落不算通过。本路径不包含历史草案中的 finding 确认接口或审核决定引用事务。

| 启用前必须提交的证据 | 通过标准 |
|---|---|
| 草稿与正式采纳 | 服务端从同项目合法结果解析来源；租约和 revision 校验、草稿与来源同批落盘。刷新、删除和恢复、编辑、提交、快照恢复均保留正确来源，历史记录不被改写，关闭外发后仍可继续人工操作。 |
| Worker 权限与外发 | 专用凭据不能列包、下载普通 Blob、发布、标注或管理；仅凭当前任务、同一会话与租约读取冻结文件。外发确认绑定端点、模型、版本、范围和预算；项目、配置、会话或授权代际变化后拒绝新许可。重放、超时不明或 Worker 重启不再外发。 |
| 真实应用验收 | 在独立数据目录与正式应用页面，用已获外发授权的录制实测。记录候选的人工接受、调整、拒绝，逐段记录支持、明显矛盾与证据不足。样本覆盖不同动作和视角；明确报告漏标、误报、误把证据不足判为支持，以及人工复核成本。单段演示不能替代。 |
| 版本与回滚 | §13 和历史示例的 `cv=12` 是旧设计占位，不能用作启用指令。新来源与生产执行写入须使用实际注册的版本，验证全体已提交成员、重放和快照兼容。回滚是关闭项目外发，不是用旧二进制打开已写入新记录的数据目录；关闭不删除历史来源，也不能收回已经发出的请求。 |
