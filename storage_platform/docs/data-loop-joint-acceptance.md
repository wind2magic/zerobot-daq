# 数据闭环联合验收规范

**文档性质：跨阶段联合验收规范。** 本文冻结阶段之间的交接、身份、状态、失败处置、证据和
验收口径；各专项设计继续负责本阶段的详细字段、算法和实现约束。

**版本：v1.1（2026-10-16；2026-11-24 外部职责边界与状态回填）**

**权威关系：** 本文是跨阶段唯一权威入口；[数据闭环公共交换契约](data-loop-common-contract.md)
冻结公共文件和摘要规则；[采集任务管理设计](collection-task-management-design.md)、
[训练流水线设计](training-pipeline-design.md)、[模型部署设计](model-deployment-design.md)、
[线上异常 Episode 完整回流设计](online-episode-feedback-design.md)和[主动学习设计](active-learning-design.md)
负责专项细节；[AI 标注与 QC 模型接入设计](ai-annotation-qc-design.md)负责模型 Profile、AI 任务和
建议包字段。专项文档与本文冲突时，阶段交接、状态和验收以本文为准，阶段内部字段以专项文档为准。

## 1. 范围、状态和验收原则

联合链路为：

```text
采集 → 物理交接 → 平台接收 → 存储/版本 → 转换 → 标注/QC/审核
  → 训练快照 → 训练运行/评估 → 模型候选 → 部署版本/运行实例
  → 线上 Episode/验证反馈 → 主动学习计划 → 采集任务 → 新采集批次
```

上图中的平台接收、转换、标注/QC/审核、选数/冻结/导出和血缘导入/查询是本平台现有能力；
`TRAIN_RUN`（训练执行/评估/候选确认，含 DR02/openpi/LoRA/运行恢复）和 `DEPLOY`
（Orin 安装/运行/验证/切换/回退）由外部物理隔离平台执行，属外部交接与证据回流，不是本平台待开发功能。
本平台只保留训练结果和部署验证结果的数据回流、血缘、主动学习及定向复采接口，不提供集中训练/部署 API。

每个阶段必须标记一种能力状态：

| 状态 | 含义 | 联合验收含义 |
|---|---|---|
| `CURRENT` | 当前已有公开接口或可复用能力 | 可执行真实验收；证据仍须登记 |
| `MANUAL_OFFLINE` | 依赖 USB、人工登记、训练操作员、现场设备或人工审批 | 可执行人工验收；不宣称平台自动完成 |
| `DESIGNED` | 有设计和验收要求，但尚未形成可执行能力 | 只能做契约/文档验收，不能标链路完成 |
| `BLOCKED` | 设计存在，但缺少前置证据、接口、依赖或安全条件 | 必须登记阻塞原因和解除条件 |

状态不是业务对象的生命周期。业务对象仍使用各专项定义的状态；联合状态只表示本阶段能力
能否进入下一阶段。

共同原则：

1. 文件、快照、模型、发布版本和审核事实封口后不可原地覆盖；修订生成新版本并保留旧引用。
2. 批次允许逐项接收和部分成功，但不完整的证据闭包不能标记阶段 `COMPLETE`。
3. 上游失败不自动撤销已成功的上游阶段；下游只消费满足准入条件的项。
4. 跨物理边界不做统一事务回滚；回滚使用旧不可变版本和新的补偿记录。
5. 预期配置、计划名单或客户端自报字段不能替代实际加载、实际运行和实际使用证据。
6. `latest`、文件名和本地路径不能作为跨阶段稳定引用。

## 2. 阶段总表

| 阶段 ID | 阶段 | 当前状态 | 输入 | 输出/交接 | 稳定 ID | 版本引用 |
|---|---|---|---|---|---|---|
| `COLLECT` | 采集批次、任务和执行单 | `MANUAL_OFFLINE` | `collection_task_id`、`execution_order_id`、采集配置；主动学习来源另带固定 `plan_id`/revision | `collection_batch_id`、`episode_id`、现场结果和原始文件；结项后可提交固定计划反馈 | `collection_task_id`、`execution_order_id`、`collection_batch_id`、`episode_id` | task/scene revision、执行单 revision、原始文件 SHA-256 |
| `HANDOVER` | 物理介质交接 | `MANUAL_OFFLINE` | 交接清单、文件、checksums | `transfer_id`、接收登记、逐项校验结果 | `transfer_id`、handover record ID | transfer schema、清单 revision、介质和文件摘要 |
| `INGEST` | 平台接收、Blob、包和版本 | `CURRENT` | `transfer_id`、文件摘要 | `package_id`、`version`、`manifest_digest` | `package_id`、`version`、`manifest_digest` | package/schema version、Manifest 和源文件 SHA-256 |
| `TRANSFORM` | HDF5/原始包转换 | `CURRENT` | 已发布源版本、转换参数、profile | 转换任务、派生包、转换报告和双摘要 | `conversion_task_id`、派生 package/version | profile/schema version、源/派生双摘要、报告 revision |
| `ANNOTATE_QC` | 标注、QC、人工审核 | `CURRENT` | READY 派生包、标签、标注草稿 | 标注 revision、QC 包、审核 revision | `annotation_revision`、`qc_package_id`、`review_revision` | label/QC/review schema 和 revision、输入 package/version |
| `TRAIN_SNAPSHOT` | 快照、划分和离线交付 | `MANUAL_OFFLINE` | 合格版本、QC/审核证据 | `snapshot_id`、`splits_revision`、交付批次 | `snapshot_id`、`splits_revision`、`transfer_id` | snapshot/splits schema、源 package/version、Manifest 摘要 |
| `TRAIN_RUN` | 训练、评估和候选确认（外部平台） | `MANUAL_OFFLINE` | 固定快照、配置和依赖 | `run_id`、`evaluation_id`、`candidate_id` | `run_id`、`attempt_id`、`evaluation_id`、`candidate_id` | 训练配置 revision、checkpoint 清单、评估报告 revision |
| `DEPLOY` | Orin release/runtime/deployment（外部平台） | `MANUAL_OFFLINE` | 已批准候选、依赖和设备清单 | `release_id`、`runtime_id`、`deployment_id`、`service_run_id` | `release_id`、`runtime_id`、`deployment_id`、`service_run_id` | release/runtime/deployment revision、模型和运行时摘要 |
| `ONLINE_FEEDBACK` | 线上运行和反馈回流 | `MANUAL_OFFLINE` | 实际 service run、任务和设备事实 | `evaluation_id`、`feedback_id`、反馈 revision | `service_run_id`、`evaluation_id`、`feedback_id`、`feedback_revision` | release/runtime/service_run、报告和反馈 schema/revision |
| `ACTIVE_LEARNING` | 验证反馈、库存和计划 | `MANUAL_OFFLINE` | 固定反馈、库存水位和使用证据 | `plan_id`、`plan_revision`、人工确认和交接 | `inventory_id`、`plan_id`、`plan_revision`、`handover_id` | inventory watermark、报告/计划 schema 和 revision |
| `RECOLLECT` | 定向复采和下一轮接收 | `MANUAL_OFFLINE` | 已确认计划、额度和执行单；以固定 `plan_id`/revision 承接计划分组 | 新 `collection_batch_id`，重新进入 `INGEST` | 新 `collection_task_id`、`execution_order_id`、`collection_batch_id` | plan revision、执行单 revision、批次和文件摘要 |

