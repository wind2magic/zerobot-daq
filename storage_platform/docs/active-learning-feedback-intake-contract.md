# 主动学习反馈只读检查接口（v1）

**范围：通过 StorageEngine 只读检查一个已发布、不可变的反馈原文件；不登记、不规划、不扩展血缘解析器。**

关联文档：[主动学习设计](active-learning-design.md) §2、§6、§8.2；
[数据闭环公共交换契约](data-loop-common-contract.md) §5；
[HTTP API](api.md)。

报告检查不等于接收登记。计划生成、库存、确认/交接和结果关联不在本接口范围内。
本接口不新增命令版本、Raft 写命令、数据库键、
解析器注册表、血缘记录类型、Web 页面或执行副作用。

## 1. 边界与不变量

该切片只回答一个问题：**给定当前项目内一个已发布包版本、一个固定文件路径和一个固定字节摘要，
平台能否只读读取并检查该反馈文件？** 它不回答反馈是否已登记、是否完整、是否可比、是否权威，
也不产生可规划名单。

- 只接受一个固定 `package_id` / `version` / `manifest_digest` / `path` / `sha256`；禁止 latest、
  目录遍历、前缀匹配、列表、批量、通配或任意本机路径。
- 项目取认证上下文；请求不得携带 `project_id` 覆盖。权限为 `data.read`。
- 文件必须是当前项目内该版本的 Manifest 条目，版本必须为 `PUBLISHED` 且未删除。
- 读取后重新计算实际字节 SHA-256，与请求和 Manifest 条目所指的已提交 Blob 摘要核对；若条目另有摘要，也必须一致。
- `independent_test` 永远保持原角色，不重分类为 validation/diagnostic；该切片最多给出
  `audit_only` 观察结果。
- 未知格式保留在既有包文件中；本接口只返回 `unsupported`，不迁移、不改写、不生成可信关联。
- 浮点指标只存在于原文件和只读响应的 `raw_metrics` 中；不进入整数计数、不字符串化、
  不写入血缘载荷。
- 嵌套证据引用只报告“是否声明”和 `not_checked`；不声称文件存在、不声称可比、不声称权威。
- 本切片没有登记、没有幂等写入、没有并发 CAS、没有 revision 状态、没有交接或训练副作用。

## 2. 能力查询

### 2.1 `GET /v1/active-learning/capability`

当前项目、`data.read`。支持 Cookie 会话或程序会话 Bearer，不接受旧项目令牌。
只读，不需要 CSRF、Idempotency-Key 或 revision 参数。

```json
{
  "enabled": false,
  "feedback_inspection_enabled": true,
  "inspection_policy": "read_only_raw_artifact_v1",
  "limits": {
    "max_artifact_bytes": 8388608,
    "max_json_depth": 64,
    "max_groups": 64,
    "max_metrics_per_group": 32,
    "max_refs_per_field": 32,
    "max_string_bytes": 4096
  }
}
```

- `enabled` 是[主动学习主工作流能力](active-learning-workflow-contract.md)；本接口不因它关闭而关闭。
- `feedback_inspection_enabled` 表示当前后端是否实现只读检查；未实现的后端返回 `false`。没有动态配置开关。
- 本接口不新增 Raft 命令，不改变命令版本。
- `inspection_policy` 固定为 `read_only_raw_artifact_v1`；未知值不得由客户端协商降级。
- `limits` 是生效的上限，客户端不能覆盖。解析器另有 65536 个 JSON 节点的总预算。

当 `feedback_inspection_enabled=false` 时，`inspect` 返回
`409 invalid_state`，`error.details.reason="feedback_inspection_disabled"`；不返回文件内容。
主工作流 `enabled=false` 不影响该只读端点。

## 3. 检查端点

### 3.1 方法与路径

`GET /v1/active-learning/feedback/inspect`

只接受 GET，无请求正文。查询参数必须且只能包含：

| 参数 | 类型/格式 | 要求 |
| --- | --- | --- |
| `package_id` | 32 位小写十六进制 | 当前项目内包 ID |
| `version` | 1–2147483647 的十进制整数 | 必须存在；不从 latest 解析 |
| `manifest_digest` | 64 位小写十六进制 | 必须等于服务端该版本 Manifest 摘要 |
| `path` | 相对 Manifest 路径，1–1024 字节 | 必须恰好命中该版本一个文件条目；禁止绝对路径、`.`/`..`、反斜杠、冒号、控制字符、空段、非 UTF-8 |
| `sha256` | 64 位小写十六进制 | 必须同时等于 Manifest 条目摘要和实际字节摘要 |

