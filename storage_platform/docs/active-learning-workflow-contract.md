# 主动学习人工工作流 v1：实现契约

本契约描述 [主动学习设计](active-learning-design.md) §8.2 的人工规划工作流 v1。外部训练、验证和采集方提供固定证据，平台负责校验引用、记录人工决定、冻结与交接；不执行训练、部署、排班或采集派发。实际可用性以集群能力响应为准；独立的只读检查见[检查接口](active-learning-feedback-intake-contract.md)。

外部交付文件的字段、证据边界和生成方式见[主动学习固定证据格式](active-learning-evidence-artifacts.md)。

## 接口与写入边界

前缀 `/v1/active-learning`。`GET /capability` 保留 `feedback_inspection_enabled`，仅在本后端支持完整工作流且集群兼容时报告 `enabled=true`。下列写操作由当前项目会话执行，要求 `data.manage` 和写权限；Cookie 过 CSRF，程序会话使用 Bearer，不接受旧项目令牌。服务端从会话取得项目、操作者和时间，不采信请求正文里的权限、评审人、状态、摘要或返回名单。读接口要求 `data.read`，草稿和未公开证据记录另需管理写权限；不可访问的跨项目资源始终按不存在处理。

| 路径 | 方法 | 请求要点 | 返回 |
| --- | --- | --- | --- |
| `/feedback` | POST | `artifact` 固定文件引用，人工核对 `review_reason` | 不可变报告版本；检查状态/原始来源和缺口。已明确独立测试仅供审计 |
| `/feedback`、`/inventories`、`/plans` | GET | `limit` 默认 50（1–200）、`cursor` | `items`, `next_cursor`；仅返回有权访问的记录 |
| `/inventories` | POST | `artifact` 固定库存文件引用，`review_reason` | 固定库存身份、来源范围/水位、证据缺口及逐项分类 |
| `/plans` | POST | `expected_revision:0`、`inventory_id`、`feedback_refs`、`groups` | 含系统生成名单和额度的第 1 版草稿 |
| `/plans/{id}` | GET | 可选 `revision`；不指定时返回有权查看的最新版本 | 计划及生效状态；冻结正文与附件/状态记录分列 |
| `/plans/{id}/revisions` | POST | `expected_revision`、新草稿内容、`change_reason` | 新的草稿版本；不撤销已确认版本或已有工作 |
| `/plans/{id}/confirm` | POST | `expected_revision`、`reason` | 固定名单摘要和人工确认；不替换过期或冲突项 |
| `/plans/{id}/cancel` | POST | `expected_revision`、`reason` | 追加取消事件；曾经占用的工作不得自动重新分配 |
| `/plans/{id}/records` | POST | `expected_revision`（精确已确认版本）、`kind`、`reason`、固定 `artifact` 或 `handover` | 追加交接、回执或执行结果证据；不改写固定计划 |
| `/plans/{id}/export` | GET | `revision`（已确认版本） | 可离线传递的 JSON（固定正文、摘要及独立登记的附件） |

`artifact` 为 `{package_id, version, manifest_digest, path, sha256}`。包必须已发布且属于当前项目，校验读取的实际字节。登记可留证据缺口，但不得把未核查的版本当成涵盖完整范围。报告身份为 `feedback_id` + 正整数 `revision`；同身份同摘要重放、异摘要冲突。计划生成和确认使用同一固定名单，不跟随 `latest`。客户端收到冲突先重新读取、人工决定是否修订，不重试替换名单。

所有 POST 需要 `Idempotency-Key`；去重绑定项目、操作者、操作/资源和请求指纹；同一作用域内相同键不同请求返回 409。状态未满足、预期版本不符或同源工作已占用返回可诊断 409；缺少权限 403，记录不存在 404，字段或固定证据无效 400/422，记录和组件能力不就绪 503。响应沿用 `error.code/message/request_id` 与可选 `error.details`。不在读取表示中把「已声明」写成「已查证」。单次输入和生成名单有硬上限，不以截断名单断言短缺。

## 证据与规划