> **状态回填（2026-11-24）**：`TRAIN_SNAPSHOT` 的平台在线快照/划分/证据与导出已实现
> （`/v1/training/snapshots`、`GET /v1/training/snapshots/{id}/export`、`sp-admin export-training`）；
> 物理交付和人工签收仍按 `MANUAL_OFFLINE`/`CAP-HANDOVER` 验收。`CAP-LINEAGE` 的代码与 API 已落地，
> 能力状态改为 `CURRENT`，验收未闭环项见[血缘实施状态](lineage-implementation-status.md)。

> **外部职责边界（2026-11-24）**：`TRAIN_RUN` 与 `DEPLOY` 的 `MANUAL_OFFLINE` 表示由外部训练/部署平台
> 人工执行并交接固定证据，不是本平台待实现能力。本平台不安排集中训练、部署或 Orin 操作 API；
> 只接收训练结果与部署验证结果，并用于血缘、人工主动学习和定向复采。硬件运行与外部验收不等于本平台功能验证。

阶段完成必须同时满足：输出已封口、所有必填引用已解析、摘要校验通过、失败项已单独登记、
证据等级已记录、下一阶段准入检查通过。任何一项不满足时只能是 `PARTIAL`、`PENDING_REFERENCE`
或 `BLOCKED`。

每个阶段的验收记录还必须逐项填写以下字段；阶段总表中的输入/输出只是摘要，不能省略这些字段：

| 字段 | 要求 |
|---|---|
| 稳定 ID | 列出本阶段产生和沿用的所有业务 ID 及作用域 |
| 版本引用 | schema、package/version、revision、Manifest 和摘要 |
| 权责主体 | 采集方、平台、Worker、训练操作员、部署操作员或审核员 |
| API/文件入口 | 现有 API、离线文件或未来能力 ID；不得把设计入口写成已支持路由 |
| 权限 | 项目读、项目写、管理员、Worker 或人工操作权限 |
| 幂等 | 幂等键、作用域、请求指纹、保留期和过期后的核对方式 |
| 分页 | `limit`、`cursor`、观察水位、截断和不完整提示 |
| 能力开关 | `enabled`、前置条件和关闭时行为 |
| 验收证据 | 证据等级、执行时间、输入/输出引用、责任人和后续动作 |

## 3. 统一身份和引用链

跨阶段的最小引用链为：

```text
collection_task_id
  → execution_order_id
  → collection_batch_id
  → episode_id
  → package_id/version/manifest_digest
  → conversion_task_id/conversion_report_digest
  → annotation_revision
  → ai_task_id/model_profile_id/revision
  → ai_suggestion_id/ai_finding_id
  → qc_package_id/qc_revision
  → review_revision
  → snapshot_id/splits_revision
  → run_id/attempt_id
  → evaluation_id/candidate_id
  → release_id/runtime_id
  → deployment_id/service_run_id
  → feedback_id/feedback_revision
  → plan_id/plan_revision
  → handover_id
  → next collection_task_id
```

身份规则：

- 机器侧 `episode_id`、平台 `package_id/version`、训练 `snapshot_id`、部署 `service_run_id`
  各自保持作用域，不能互相替代。
- 同一局部编号必须带生产方、机器人或父实体作用域；文件名不能作为稳定业务 ID。
- 已入库证据至少带 `package_id`、`version`、`manifest_digest`、`path`、`sha256` 和 `locator`。
- 引用固定版本，不使用 `latest`；源版本删除后保留身份、摘要和不可用原因。
- 引用未到时保存事实并标记 `pending_reference`，引用到达后重新核对，不用当前最新版替代。
- 预期配置不能代替实际加载模型、实际运行实例或实际使用证据。
- AI 建议是可选的中间事实；没有 AI 任务时，正式标注和规则 QC 仍可直接进入人工审核。
- AI 建议被采纳后必须回到正式 `annotation_revision` 或 `review_revision`，不能把
  `ai_suggestion_id`/`ai_finding_id` 直接当作训练准入或审核事实。

## 4. 文件摘要、Manifest、血缘和修订

### 4.1 文件封口

所有交付文件使用 UTF-8 JSON/JSONL 或专项声明的二进制格式，并在清单中记录：

```json
{
  "path": "evidence/report.json",
  "size_bytes": 1234,
  "sha256": "64 位小写十六进制",
  "record_type": "evaluation",
  "record_id": "evaluation-001",
  "locator": ""
}
```

`path` 只能是交付根下的相对路径，禁止绝对路径、上跳和外部 URL。压缩文件的摘要覆盖交付的
压缩字节；若另有展开内容摘要，必须声明摘要范围。

### 4.2 Manifest 和 checksums

- `manifest.files` 列出随批业务文件、大小和摘要，但排除 `manifest.json` 和 `checksums.sha256` 本身。
- `checksums.sha256` 覆盖 Manifest 和全部交付文件，排除自身。
- 每个业务文件族声明整数 `schema_version`；格式版本不等于项目、包或数据集版本。
- 示例摘要和字节数必须明确标记为示例，不能作为验收证据。
- 所有相对引用必须能在 `files` 或 `external_refs` 中定位；位置未知必须登记缺口。

### 4.3 血缘和修订

已确认文件不可原地修改。合法修订生成新 `revision` 或 `record_id`，至少包含：

```json
{
  "record_id": "feedback-002",
  "revision": 2,
  "supersedes_record_id": "feedback-001",
  "supersedes_revision": 1,
  "correction_reason": "补齐实际 service_run_id",
  "corrected_by": "operator-001",
  "corrected_at": "2026-10-16T03:00:00Z"
}
```

旧版本不回写新摘要；签收、补证、冲突和结果记录作为追加事实保存。`record_sha256` 只用于血缘
事实去重，不等于源文件 SHA-256，也不替代平台 `manifest_digest`。

## 5. 状态、失败、重试和冲突

阶段的正常状态为：