缺参、重复参数、未知参数、非法版本/摘要或 GET 携带正文返回 400。查询结构错误为 `invalid_request`，不安全的清单路径为 `invalid_path`。
`project_id`、`latest`、`limit`、`cursor`、`role`、`schema_version` 等不是本路由参数。
路径必须按原始值精确匹配 Manifest 条目，不做前缀、glob 或目录展开。

### 3.2 认证与能力

- 项目由认证上下文确定；无当前项目返回 `403 project_required`。
- 需要 `data.read`；无权限返回 `403 forbidden`；缺少/无效会话返回 `401 unauthorized`。
- GET 不要求 `X-CSRF-Token`；不要求 `Idempotency-Key`。
- 不支持检查的后端不读取包/版本/文件。
- 读路径必须经 StorageEngine 的只读接口；网关只做协议翻译，不直接读 RocksDB、不拼存储路径、
  不新增 Raft 命令。实施时可复用已有版本读取、项目归属检查和按租户/已提交状态读取 Blob 的
  辅助接口；必须显式复核“包属于当前项目”，不能只依赖 Blob 租户间接隔离。

### 3.3 检查顺序

1. 认证、当前项目、`data.read`，校验查询结构。
2. `feedback_inspection_enabled`。
3. 参数格式与路径安全，等待新鲜的元数据读视图。
4. 当前项目内查 `package_id/version`；不存在或不属于本项目 → `404 not_found`；已删除 → `410 version_deleted`。
5. 版本状态必须为 `PUBLISHED`；否则 `409 invalid_state`，`error.details.reason="version_not_published"`。
6. `manifest_digest` 必须等于该版本服务端 Manifest 摘要；否则 `409 invalid_state`，
   `error.details.reason="manifest_digest_mismatch"`。
7. `path` 必须恰好命中一个 Manifest 文件条目；目录、缺失或多义 → `404 not_found`。
8. 文件大小必须 ≤ `max_artifact_bytes`；超限 → `413 request_too_large`，`error.details.scope="artifact"`。
9. 读取实际字节，允许经校验的副本回退，但不隔离、创建或重建本地副本；Blob 已删除/未提交/不属于本项目
   → `404 not_found`；暂时不可读 → `503 blob_unavailable`。
10. 计算实际字节 SHA-256；与请求或已提交 Blob 摘要不符，或 Manifest 条目显式携带了不匹配或非法的摘要
    → `422 checksum_mismatch`。
11. 在内存中做有界 JSON 检查；文件字节已校验后，格式问题以 200 的 `inspection.status` 表达，
    不把格式不支持伪造成传输失败。
12. 返回固定引用、校验结果与保守的检查分类；不登记、不写 revision、不生成 `evidence_id`。

“live”只表示在本次读取时该固定版本和文件可读；不表示跟随最新版、不表示未来仍可重放。
`observed_at` 由服务端在本次检查时填写，不能替代源文件时间或反馈 `produced_at`。

## 4. 响应与检查状态

### 4.1 顶层结构

```json
{
  "inspection": {
    "status": "malformed | unsupported | audit_only | pending | unverified",
    "status_reason": "<stable_reason_code|null>",
    "plannable": false,
    "plannable_reason": "inspection_only_no_registration",
    "audit_only": false
  },
  "artifact": {
    "project_id": "<32hex>",
    "package_id": "<32hex>",
    "version": 1,
    "state": "PUBLISHED",
    "manifest_digest": "<64hex>",
    "path": "<manifest-relative-path>",
    "role": "raw | annotation | auxiliary",
    "sha256": "<64hex>",
    "size_bytes": 0,
    "byte_validation": "passed",
    "current_readable": true,
    "observed_at": "<RFC3339>"
  },
  "registration": {
    "state": "not_checked",
    "evidence_id": null
  },
  "feedback": null,
  "groups": [],
  "gaps": [],
  "exclusions": [],
  "evidence": null,
  "comparability": "not_evaluated",
  "authority": "not_verified"
}
```