- 报告登记使用原文件的来源、模型身份、任务×场景、口径和指标；报告之间不聚合出统一得分。模型、名单、协议、映射等引用仍须逐项查验，缺失或独立测试不得支持 `weak`/`regressed`，不能变更 `dataset_role` 规避。人工 `not_evaluated` / `insufficient_evidence` 只建议补验证。
- 库存文件须显式声明本次可覆盖范围、参考模型、实际候选名单与逐项来源，平台固定接受时间和登记水位，复核原始/派生项目和固定身份、任务/场景、同源、采集时间及质量／成功纯遥操依据。库存不是全项目或机器人本地数据全集。
- 训练使用依赖固定的实际消费记录及参考检查点父链；快照成员不等于已用。不足以闭合时未命中为 `unknown`。隔离来源同时覆盖本项目当前批次/同源划分与固定外部评估成员名单；未解决同源别名或保护成员时阻止确定性选择。
- 人工分组字段：`task_id`、`scene_id`、`assessment`（`kind`、`reason`；`regressed` 另需 `compare_to: {feedback_id, revision}`）、`priority_order`、非负整数 `annotation_quota`、非负整数 `recollection_target`。本次依据报告由 `feedback_refs` 固定；正标注额度要求报告固定成员名单与库存中一份受保护名单的完整引用一致。两类额度独立。系统生成 `batch_round_robin_v1` 名单、复用建议、各项排除原因和短缺；不放宽质量/隔离，不从缺口推算复采目标。草稿可修订并反复预览；确认时对固定证据和当前数据状态再校验。分组仍拒绝 `condition_id`、`condition_ref`、`condition_target`；当前额度范围只到 `task_id`×`scene_id`。
- 交接/结果追加绑定确认版本、项目、操作者、时间和证据。执行方声明合格数不直接计作合格示范；不把上传、交接、提交、快照包含当成质量通过或实际训练使用。

### 复采提案承接

`plan-create` 和草稿修订可提交 `proposal_ref: {preview, proposal_digest}`。`preview` 是原四字段预览请求，摘要使用选中分组的 `groups[].proposal_digest`。服务端重跑预览决定类别：`recollect_demo` 走 cv41 复采提案，`annotate_existing` 走 cv43 待标注提案；客户端不能自选，类别与额度不符按 `invalid_evidence` 拒绝。提案固定一个有正建议的薄弱分组，计划须匹配预览的库存与反馈版本，服务端将提案引用和派生的 `proposal_binding` 写入不可变计划正文。仅修改草稿时也须提交固定提案引用。

创建、修订及确认提案需要 `data.manage` 和 `training.deliver`。确认时重算预览和固定依据，在同一状态机批次登记计划确认、提案承接和分组额度。同一项目的同一提案摘要仅承接一次。cv41 复采提案带 `instruction`、正 `recollection_target` 且 `annotation_quota` 为零，确认后建立 task×scene 采集承诺；只有已确认计划通过绑定正文摘要的 `plan_ref` 进入采集任务，确认采集任务才分配额度。cv43 待标注提案 `recollection_target` 为零、`annotation_quota` 为正且无 `instruction`，确认只按原计划流程预留精确候选，不创建采集任务或复采承诺，也不把文件发布视作标注完成；其后续仍走既有正式标注、质检/审核和训练准入状态机。复采交接和结果登记分别通过采集执行单与结项反馈。精确重放可返回首次提交结果。[训练回传与复采设计](active-learning-recollection-design.md)

已确认的提案计划详情与导出返回 `recollection_work_items`：`status=available` 时给出绑定 `plan_ref` 的 `task_count`、`settled_task_count`、`unsettled_task_count`、`items`、`truncated`、`max_items`；`items` 最多 128 条，超出只截断明细并置 `truncated=true`，计数仍覆盖全部匹配任务。项目内扫描超过 4096 个任务、分页失败或任一记录损坏/引用不一致时返回 `status=unavailable` 和空 `items`，失败关闭，不得按零任务或已结清推断该计划范围。

人工交接或回执（`kind=handover` / `receipt`）未附文件时，传 `handover: {work_type, recipient, manifest_sha256}`，其中 `work_type` 为 `annotation` 或 `recollection`，`manifest_sha256` 必须等于该确认版本的 `selection_digest`。其余结果记录需要固定 `artifact`，文件内的计划编号和修订号必须与请求绑定的确认版本一致。确认过的旧版被新版取代后，仍可针对旧版登记其实际交接结果，不改写旧版计划内容或重复分配工作。