```text
RECEIVED → VALIDATING → READY → CONSUMED → SUPERSEDED
```

异常或等待状态为：

```text
PARTIAL | PENDING_REFERENCE | MISSING | INVALID | CONFLICT | REJECTED | ROLLBACK_REQUIRED
```

统一处理规则：

| 情况 | 处理 | 是否允许下游消费 |
|---|---|---|
| 同身份、同内容 | 返回已有结果，不能重复计数 | 允许消费已通过项 |
| 同身份、异内容 | 登记 `CONFLICT`，不覆盖旧证据 | 不允许消费冲突项 |
| 文件缺失 | 逐项 `MISSING`，保留重传事项 | 不允许消费该项 |
| 摘要不符/内容损坏 | `INVALID`，保留原始登记和失败原因 | 不允许消费该项 |
| 引用乱序 | `PENDING_REFERENCE`，引用到达后复核 | 不允许进入需要完整闭包的阶段 |
| 可重试传输或服务失败 | 沿用原身份和幂等键重试 | 保持原状态 |
| 业务内容修正 | 新 revision，不复用旧幂等键 | 新 revision 重新验收 |
| 旧版本或源文件删除 | 保留历史事实，标记不可用 | 不得伪装为可读 |
| 阶段部分成功 | 标记 `PARTIAL`，逐项报告结果 | 仅完整且通过的项可继续 |

失败不自动删除已接收文件，不自动替换为最新版本，不把 HTTP 成功、文件存在或计划确认解释为
下游准入成功。

## 6. 训练、模型、部署和线上实例绑定

```text
snapshot_id
  → run_id/attempt_id
  → evaluation_id
  → candidate_id
  → release_id/runtime_id
  → deployment_id
  → service_run_id
  → actual_episode_usage
```

训练结果与部署验证结果可分别交付，互不阻塞：

- 训练结果固定 `snapshot_id`/`splits_revision`、`run_id`/`attempt_id`、已产出的 checkpoint、评估及文件摘要；
  有评估时固定 `evaluation_id` 和配置/名单，有候选时固定 `candidate_id`，未产出时注明状态，不影响接收已有证据；
- 部署验证结果至少固定 `release_id`/`runtime_id`/`deployment_id`/实际 `service_run_id`、验证协议、
  指标及分子分母、episode 名单、文件摘要，并区分真正加载身份与目标版本。

缺失字段按缺口登记，不用目标版本、预期配置或最新版本推测；硬件与外部运行验收不等于本平台功能验证。
只有可用、固定的验证证据才能用于人工主动学习/复采，离线 test/自检不直接作为规划质量指标；
任何阶段都不自动触发训练、部署或派单。

验收要求：

1. 训练只能读取冻结的 `snapshot_id`、`splits_revision`、包版本和摘要。
2. 训练运行记录实际配置、依赖版本、检查点文件清单和评估输入；只有人工批准的候选可进入部署。
3. `candidate_id` 必须关联实际检查点和评估报告，不能只关联训练目录或文件名。
4. `release_id` 必须固定模型清单、基座、tokenizer、归一化统计、映射、runtime 和依赖摘要。
5. `deployment_id` 记录设备、安装、切换、失败、回退父记录和操作员；不能只记录目标版本。
6. `service_run_id` 只有在进程启动、自检成功且身份匹配后才可作为实际运行事实。
7. 线上 Episode 只能绑定实际 `service_run_id`；缺失时保留反馈但标记血缘缺口。
8. 回退创建新的操作记录和新的 `service_run_id`，不覆盖旧部署或旧运行记录。

## 7. 线上反馈到主动学习和下一轮采集

```text
evaluation/feedback
  → feedback_revision
  → inventory_id/lineage_watermark
  → plan_id/plan_revision
  → human_confirmation
  → handover_id
  → collection_task_id
  → execution_order_id
  → collection_batch_id
  → new episode_id
  → ingest package/version
```

规则：

- 反馈必须固定任务、场景、模型/发布版本、数据范围、统计期间、指标定义和分母。
- `success`、`partial_success`、`failure`、`ambiguous` 分开计数；`ambiguous` 和缺证不当作成功或失败。
- 计划只表达选择依据、额度、排除项和建议，不自动声称训练使用，不自动派发采集任务。
- 计划确认后冻结名单和额度；修改生成新 revision，并说明差异。
- 交接和执行单保留计划版本、接收方、实际名单、未满足额度和失败原因。
- 新采集批次必须重新经过接收、转换、标注/QC/审核和训练准入。
- 成功线上摘要或未保存失败不能补足完整成功示范；需要完整示范时必须按采集流程重新交付。

## 8. API 与能力契约矩阵

现有接口使用 `api.md` 的实际路径；未实现模块只冻结能力级契约，不提前宣称支持未来路由。