- `plannable` 在本切片**恒为 `false`**，即使状态是 `unverified`；`unverified` 不是可规划结论。
- `registration.state` 恒为 `not_checked`，`evidence_id` 恒为 `null`。本接口不查询或登记证据，
  不能用来断言反馈是否已登记，不产生 accepted/already_received 等接收结果。
- `artifact.byte_validation` 成功时为 `passed`；失败请求按第 5 节返回错误，不返回该对象。
- `artifact.role` 是 Manifest 条目角色，不是 `dataset_role`，不得混用。
- `feedback/groups/gaps/exclusions/evidence` 仅在 `audit_only`、`pending`、`unverified` 时可能非空；
  `malformed`、`unsupported` 时分别为 `null`、`[]`、`[]`、`[]`、`null`。

### 4.2 `inspection.status`

按以下优先级确定，只取一个值：

| 状态 | 含义 | 稳定原因码示例 |
| --- | --- | --- |
| `malformed` | JSON 非法（含重复键或原始 NUL 字节）、必需字段缺失/类型错误、时间/计数/指标非法、评估划分和角色冲突 | `json_invalid`、`invalid_envelope`、`invalid_counts`、`invalid_metrics`、`invalid_time`、`invalid_refs`、`invalid_model_ref`、`latest_not_allowed`、`invalid_split`、`mixed_split`、`split_role_conflict` |
| `unsupported` | 版本、来源、角色或模型引用类型不支持，或超出解析检查上限 | `schema_version_unsupported`、`source_kind_unsupported`、`dataset_role_unsupported`、`model_ref_kind_unsupported`、`inspection_limit_exceeded` |
| `audit_only` | 已解析支持格式，`dataset_role=independent_test`；只展示/审计 | `dataset_role_independent_test` |
| `pending` | 已解析支持格式，非 audit-only，但文件声明缺口或部分分组/引用未提供 | `declared_gaps`、`empty_groups`、`missing_task_or_scene`、`missing_model_evidence_refs`、`missing_evidence_ref`、`missing_case_refs`、`missing_source_report_refs`、`missing_sample_counts` |
| `unverified` | 已解析支持格式，非 audit-only，未发现上述缺口；不代表证据已核验 | `null` |

只返回一个状态；格式检查遇到不支持的字段或解析上限即停止，不对未知格式继续推断。
已解析的 `independent_test` 即使有缺口也保持 `audit_only`，不得重分类成 validation。
未知格式一律 `unsupported` 并保留原文件；不得猜测解析或将其默认成 validation。

### 4.3 `feedback` 摘要

仅 `audit_only` / `pending` / `unverified` 时非 null：

```json
{
  "schema_version": 1,
  "feedback_id": "<non-empty-string>",
  "revision": 1,
  "source_kind": "offline_validation | robot_validation | online_feedback",
  "dataset_role": "validation | diagnostic | independent_test",
  "produced_by": "<non-empty-string>",
  "producer_version": "<non-empty-string>",
  "produced_at": "<RFC3339>",
  "evaluation_id": "<non-empty-string>",
  "model_ref": {"kind": "native_checkpoint | release", "resolution": "not_checked"},
  "group_count": 0,
  "gap_count": 0,
  "exclusion_count": 0
}
```

- 只接受 `schema_version=1`；其它整数为 `unsupported`。
- `dataset_role` 原样返回，不映射、不覆盖、不拆分成其它角色。未知角色不支持；对支持格式，
  `data_ref.split` 明确声明 val/test 混合或与角色冲突时，返回 `malformed` 且不展示指标，由上游拆分或修订。
- `group_count` / `gap_count` / `exclusion_count` 是本次返回数组的长度，不是样本量；
  空数组对应 0，未知样本计数仍用 `null`，不能混用。
- `produced_at` 必须是 RFC 3339 且带 `Z` 或数值偏移；不合法为 `malformed`。平台接收时间只在
  `artifact.observed_at`，两者不能互相替代。
- `model_ref` 仅展示声明的固定身份：原生检查点为 `run_id` / `attempt_id` / `step` /
  `checkpoint_inventory_sha256`；发布为 `release_id` / `release_sha256` / `model_inventory_sha256`。
  `resolution` 恒为 `not_checked`，不核对实际运行或服务身份。

### 4.4 `groups` 与原始浮点指标

`groups` 按原文件顺序返回有界数组；每项：