`annotation`、`quality`、`training`、`validation` 分别接收该类型的固定证据，不使用复采结果的采集任务／尝试列表字段。
见[类型化结果记录](active-learning-evidence-artifacts.md#41-标注质量训练和后续验证结果)。

复采结果须通过固定原始/派生版本、实际采集与控制证据、现行 QC/审核和训练准入核对，才可能计入该组目标。采集时间须晚于绑定版本的确认时间且早于登记时间；同一秒无法确认先后时不计入。提交时再次核对同一审批依据及当前平台批次/同源划分；已在库存、已训练、被隔离或重复计入的 episode／同源数据不重计。结果登记、计数及去重记录原子写入。无可核验证据的结果保留为待补或不计入，外部声明不直接计入目标。

### 复采入账后的复核

负责人可对已入账的交付调用 `POST /v1/active-learning/plans/{id}/records`，传
`{kind:"recollection_recheck", expected_revision, record_seq, reason}`。其中 `record_seq` 是该确认版原复采交付的序号；不接受自填结论或替换文件。
服务端读取原固定证据并重新核对当前质量和隔离状态，追加独立的 `recollection_recheck` 记录（`target_record_seq`、逐项 `checks`、复核人和时间）。
守卫变化时返回冲突或保留待复核状态；不会回写原计划、交付、计数流水，也不会释放同源去重占用。

计划详情和导出在 `recollection_progress` 分列 `historical_qualified_count`（原 `qualified_count` 同义）、
`current_valid_count`、`current_invalid_count`、`current_unknown_count`、`current_remaining_target`。
已入账但依据已变化、尚无匹配复核的条目计入未知，不宣称仍然有效；只要有未知，当前剩余目标为 `null`，
历史差额另见 `historical_remaining_target`。详情与导出的 `remaining_target` 表示当前差额。

复采数据首次纳入冻结快照时，新固定的批次和同源 split 会使此前的守卫过期。用原交付的 `record_seq` 重新核对即可确认它在当前划分下是否仍有效。

若当前 QC/审核只是待处理（包括 `NEEDS_CONFIRMATION`、`RETURNED`、`QC_FAILED`）或无法读取，复核结果为 `unknown` 而不是失效；只有原固定证据重核一致且服务端
权威质量状态明确进入 `QUARANTINED` 隔离/拒绝，才能记录 `invalid`。当前批次/同源 split 暂时不可读时也是 `unknown`，绝不将读取错误当作 `train` 或失效。原交付文件暂不可读、
守卫冲突、计划版本不匹配或映射不唯一均不得据此销账。

## 复制和升级

人工计划 Raft 命令 `active_learning_v1` 继续使用 cv=14。类型化结果追加使用独立命令
`active_learning_typed_result_v1`（cv=15），复采复核追加使用 `active_learning_recollection_recheck_v1`（cv=16）。旧命令按原语义重放。混跑期间，只有全部已提交
voter 与 learner 支持所需命令且没有冲突的成员变更才放行相应写入；cv14 节点未全部升级时，类型化结果写入拒绝，
不会回退到复采解析。预留的 cv12/13 不被启用，也不能用 `>=12`／`>=13` 推断已支持相应协议。
apply 再核对项目权限、预期版本、引用及工作占用；业务冲突不写半条记录。确认、审计与工作占用同批落盘；
apply 不重新解析外部文件或做 Blob I/O。水位到达新版本后，不得原地降级到不认识该版本的二进制。

提案承接使用两个独立 op/能力：复采提案 `active_learning_proposal_v1`（cv=41）保持历史 8 字段绑定形状与重放语义，`recollection_proposal_enabled` 仅表示该 op 可用；待标注提案 `active_learning_annotation_proposal_v1`（cv=43）使用扩展绑定，`recollection_annotation_proposal_enabled` 仅表示 cv43 可用。两者都要求全部成员支持对应版本且无在途成员配置，不能用 `>=41` 或 `>=43` 互相推断。既有人工标注额度和采集命令语义不变。

提案计划取消与采集结算使用 cv=42（`recollection_settlement_enabled`）。取消前该计划的全部绑定采集任务必须已结清：执行单安全结束（已报告完成或已确认取消）、待处理回流/交付已处置、每个合格批次已通过固定结项反馈入账（credited/receipted）并完成额度结算；仍有未结清任务或扫描不可读（项目内超过 4096 个任务也按不可读）返回 `recollection_conflict`。计划取消不代替执行方确认，也不修改已确认计划、提案承接记录或同源信用。若旧版本已先取消计划，已确认但未派单的采集任务仍可在升级后撤销并结算。待标注提案没有采集任务或复采承诺，取消不释放采集额度。