| 能力 ID | 阶段 | 状态 | 入口 | 权限/幂等/分页 | 能力开关和证据 |
|---|---|---|---|---|---|
| `CAP-INGEST` | `INGEST` | `CURRENT` | `/v1/uploads`、`/v1/packages`、版本/Manifest API | 项目写；写请求使用 `Idempotency-Key`；列表使用 `limit/cursor` | 真实后端、摘要和发布结果 |
| `CAP-HANDOVER` | `HANDOVER` | `MANUAL_OFFLINE` | USB/移动介质交接清单、`checksums.sha256` 和接收登记 | 发送方/接收方人工权限；`transfer_id`+清单摘要幂等；文件项可分页登记 | `enabled` 由交接窗口和介质可用性决定；人工交接证据 |
| `CAP-CONVERSION` | `TRANSFORM` | `CURRENT` | `/v1/conversions`、claim/heartbeat/complete/fail | 项目写或 Worker 会话；任务创建幂等；任务列表分页 | Worker 能力和任务状态 |
| `CAP-ANNOTATION` | `ANNOTATE_QC` | `CURRENT` | 标注能力、prepare、claim、draft、submit API | 项目读/写；Cookie 写请求 CSRF；提交幂等和 revision 冲突 | `enabled`；真实标注证据 |
| `CAP-QC-REVIEW` | `ANNOTATE_QC` | `CURRENT` | `lerobot-event-qc` 转换任务及审核 API | Worker/项目权限；任务幂等；队列按接口分页 | QC/审核包和审核记录 |
| `CAP-AI-MODEL-PROFILE` | `ANNOTATE_QC` | `DESIGNED` | `/v1/ai-model-profiles`及管理员配置/批准接口（契约冻结，未实现） | 管理员写；项目读；Profile revision/CAS；Profile 列表 `limit/cursor` | `enabled=false` 时不展示选择或管理操作；Profile 摘要和 secret_ref 证据 |
| `CAP-AI-ANNOTATION` | `ANNOTATE_QC` | `DESIGNED` | `/v1/ai-tasks`，任务类型 `ANNOTATION_CANDIDATE`（契约冻结，未实现） | annotation.edit/AI Worker；任务指纹幂等；任务列表 `limit/cursor/watermark` | 只生成候选，不改变正式标注；建议包和人工采纳证据 |
| `CAP-AI-QC` | `ANNOTATE_QC` | `DESIGNED` | `/v1/ai-tasks`，任务类型 `QC_ADVISORY`（契约冻结，未实现） | quality.review/AI Worker；任务指纹幂等；逐 Episode 结果可分页 | 只生成 advisory finding，不改变 QC 三态；建议包和人工审核证据 |
| `CAP-COLLECTION` | `COLLECT` | `MANUAL_OFFLINE` | [采集任务 API/Web](api.md#采集任务与执行单)支持人工创建/确认、分配签发、批量回流、验收、结项及 `cv=19` 计划来源/固定结项反馈；CLI 可校验及发布便携采集包，现场执行和介质交付仍由人工负责 | 人工负责人；`state_version` 比对；任务清单 `limit/cursor` | `enabled=false` 时不展示平台可执行入口，仍可保留离线记录 |
| `CAP-RECOLLECT` | `RECOLLECT` | `MANUAL_OFFLINE` | 采集任务可承接固定的已确认计划分组；`cv=19` 将固定结项批次反馈至既有主动学习账本，不自动派单 | 精确 `plan_id`、计划修订、正文摘要及分组；同项目按 Episode/原始同源查重 | 前置计划确认、交接和采集方可用；软件回归通过不替代现场批次验收 |
| `CAP-TRAIN-SNAPSHOT` | `TRAIN_SNAPSHOT` | `CURRENT` | `POST/GET /v1/training/snapshots`、`GET /v1/training/snapshots/{id}/export`、`sp-admin export-training`；物理交付仍走人工签收 | `training.deliver`；快照 ID/摘要去重；冻结后只读 | 在线快照、划分、证据与导出已实现；物理交付/签收按 `CAP-HANDOVER` 人工验收 |
| `CAP-TRAIN-RUN` | `TRAIN_RUN` | `MANUAL_OFFLINE` | 外部训练平台反馈包、运行和评估记录（不在本平台执行训练） | 运行 ID/尝试 ID；同身份同内容幂等，异内容冲突 | 外部训练操作记录与固定摘要；本平台不提供集中训练 API |
| `CAP-DEPLOY` | `DEPLOY` | `MANUAL_OFFLINE` | 外部 Orin 交接清单、release/runtime/deployment 记录和人工导出 | 外部设备操作员；实际当前版本人工核对；失败保留事务 | 实际启动、自检和 service_run 证据由外部提供；本平台不提供集中部署 API（非待办） |
| `CAP-FEEDBACK` | `ONLINE_FEEDBACK` | `MANUAL_OFFLINE` | 训练结果/部署验证报告、线上反馈清单与人工接收登记；`/v1/active-learning/feedback` 检查/登记端点已实现；`sp-admin feedback receive/receipts` 已实现批次核验、raw/证据包签收与固定证据血缘导入，实际运行身份和文件仍由外部平台交付 | transfer/feedback revision；逐项结果；按批次文件分页；同一 transfer 的清单字节摘要与项目级 episode/raw pin | 实际运行身份和摘要；已注册血缘事实可显式导入；接收不等于确认运行时加载或已转换 |
| `CAP-FEEDBACK-RAW-RESERVATION` | `ONLINE_FEEDBACK` | `CURRENT` | `POST /v1/feedback/episodes/reserve`（cv25），为完整 Episode 固定原始包 | 项目会话 `data.manage`；项目、机器人、批次、尝试编号及原始字节；不依赖接收目录和 HTTP 幂等保留期 | 核对固定包版本、Manifest 摘要和原始字节；旧包需明确接管。现场证据与逐批回执另行核对 |
| `CAP-LINEAGE` | 全链路 | `CURRENT` | `/v1/lineage` 下 capability/parsers/imports/trace/impact/queries/evidence/conflicts/backfills；`collection-trace` 读取固定计划修订的采集链 | `data.read` 查询和导出，`data.manage` 导入和处理。管理员配置开关和重建。报告按固定 `query_id` 和登记水位分页 | 通用血缘默认关闭，基础命令 cv11，维护命令 cv24。来源声明、实际使用、加载和当前可读性分别核验。运行证据见[血缘实施状态](lineage-implementation-status.md) |
| `CAP-ACTIVE-LEARNING` | `ACTIVE_LEARNING` | `MANUAL_OFFLINE` | 验证报告、库存表、计划、确认和交接文件；`/v1/active-learning/{feedback,inventories,plans}` 人工工作流已实现，计划确认不自动派单/训练，固定结项反馈经采集任务 `cv=19` 入账 | 人工负责人；草稿 revision/CAS 由文件登记；清单 `limit/cursor` 或页码 | `enabled`；固定库存水位；真实批次和跨阶段对账仍待验收 |

统一 API 约束：

- 浏览器写请求使用 Cookie + `X-CSRF-Token`；程序和 Worker 使用项目授权的 Bearer 会话。
- 写操作明确同步结果或异步登记，不以 HTTP 200 单独表示证据完备。
- 列表使用不透明 `cursor`、`limit` 上限、观察水位和截断标记；截断列表不能计算完整库存。
- 幂等键作用域、请求指纹、同键异内容和保留期必须随专项接口冻结；幂等记录过期后仍须核对业务身份。
- 能力关闭或前置不满足时返回 `enabled=false` 或明确的 `BLOCKED` 原因，客户端不展示可执行按钮。
- 跨项目请求以认证上下文为准，客户端自报 `project_id`、操作员或机器人身份不能扩大权限。

## 9. 联合验收场景

| 场景 | 核心断言 |
|---|---|
| 正常闭环 | 从采集批次到实际线上 Episode 可前向、反向追溯 |
| 部分成功 | 完整项可接收，失败项逐项登记；失败项不进入完整快照 |
| 乱序到达 | 事实先登记为 `PENDING_REFERENCE`，补齐后复核，不替换为最新版 |
| 文件缺失 | 标记 `MISSING`，形成重传事项，不标阶段完成 |
| 摘要损坏 | 标记 `INVALID`，不发布、不启用、不进入训练准入 |
| 同内容重传 | 返回既有事实，不重复计数 |
| 同 ID 异内容 | 标记 `CONFLICT`，不覆盖旧证据 |
| 合法修订 | 新 revision 保留 supersedes 关系，旧验收仍可查询 |
| 源文件删除 | 历史身份和摘要保留，可用性变为不可用 |
| 训练失败 | 运行失败可重试，但不产生可发布候选 |
| 评估未完成 | `candidate_id` 保持空或 pending，不进入部署 |
| 部署失败 | 停止失败实例，最多一次恢复旧 release；保留失败记录 |
| 部署回退 | 产生新操作和新 service run，不覆盖历史 |
| 线上身份缺失 | 反馈可保存，但必须展示血缘缺口，不能绑定预期 release |
| 幂等过期 | 重新核对业务身份，不直接重放旧结果 |
| 跨项目访问 | 拒绝且不泄露资源存在性 |
| 分页截断 | 不依据不完整列表判断库存、缺口或计划达标 |
| 能力关闭 | 返回 `enabled=false`，UI/客户端不提供可执行操作 |
| AI 正常标注候选 | 固定输入、Profile、Prompt 和摘要，逐 Episode 产出候选；不改正式标注 |
| AI 正常 QC 建议 | 产出 advisory findings；不直接改变 `PASS/REVIEW/REJECT` |
| AI 部分成功/可重试失败 | 成功项可读取，失败项逐项保留原因并沿用幂等身份重试 |
| AI 非法响应或模型身份不一致 | 标记 `INVALID`，不发布可采纳建议；保留服务响应摘要 |
| AI 结果过期 | 源标注、ontology 或输入摘要变化时标记 `STALE`，不能进入训练 |
| AI 未人工确认 | 训练快照准入阻断；人工标注和规则 QC 路径继续可用 |
| 计划修订 | 旧计划保持冻结，新计划带 revision 和差异 |
| 计划取消 | 不删除历史选择依据，未执行额度变为取消或未满足 |

## 10. 证据分级和验收记录

统一证据等级：

| 等级 | 含义 |
|---|---|
| `STATIC_REVIEW` | 文档、示例、链接和术语检查 |
| `CONTRACT_TEST` | Schema、Manifest、摘要、幂等和分页契约测试 |
| `REAL_BACKEND` | 真实服务端和公开 API 验证 |
| `MANUAL_OFFLINE` | USB、训练操作员、Orin 或人工登记 |
| `CROSS_MACHINE` | 跨节点或真实设备验证 |
| `NOT_EXECUTED` | 尚未执行，不得写成通过 |

每条验收记录至少包含：

```json
{
  "scenario_id": "JA-SNAPSHOT-001",
  "status": "passed|failed|blocked|not_executed",
  "evidence_level": "CONTRACT_TEST",
  "executed_at": "2026-10-16T03:00:00Z",
  "source_revision": "<commit-or-document-version>",
  "operator": "<operator-id>",
  "input_refs": [],
  "output_refs": [],
  "failure_reason": null,
  "follow_up": null
}
```

验收结论必须区分“未执行”“不适用”“被阻塞”和“失败”。临时文件、人工口头确认和未带摘要的
截图不能单独证明完整交付。

## 11. 当前能力和闭环判定

当前可复用的集中平台能力包括上传/发布/读取、转换、标注、QC/审核、训练选数/快照/在线导出、
血缘导入/查询，以及人工采集任务的创建/确认、执行单、离线交接、批量回流、验收和结项。
采集任务另有已实现的计划来源和固定结项计划反馈（`cv=19`）：任务可承接已确认主动学习计划的
固定 `plan_id`/revision 分组，结项批次可回写既有主动学习账本；`docs/api.md` 的对应路由和
真实本地服务 HTTP 回归覆盖这些人工操作（需设置 `SP_TEST_SERVER_BIN`，跳过即表示未执行），
但平台不自动派发执行单、不自动入账、不自动训练或部署。
物理交接、现场采集、线上反馈、主动学习和复采仍按 `MANUAL_OFFLINE` 验收；
反馈→计划→交接→新批次的跨阶段对账和真实物理批次尚未形成联合验收证据，
不能因路由存在就标为运行闭环完成。训练运行、评估、候选确认和 Orin 部署验证由外部平台执行，
`MANUAL_OFFLINE` 只表示外部交接与证据回流，不是本平台待实现功能或集中 API backlog。
血缘查询已实现，但验收未闭环，不能把能力存在写成验收通过。

因此，本规范区分两个结论：

1. **设计闭环完成**：每阶段都有人工或 API 入口、输入/输出、稳定 ID、固定版本、责任人、失败处置、
   验收证据和下一阶段引用；人工阶段可以用文件、登记表、USB 或现场记录完成。
2. **运行闭环验收完成**：第 10 节的场景已经按真实批次执行，并且每个阶段都有可复核证据。
   没有现场证据时只能说设计完成或待执行，不能说运行闭环已完成。

全链路只有在以下条件同时满足时才能标记 `COMPLETE`：

1. 每个阶段均为 `CURRENT` 或有可审计的 `MANUAL_OFFLINE` 证据；
2. 引用链从 `collection_task_id` 到实际 `service_run_id` 和反馈 revision 完整；
3. 训练快照、模型候选、release、deployment 和线上运行身份全部固定摘要；
4. 失败、部分成功、乱序、缺失、损坏、冲突、修订和回滚场景均有验收记录；
5. 下游没有使用 `latest`、预期配置、未知分母或未确认的缺失证据；
6. 物理交接、训练、部署和反馈的人工记录可由责任人和时间复核。

## 12. 文档维护和变更门槛

新增阶段、ID、状态、摘要口径、能力入口或验收场景时，必须同时更新本文和对应专项文档。
新增跨阶段字段必须说明来源、版本、摘要范围、缺失语义、修订关系和兼容策略。专项实现未完成前，
不得把 `DESIGNED` 或 `BLOCKED` 改写为 `CURRENT`。
外部训练/部署平台增加或调整其内部步骤时，只需同步其交接证据字段，不在本文或本平台形成实现待办。

## 13. MVP 边界与当前可验收范围

联合验收先冻结一个可复核的 MVP 边界，再逐阶段扩展。这里的 `MANUAL_OFFLINE` 表示人工/离线
路径已经定义了可执行的输入、输出、责任、固定引用和验收证据；不表示平台已有集中 API、自动调度
或自动查询能力。设计完成可以先通过该路径成立，平台接线另按实现状态跟踪。

| 范围 | 当前状态 | 本阶段允许的结论 | 完成门槛 |
|---|---|---|---|
| `INGEST → TRANSFORM → ANNOTATE_QC` | `CURRENT` | 可用真实后端、契约和文件证据联合验收 | 每个输入包的接收、转换、标注/QC/审核引用完整 |
| `HANDOVER` | `MANUAL_OFFLINE` | 可验收 USB/人工交接登记、摘要和责任人 | 交接单、介质摘要、交接双方和时间齐全 |
| `TRAIN_SNAPSHOT` | `MANUAL_OFFLINE`（平台在线快照/导出已实现） | 可按固定快照包、Manifest 和人工签收验收；平台 API/CLI 可生成并导出固定快照 | 快照、划分、QC/审核引用和交付摘要齐全 |
| `TRAIN_RUN` | `MANUAL_OFFLINE`（外部平台） | 可登记外部人工训练、评估和输出摘要；本平台不执行训练 | 外部操作员、训练机、输入快照、输出清单和失败记录齐全 |
| `DEPLOY` | `MANUAL_OFFLINE`（外部平台） | 可按外部 Orin 安装、自检、切换和回退 SOP 验收；本平台不执行部署 | 实际加载身份、设备、操作和 `service_run_id` 齐全，且由外部回流 |
| `ONLINE_FEEDBACK` | `MANUAL_OFFLINE` | 可登记人工导出的线上反馈 | 反馈期间、实际 `service_run_id`、分母和文件摘要齐全 |
| `ACTIVE_LEARNING → RECOLLECT` | `MANUAL_OFFLINE`（计划/固定反馈 API 已实现） | 可人工核对库存、确认计划、交接和采集任务；平台 API 可登记计划来源并回写固定结项反馈 | 计划确认、差异记录、交接和下一批回流齐全；跨阶段对账与现场批次仍待执行 |

外部平台的训练与 Orin 运行验收属于交接证据，不等于本平台功能验证；本平台只验证所选数据、快照、
回流证据、血缘和人工计划的可复核性。本平台不因外部证据存在而新增集中训练/部署 API 待办。

按“人工/离线是正式路径”的设计评审口径，本规范已经把采集、交接、存储、转换、标注/QC、快照、
训练、部署、线上反馈、主动学习和复采串成可追溯闭环。当前剩余工作是执行真实批次、补齐现场证据，
并完成反馈→计划→交接→新批次的跨阶段对账和物理批次联合验收。人工采集任务、计划来源（`cv=19`）
和固定结项反馈端点已经实现，但平台仍不自动派发、训练或部署；外部训练/部署接线不在本平台范围。
这些工作不构成必须自动化的阶段设计缺口。

在所有阶段满足第 11 节的完整条件前，发布说明只能表述为“存储链路 MVP 已验收”或“人工离线
闭环设计已完成，现场证据待登记”。满足第 11 节后，可以将全链路标为 `COMPLETE`，但发布说明
必须继续注明训练、部署、反馈、主动学习和采集任务通过人工/离线路径完成，不表述为自动闭环。

## 14. 标准交付与验收模板

### 14.1 通用阶段交付信封

每个阶段交付一条不可变的记录。下面字段是跨阶段最小集合；专项文档可以增加字段，但不得改变
字段含义或把阶段内部编号替代稳定 ID。

```json
{
  "stage_id": "INGEST",
  "schema_version": 1,
  "status": "READY",
  "record_id": "<stable-record-id>",
  "revision": 1,
  "created_at": "2026-10-16T03:00:00Z",
  "observed_at": "2026-10-16T03:01:00Z",
  "owner": "<principal-or-operator>",
  "input_refs": [{"id": "<id>", "revision": 1, "digest": "<sha256>"}],
  "output_refs": [{"id": "<id>", "revision": 1, "digest": "<sha256>"}],
  "manifest_digest": "<sha256-or-null>",
  "files": [{"path": "relative/path", "size": 0, "sha256": "<lowercase-sha256>"}],
  "external_refs": [],
  "failure_reason": null,
  "retry_of": null,
  "supersedes": null,
  "evidence_level": "CONTRACT_TEST",
  "acceptance_id": "JA-<stage>-<number>"
}
```

信封的 `status` 只能取本文第 5 节定义的状态。部分成功必须在 `output_refs` 逐项登记结果，不能
只在备注中写一个总数；失败重试沿用业务身份并产生新的尝试记录；内容修订增加 `revision` 和
`supersedes`，不得复用旧记录的幂等键。

### 14.2 采集批次与交接模板（`COLLECT`、`HANDOVER`）

```yaml
stage_id: COLLECT
collection_task_id: <task-id>
execution_order_id: <execution-order-id>
collection_batch_id: <batch-id>
episode_ids: [<episode-id>]
robot_id: <robot-id>
operator_id: <operator-id>
task_scene_revision: <task-or-scene-revision>
control_source: teleop|other-declared-source
result: complete|partial|failed
raw_files:
  - path: relative/path
    size: 0
    sha256: <lowercase-sha256>
missing_items: []
conflicts: []
attempt_count: 1
handover_ref: <handover-id-or-pending_reference>
```

采集验收至少核对执行单、批次、Episode、原始文件摘要、操作员和交接登记。成功项可进入平台
接收；缺失或损坏项逐项标记 `MISSING`/`INVALID`；同批次重传同内容返回原事实，同身份异内容
转为 `CONFLICT`。交接登记必须写明介质摘要、发送方、接收方、时间和未满足项。

### 14.3 训练快照模板（`TRAIN_SNAPSHOT`）

```yaml
stage_id: TRAIN_SNAPSHOT
snapshot_id: <snapshot-id>
source_packages:
  - package_id: <package-id>
    version: <version>
    manifest_digest: <sha256>
episode_manifest: <relative-path-and-sha256>
splits_revision: <splits-revision>
splits:
  train: {path: relative/path, sha256: <sha256>, count: 0}
  validation: {path: relative/path, sha256: <sha256>, count: 0}
  test: {path: relative/path, sha256: <sha256>, count: 0}
qc_refs: [<qc-package-id/revision>]
review_refs: [<review-id/revision>]
payload_index: <relative-path-and-sha256>
checksums_file: <relative-path-and-sha256>
raw_hdf5_included: false
admission: ready|partial|rejected
```

快照验收必须能够从 `snapshot_id` 反查所有包版本、Manifest 摘要、Episode 清单、划分修订、QC
和审核结论。缺文件、摘要不一致、重复 Episode 或划分泄漏时，快照只能为 `INVALID`、`PARTIAL`
或 `REJECTED`，不得进入训练运行；快照封口后任何修正都产生新 `snapshot_id` 或新 revision。

### 14.4 模型候选与部署模板（`TRAIN_RUN`、`DEPLOY`）

```yaml
stage_id: DEPLOY
snapshot_id: <snapshot-id>
run_id: <run-id>
attempt_id: <attempt-id>
evaluation_id: <evaluation-id>
candidate_id: <candidate-id>
release_id: <release-id>
runtime_id: <runtime-id>
deployment_id: <deployment-id>
service_run_id: <actual-service-run-id-or-pending_reference>
device_id: <target-device-id>
target_release_id: <release-id>
previous_release_id: <release-id-or-null>
runtime_manifest: <relative-path-and-sha256>
model_files: [{path: relative/path, size: 0, sha256: <sha256>}]
install_state: pending|installed|failed
readiness_state: pending|passed|failed
switch_state: pending|committed|rolled_back
rollback_ref: <compensation-record-or-null>
actual_loaded_identity: <runtime-and-model-digest-or-missing>
```

训练运行只允许引用冻结快照和 `splits_revision`；候选必须带实际检查点、训练配置和评估报告摘要。
发布和部署验收必须同时核对依赖、归一化统计、映射、运行时清单、设备、切换结果和实际加载身份。
安装失败不得产生可用 `service_run_id`；回退选择旧的不可变 release 后，必须新建补偿记录和新的
`service_run_id`，历史部署记录保持不变。
本模板是外部平台的交付证据格式，本平台只登记与核对，不代为安装、切换或回退。

### 14.5 线上反馈模板（`ONLINE_FEEDBACK`）

```yaml
stage_id: ONLINE_FEEDBACK
feedback_id: <feedback-id>
feedback_revision: 1
service_run_id: <actual-service-run-id-or-missing>
release_id: <release-id-or-missing>
deployment_id: <deployment-id-or-missing>
evaluation_period: {from: <timestamp>, to: <timestamp>, timezone: UTC}
task_scene_scope: <fixed-task-scene-revision>
metrics:
  numerator: 0
  denominator: 0
  ambiguous: 0
  missing_identity: 0
episode_refs: [<episode-id/revision>]
files: [{path: relative/path, size: 0, sha256: <sha256>}]
transfer_id: <offline-transfer-id-or-null>
gaps: []
plan_ref: <plan-id/revision-or-pending_reference>
```

反馈必须固定模型、任务/场景、统计期间、数据范围和指标口径。实际运行身份缺失、分母不完整、
`ambiguous` 或独立测试数据必须进入 `gaps`，反馈可以保存但不得作为完整主动学习依据。反馈修订
生成新 `feedback_revision`；确认后的计划、交接和下一轮采集任务必须分别引用该 revision。

### 14.6 推理验证报告最小契约

线上或离线验证报告是可审计的结果记录，不能只交付一个成功率数字。报告至少包含以下字段：

```yaml
report_id: <evaluation-or-validation-report-id>
report_revision: 1
schema_version: 1
source_refs:
  snapshot_id: <snapshot-id-or-null>
  candidate_id: <candidate-id-or-null>
  release_id: <release-id-or-null>
  runtime_id: <runtime-id-or-null>
  deployment_id: <deployment-id-or-null>
  service_run_id: <actual-service-run-id-or-missing>
evaluation_period: {from: <timestamp>, to: <timestamp>, timezone: UTC}
scope: {task_revision: <revision>, scene_revision: <revision>, data_watermark: <watermark>}
metrics:
  success: {numerator: 0, denominator: 0}
  partial_success: {numerator: 0, denominator: 0}
  failure: {numerator: 0, denominator: 0}
  ambiguous: {numerator: 0, denominator: 0}
episode_refs: []
evidence_files: [{path: relative/path, size: 0, sha256: <sha256>}]
gaps: []
supersedes: null
```

报告只能引用实际观察到的 `service_run_id`；若运行身份缺失，必须填 `missing` 并在 `gaps` 说明，
不能用目标 release 或预期配置补齐。指标必须同时给分子、分母和排除项，`ambiguous` 单独计数；
分母不完整、任务/场景映射缺失或独立测试数据混用时，报告保持可保存但不具备完整计划选择资格。
报告修订生成新 `report_revision`，并保留 `supersedes`、修订原因和修订人；其摘要和文件清单仍遵循
第 4 节规则。
该报告可来自外部训练/部署平台；离线 test 或自检结果不得直接作为主动学习/复采的规划质量指标，
只有固定身份、完整分母且可用的验证证据才能进入人工计划。

## 15. 统一血缘记录最小字段

跨阶段关系使用独立、不可变的血缘记录；它既不替代源对象，也不以“当前最新记录”填补缺失引用。

| 字段 | 要求 |
|---|---|
| `relation_id` | 血缘记录稳定 ID，修订不复用 |
| `relation_type` | 例如 `contains`、`derived_from`、`validated_by`、`consumed_by`、`deployed_as`、`used_by` |
| `from_id` / `from_revision` | 上游稳定 ID 和固定 revision |
| `to_id` / `to_revision` | 下游稳定 ID 和固定 revision |
| `source_file` / `source_locator` | 产生关系的相对路径、记录位置或 API 事实 |
| `package_id` / `version` / `manifest_digest` | 包级来源存在时必须填写 |
| `sha256` | 关系记录或来源证据摘要，小写十六进制 |
| `observed_at` / `created_by` | 观察时间和责任主体 |
| `evidence_level` | 第 10 节定义的证据等级 |
| `gap_status` | `none`、`pending_reference`、`missing`、`invalid`、`conflict` |
| `supersedes_relation_id` | 修订关系；没有修订时为 `null` |

血缘记录禁止使用 `latest`、预期配置或未验证的名称替代固定版本。引用乱序时先保存事实并设为
`pending_reference`；源文件删除或过期只改变可用性，不删除 `relation_id`、摘要和历史关系。

采集闭环按同一项目内的固定计划修订追溯。任务修订以其保存的计划引用为准，执行单以签发时绑定的任务
修订为准，结项以其保存的任务引用、执行单处置和 Episode 证据摘要为准。改派、重开或计划取消后，
旧引用仍用原修订核对。验收记录分别核对计划建议、实际交付、结项合格、快照收录和训练运行读取证据。
每一步使用该阶段的权威记录，缺失或无法核对的步骤保留缺口。

## 16. 联合场景编号和最小断言

专项文档可以增加本阶段场景，但以下编号必须保持稳定，验收记录的 `scenario_id` 直接使用这些值。

| 场景 ID | 阶段 | 场景 | 终态断言 | 最低证据 |
|---|---|---|---|---|
| `JA-COLLECT-001` | `COLLECT` | 正常采集与交接 | 批次、Episode、文件摘要和交接可反查 | `MANUAL_OFFLINE` |
| `JA-COLLECT-002` | `COLLECT` | 部分成功/缺失 | 完整项登记，失败项逐项 `MISSING`，不冲抵目标 | `MANUAL_OFFLINE` |
| `JA-COLLECT-003` | `COLLECT` | 乱序到达 | 事实先登记，补齐引用后复核，不替换版本 | `CONTRACT_TEST` |
| `JA-COLLECT-004` | `COLLECT` | 同身份异内容 | `CONFLICT`，旧证据保持可查 | `CONTRACT_TEST` |
| `JA-COLLECT-005` | `ACTIVE_LEARNING → COLLECT` | 固定修订追溯 | 按计划修订核对任务、执行单和历史结项，结果受项目授权约束，截断可识别 | `REAL_BACKEND` |
| `JA-SNAPSHOT-001` | `TRAIN_SNAPSHOT` | 正常封口 | 快照、划分、QC/审核和摘要完整 | `STATIC_REVIEW` |
| `JA-SNAPSHOT-002` | `TRAIN_SNAPSHOT` | 缺失/损坏 | `MISSING` 或 `INVALID`，不进入训练 | `CONTRACT_TEST` |
| `JA-SNAPSHOT-003` | `TRAIN_SNAPSHOT` | 划分隔离 | Episode 不跨集合重复，统计口径固定 | `CONTRACT_TEST` |
| `JA-SNAPSHOT-004` | `TRAIN_SNAPSHOT` | 合法修订 | 新 revision 带 `supersedes`，旧快照仍可查询 | `STATIC_REVIEW` |
| `JA-DEPLOY-001` | `DEPLOY` | 安装、自检、切换成功 | 实际 `service_run_id` 与加载摘要一致 | `MANUAL_OFFLINE` |
| `JA-DEPLOY-002` | `DEPLOY` | 依赖或自检失败 | 不产生可用服务实例，失败原因可追溯 | `MANUAL_OFFLINE` |
| `JA-DEPLOY-003` | `DEPLOY` | 崩溃与回退 | 新补偿记录、新 `service_run_id`，历史不覆盖 | `MANUAL_OFFLINE` |
| `JA-DEPLOY-004` | `DEPLOY` | 过期/并发切换 | 拒绝过期操作，保留冲突和目标版本 | `CONTRACT_TEST` |
| `JA-FEEDBACK-001` | `ONLINE_FEEDBACK` | 正常反馈 | 反馈可绑定实际运行并进入计划引用 | `MANUAL_OFFLINE` |
| `JA-FEEDBACK-002` | `ONLINE_FEEDBACK` | 模糊/部分分母 | 保留反馈并标记缺口，不生成完整结论 | `CONTRACT_TEST` |
| `JA-FEEDBACK-003` | `ONLINE_FEEDBACK` | 缺少实际运行身份 | 反馈保留，`service_run_id` 为缺口，不绑定预期配置 | `CONTRACT_TEST` |
| `JA-FEEDBACK-004` | `ONLINE_FEEDBACK` | 重传/冲突 | 同内容幂等，异内容 `CONFLICT` | `CONTRACT_TEST` |
| `JA-FEEDBACK-005` | 全链路 | 反馈→计划→交接→采集 | 每条引用固定 revision，下一批重新过接收和准入 | `STATIC_REVIEW` |
| `JA-FEEDBACK-006` | `ONLINE_FEEDBACK` | 独立接收端重复投递完整 Episode | 同项目同身份同原始内容复用首次原始包版本和 Manifest 摘要，异内容冲突，服务重启后结果可复核 | `REAL_BACKEND` |

每个场景执行后都要按第 10 节记录输入摘要、输出摘要、失败原因和后续动作；未执行场景保持
`NOT_EXECUTED`，不得用文档存在或接口返回成功替代现场证据。



## AI 专项实施与验收补充（2026-11-10，未实施）

[AI实施规格v1.1](ai-annotation-qc-design.md)已冻结Profile、双协议、显式输出模式、公网端点批准、
自动分窗、窗口checkpoint、草稿导入/正式采纳及finding确认契约。CAP-AI三项仍为DESIGNED。
专项§15保留JA-AI-001至017的原有身份，并扩展协议、窗口、时间、预算、租约、取消、恢复、
草稿/提交原子性、轮次、网络、轮换、引用保护、升级、页面和真实模型场景018至033。
场景的完整ID以专项表为准；当前运行场景全部NOT_EXECUTED，Schema与示例校验仅算文档契约检查。

统一验收须分别记录C++/HTTP、Worker模拟服务、真实后端浏览器、分布式恢复和真实模型证据。
导入草稿不等于正式采纳，单独finding ack不等于人工审核通过，模型2xx不等于训练准入。

## 血缘专项实施与验收补充（2026-11-10；2026-11-24 回填：代码已实现，验收未闭环）

[血缘实施规格v1.4 §9–17](data-lineage-design.md#9-首版闭环权责与公共规则)、
[Schema](contracts/lineage-v1.schema.json)和[合成样例](examples/lineage-v1/README.md)
已冻结字段、18项解析器、28种关系及方向、HTTP、权限/幂等/CAS、导入租约、补关联、人工处理、
历史水位与报告、StorageEngine事务/outbox、cv=11门控、恢复、离线check/pack和Web行为。
CAP-LINEAGE 的能力状态为 CURRENT（代码/API 已实现）；SPEC_FROZEN 只表示开发依据完成，验收未闭环项见[实施状态](lineage-implementation-status.md)。

首版允许先登记run/checkpoint/release及交付100条的来源，实际使用未知；后补80条消费只确认这80条，
旧报告保持原结论。权重未回传与证据文件已删除分别显示，加载报告不代表平台独立验证或机器人当前状态。
内部事实自动登记，外部文件物理隔离交接后显式导入；不依赖主动学习或采集任务管理。

JA-LINEAGE-001至021的输入、断言和验证层次以专项§16为准，目前全部NOT_EXECUTED。
文档校验只验证样例形状、真实文件摘要、稳定标识、关系方向及预期，不构成后端或离线工具执行证据。
后续分别记录引擎/HTTP、离线命令、真实后端浏览器、分布式故障恢复和真实隔离机交接结果。
完整训练/部署验收继续遵守各专项要求，不能以最低来源登记材料代替。

2026-11-11补充[实施决策附录§17](data-lineage-design.md#17-引擎实施决策附录2026-11-11)：
JA-LINEAGE-001/006核对六类内部投影、QC完整单集摘要及排序/分片一致；004/017核对每种关系scope和角色；
012/014核对删除/停用不推进图水位，冲突关系与节点状态分开；019核对水位错误和JSON/CSV下载头。
对应[文档向量](examples/lineage-v1/README.md)已补齐，E/T/B/D/R验收仍为NOT_EXECUTED。