```json
{
  "task_id": "<string or null>",
  "scene_id": "<string or null>",
  "sample_counts": {"<source-applicable-count>": 0},
  "raw_metrics": [
    {
      "name": "<non-empty-string>",
      "value": 0.0,
      "unit": "<non-empty-string>",
      "direction": "lower_is_better | higher_is_better",
      "counting_unit": "<non-empty-string>",
      "numerator": null,
      "denominator": null
    }
  ],
  "source_conclusion": null,
  "case_gap_reason": null,
  "case_ref_count": 0,
  "source_report_ref_count": 0
}
```

- `sample_counts` 是原对象的有界拷贝：每个值必须是非负整数或 `null`。未知保持 `null`，
  已确认零保持 `0`，不得默认补 0；浮点/字符串/布尔值为 `malformed`。
- `raw_metrics` 是原指标对象的有界拷贝，**不聚合、不求和、不重算比例、不字符串化**。
  `value` 必须是有限 JSON number 或 `null`；`unit`/`direction`/`counting_unit` 原样保留。
- `numerator`/`denominator` 若存在必须是非负整数或 `null`。`unit=ratio` 要求两字段存在；任一未知
  或分母为 `0` 时 `value` 必须为 `null`。
  本切片不计算成功率、接管率或任何新比率。
- `gaps` / `exclusions` 是原数组的有界拷贝，保持原始顺序与 `null`/`[]`/`0` 区别；
  本切片不合并、不补全、不把 gap 转成零。
- `groups`、每组的 `raw_metrics`、`case_refs`/`source_report_refs`，以及顶层
  `gaps`/`exclusions` 均受 `max_groups` / `max_metrics_per_group` /
  `max_refs_per_field` / `max_json_depth` / `max_string_bytes` 约束；超出时返回
  200 `unsupported`，`status_reason="inspection_limit_exceeded"`，不返回截断后的
  数组假装完整。
- `case_ref_count` / `source_report_ref_count` 只是数组长度，不表示引用存在或可读；
  具体引用状态在 `evidence` 中一律为 `not_checked`。
- 任务/场景缺失不猜测映射。允许空 `case_refs`，但未提供非空 `case_gap_reason` 时会提示待补。
- 本切片不复制/改写原始指标到整数索引或血缘载荷。原文件仍是权威；`raw_metrics` 只用于
  只读展示，允许包含浮点。完整原文件仍通过既有包文件 API 读取，本响应不构成新副本或新证据。
  此点遵循证据来源分析中的“血缘载荷拒绝浮点”约束。

### 4.5 嵌套证据状态

`audit_only` / `pending` / `unverified` 时：

```json
{
  "model_evidence_refs": {"declared_count": 0, "resolution": "not_checked"},
  "data_ref": {"declared": true, "resolution": "not_checked"},
  "evaluation_config_ref": {"declared": true, "resolution": "not_checked"},
  "context_mapping_ref": {"declared": true, "resolution": "not_checked"},
  "case_refs": {"declared_count": 0, "resolution": "not_checked"},
  "source_report_refs": {"declared_count": 0, "resolution": "not_checked"}
}
```

- `declared` / `declared_count` 只表示原文件是否声明了字段或数组长度；**不表示文件存在、
  可读、摘要匹配、模型身份有效或映射已确认**。
- `resolution` 本切片固定为 `not_checked`，不能返回 `exists`、`valid`、`authoritative`。
- 文件引用需声明相对清单 `path` 和 `sha256`；提供平台包固定引用时，另需一并声明 `package_id`、`version`、
  `manifest_digest`。不接受 `latest`。检查引用结构不代表已取回或验证所指文件。
- `data_ref` 的离线形状使用固定名单 `members_ref`、快照身份/摘要和 `split`；真机和线上形状使用
  `attempts_ref` 和 `session_evidence_ref`。线上 `attempts_ref` 应指向全部尝试的固定记录；本接口只检查
  引用形状，不确认覆盖范围。缺少适用的引用不推断为已有证据。
- `comparability` 固定为 `not_evaluated`，`authority` 固定为 `not_verified`。
- 不比较不同反馈/版本，不计算改善/退化，不把 `dataset_role=validation` 当作已确认可规划。
- 格式错误的引用属于 `malformed`；未声明、不完整或为空的引用可能导致 `pending`，非空也不做存在性断言。

## 5. 错误映射

错误结构沿用现有 API：`{"error":{"code","message","request_id","details":{...}}}`；
`error.details` 仅在需要稳定原因/计数时出现，客户端不得按 `message` 分支。

| HTTP | 稳定 code | 条件 / details |
| --- | --- | --- |
| 400 | `invalid_request` / `invalid_path` | 缺参、重复/未知参数、GET 带正文、非法 ID/版本/摘要或不安全的清单路径 |
| 401 | `unauthorized` | 缺少或无效会话 |
| 403 | `forbidden` / `project_required` | 无 `data.read` / 无当前项目 |
| 404 | `not_found` | 包/版本不存在或不属于本项目；路径未命中唯一 Manifest 文件；Blob 不存在/不可见 |
| 409 | `invalid_state` | `feedback_inspection_disabled`、`version_not_published`、`manifest_digest_mismatch`、`manifest_unavailable` |
| 410 | `version_deleted` | 版本已删除 |
| 413 | `request_too_large` | 文件字节超过 `max_artifact_bytes`；`details.scope="artifact"` |
| 422 | `checksum_mismatch` | `sha256` 与 Manifest 条目或实际字节不符；`details` 只给摘要/大小，不回显文件内容 |
| 500 | `internal_error` | 未分类内部错误 |
| 503 | `database_unavailable` / `blob_unavailable` | 元数据未追上/无 Leader；Blob 暂时不可读 |

`error.details.reason` 只提供稳定原因，不替代 HTTP 业务码。
`malformed`/`unsupported`/`audit_only`/`pending`/`unverified` 是 200 响应内的检查状态，
不是传输错误。文件字节校验失败不回退成“格式不支持”。

## 6. 公共契约 §5 冻结项对应

| §5 冻结项 | 本候选决定 |
| --- | --- |
| 方法/路径与能力标记 | `GET /v1/active-learning/capability`；`GET /v1/active-learning/feedback/inspect`；`data.read`；`feedback_inspection_enabled` 独立于主工作流 `enabled` |
| 错误映射 | 复用 400/401/403/404/409/410/413/422/500/503 与现有稳定 code；模块原因放 `details.reason`；检查分类放 200 `inspection.status` |
| 幂等 | **不适用**：纯 GET，无 Idempotency-Key、无写入、无接收记录、无重放结果 |
| 并发 | **不适用**：无 revision、无 CAS、无状态变化；只核对固定版本/摘要/文件字节 |
| 写入边界 | **无同步或异步写入**；不登记、不生成证据 ID、不扩展血缘解析器、不创建任务 |
| 分页/查询 | **无列表/分页/游标**；单包版本、单路径、单摘要；严格参数上限 |
| 引擎与兼容 | 经 StorageEngine 只读承接；显式项目归属复核；不新增命令版本/不要求 Raft bump；未知格式保留原包文件 |

## 7. 明确非目标

- 不实现反馈接收登记、`accepted`/`already_received`、冲突组、修订链或 `evidence_id`。
- 不实现反馈登记或计划/库存/选择/确认/交接/结果 API，不读取或生成计划。
- 不实现列表、搜索、批量、导出、UI、调度、训练、部署、交接或派发。
- 不把 `unverified`、`pending` 或 `audit_only` 解释成可规划、可比、权威或已登记。
- 不修改现有包/Blob/血缘/训练/部署/标注 API 语义。

## 8. 后续实际登记（未交付，明确分开）

以下属于**未来接收/登记**，不属于本只读候选；当前未实现、未定版本、不得由本接口暗示：

- 不可变反馈修订身份、同身份异内容冲突、旧修订保留与新修订 `supersedes` 规则。
- `Idempotency-Key` 作用域、请求指纹、重放、同键异内容冲突与保留期。
- 接收记录/证据表的状态版本、`expected_revision`/CAS、并发确认和原子工作占用。
- 元数据经 Raft 的命令版本、apply 形状、旧节点兼容、快照/迁移与回滚边界。
- 新 `evaluation_feedback` 解析器/记录类型、`evidence_id` 生成与注册表、跨版本能力门控。
- `data.manage` 写权限、审计、转移清单、pending_reference 与逐项接收结果。

在完成上述评审前，本接口不得被描述为“已接收反馈”“已登记证据”或“可生成计划”。
