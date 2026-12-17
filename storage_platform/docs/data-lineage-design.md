# 数据血缘追溯：业务设计与首版实施规格

**方案性质：业务设计、交换契约与首版实施规格。状态：DESIGNED / SPEC_FROZEN。**

**本文为设计规格；首版实现与验收边界见文末实施状态及[实施状态](lineage-implementation-status.md)。**

**设计日期：2026-10-14。**

**文档版本：v1.4，实施规格更新：2026-11-11。**

首版决策和执行契约见 §9–17，机器定义见 [Schema](contracts/lineage-v1.schema.json)，
完整离线交付、查询及错误样例见 [合成样例](examples/lineage-v1/README.md)。
§1–8 保留业务解释和各端字段背景；涉及首版范围、最低回传要求、接口或并发时，以 §9–17 为准。
§17冻结身份规范化、QC摘要、关系约束和生命周期等实施决定；与前文概括有差异时以该附录为准。
SPEC_FROZEN 表示可以按本契约开发；解析器、离线工具、血缘 API 和页面已实现（2026-11-24 回填，cv=11），但 E/T/B/D/R 运行验收仍未全部执行；已实现不等于已验收。

**主动学习关联更新日期：2026-10-15。**

**采集任务管理关联更新日期：2026-10-15。**

关联文档：[训练流水线设计](training-pipeline-design.md)、
[线上 Episode 回流设计](online-episode-feedback-design.md)、
[Orin 本地模型部署设计](model-deployment-design.md)、
[物理隔离闭环方案](isolated-data-loop-design.md)、
[主动学习设计](active-learning-design.md)、
[采集任务管理设计](collection-task-management-design.md)、
[标注数据契约](annotation-data-contract.md)、
[HTTP API](api.md)、[存储引擎设计](store-design.md)。

## 1. 目标、职责与实施边界

首版设计平台侧的 **Web 页面与查询 API**，回答两个问题：

1. 这次线上任务用了哪个实际服务实例和模型？该模型来自哪个候选、检查点、训练运行及数据版本？
2. 某份原始数据或标注被发现有问题后，哪些快照、运行、评估、候选、发布版本及已收到的机器人记录与其有关？

查询输出包含来源证据、断点和资料可用性。影响清单交由人工处置，不自动禁用模型、重训、回滚或远程部署。
“有关联”不等于“造成失败”；模型训练使用某个样本不能证明该样本导致线上失败。
离线回传的机器人状态只能说明某时刻观察到的事实，不能声称机器人当前仍运行该版本。

| 责任方 | 必须提供或管理的内容 | 本文不规定的内容 |
| --- | --- | --- |
| 采集端及外部控制桥 | 稳定尝试身份、真实任务/控制来源、结果/异常、实际使用的推理会话绑定 | 采集器内部实现、控制算法、机器人运动授权 |
| 平台及转换/QC/审核组件 | 入库映射、固定版本、转换报告、标注/QC/审核证据、血缘登记和查询 | 不通过血缘自动改变训练准入或业务审核结论 |
| 训练端 | 固定快照、配置/环境、实际数据使用、检查点、评估、候选确认记录 | 训练框架内部埋点实现、训练调度 |
| 外部模型适配及部署工具 | 原生检查点到 Orin 产物的来源、release/runtime、操作和服务实例记录 | 推理转换算法、优化方法、远程控制 |
| 部署的推理程序 | 实际加载身份、加载/自检/就绪及故障记录、供采集端绑定的会话身份 | 模型预测算法、逐帧全量日志系统 |

外部端的内部实现由各项目负责；本设计定义其**字段、记录时机和文件交付契约**。
训练执行/评估/候选、Orin 本地部署及验证执行均由物理隔离平台完成；本平台只接收、校验、登记其结果并提供血缘查询，不运行训练、不执行发布或任务效果验证。
尚未提供的字段形成明确缺口，保留已经收到的数据，不能宣称完整追溯已成立。
当前可复用包/版本/Blob、转换、标注和审核 API；本文的血缘登记、解析、索引和查询接口与页面已实现（cv=11，验收未闭环），但仅覆盖 §10 注册的内部适配器与外部记录类型，其他类型仍按缺口保留。
本文的集中解析和查询不扩展部署控制范围。

```mermaid
flowchart LR
    C[采集端与控制桥] -->|配套元数据与会话绑定| U[USB 交付与公开上传 API]
    T[离线训练端] -->|快照引用、使用记录、评估与候选| U
    D[Orin 部署工具与推理程序] -->|发布、部署、实际加载记录| U
    U --> P[平台固定包版本与证据文件]
    P --> I[后续证据解析与登记]
    E[转换、标注、QC 与审核证据] --> I
    I --> S[StorageEngine 血缘记录与可重建索引]
    S --> Q[后续查询 API 与 Web 页面]
    Q --> R[反向来源与正向影响报告]
    R --> H[人工调查及处置]
```

## 2. 实体身份、固定版本与关系

### 2.1 身份与粒度

所有实体、关系和证据均受 `project_id` 隔离；项目来自平台认证上下文，不能由交换文件指定后绕过授权。
首版粒度为 episode、固定包版本、标注/QC/审核记录、快照、运行、检查点、评估、候选、发布、部署操作及服务实例；
主动学习的反馈/计划和采集管理的任务/执行单/验收/结项属于后续扩展；
首版仅保留其原文件，不注册这些解析器或遍历这些关系，不以这些未实现模块作为首版依赖。
源帧/窗口用于定位和核对，不要求首版存储每次推理张量或计算样本梯度贡献。

| 实体 | 稳定身份或版本依据 | 说明 |
| --- | --- | --- |
| 采集/线上尝试 | `episode_id`，如 `robot_007/batch-a/attempt-000001` | 未保存尝试也有身份；重新导出不能重编号 |
| 原始或派生包 | `package_id` + `version` + `manifest_digest` | 版本号允许空洞，不遍历猜测 `1..latest` |
| 派生 episode | 派生包固定版本 + `episode_index` | 通过转换报告映射到机器侧 episode；索引不是全局 ID |
| 标注 | 包固定版本 + episode_index + `annotation_digest` | submission_id 在已有记录提供时一并保存，不能只引用当前标注状态 |
| QC | QC 包固定版本/报告条目 + 报告摘要 + 被检摘要 | 绑定规则、profile 等版本；保留 PASS/REVIEW/REJECT 和当时有效性 |
| 审核 | 所属包/episode + `review_id` / `review_seq` | 引用对应 QC/标注；ACCEPT 不把原 REVIEW 改成 PASS |
| 快照与划分 | `snapshot_id` + snapshot/splits 摘要 | 成员是固定名单，筛选表达式不是快照 |
| 训练运行与恢复 | `run_id`，运行内 `attempt_id` | 配置/数据变更建新运行；兼容恢复增加 attempt |
| 检查点与评估 | run/attempt/step + 检查点清单摘要；评估报告固定文件引用 | 同 step 不能替代内容摘要，评估必须指向实际检查点 |
| 模型候选 | `candidate_id` + 候选清单/批准证据 | 未批准的检查点仍可查询，不自动成为候选 |
| 发布与环境 | `release_id` / `runtime_id` + 各自清单摘要 | 组成变化建新身份，原生检查点和部署模型分别记录 |
| 部署与启动实例 | `deployment_id` / `service_run_id` | 重新启动或回滚不复用原启动实例 |
| 验证反馈与数据规划 | `feedback_id/revision`、`plan_id/revision` + 固定证据摘要 | 不与快照/训练运行混用，确认计划不代表执行 |
| 采集任务与分工 | `collection_task_id/revision`、`execution_order_id/revision` + 要求文件摘要 | 不与语义 task_id、真实采集批次或摆渡批次混用 |
| 采集验收与结项 | `acceptance_id/revision`、`closure_id` + 名单/依据摘要 | 平台合格及人工结项分别记录，不代表实际训练使用 |
| 物理交付 | `transfer_id` | 一次摆渡身份，相同实体可在不同批次重传 |

平台建立 `episode_id → 原始包/版本/文件 → 转换任务/结果包/episode_index` 显式映射。
同源组沿用 `source_group_id`，不同版本和派生片段保存原始来源及源帧/时间范围，不凭摘要相等自动合并业务身份。

### 2.2 关系类型与查询语义

每条关系都包含两端固定引用、关系类型、证据引用和校验状态。

| 关系 | 证据及含义 |
| --- | --- |
| `stored_as` / `converted_to` / `derived_from` | 入库登记、转换任务与报告、源帧映射；转换失败不产生成功结果关系 |
| `annotated_as` / `checked_by` / `reviewed_by` | 固定标注、QC 报告及追加审核记录 |
| `snapshot_contains` | episode 及证据版本被列入快照；不表示已经训练 |
| `consumed_for_train` / `used_for_val` / `used_for_test` | 实际使用记录，保留集合、窗口、次数和覆盖范围；三种用途不合并 |
| `excluded_from_run` | 被排除的数据及原因；不能据此声称模型训练使用了它 |
| `produced_checkpoint` / `evaluated_checkpoint` / `approved_as_candidate` | 对应运行产物、评估记录和人工批准 |
| `adapted_to_release` / `requires_runtime` | 候选到目标产物的适配记录、内容清单与环境依赖 |
| `targeted_by_deployment` / `loaded_by_service` | 目标操作与实际加载分别建关系，目标不能推导加载成功 |
| `used_by_episode` | 控制桥/采集端对实际被使用会话的绑定；仅运行同机服务不足以建立此关系 |
| `initialized_from` / `resumed_from` | 基座/父运行检查点和恢复来源；不能漏掉继承的模型来源 |
| `diagnostic_feedback` | 异常诊断与下一轮修标/补采事项；不当成模型参数训练依赖 |
| `informed_plan` / `selected_by_plan` | 固定验证反馈/人工决策指导某计划版本、计划选择固定 episode；属于意图及选择证据 |
| `delivered_for_plan` | 实际交付/标注或复采结果及与计划的差异；仍不表示 QC 合格或实际训练 |
| `requested_by_plan` / `assigned_by_order` | 计划分组指导采集任务、固定任务分配执行单；属于需求与分工，不证明实际采集 |
| `collected_for_order` / `accepted_for_task` / `closed_with_acceptance` | 实际尝试绑定、平台固定验收和人工结项依据；分别保留身份、版本及观察时间，不建立训练消费关系 |

上述规划、诊断及采集任务关系为扩展词汇；首版实际注册关系及方向见 §10，不包含这些扩展关系。
正常训练血缘和诊断反馈关系分别遍历，避免把“失败后指导补采”误判为原始失败轨迹参与训练。
从标注版本查询时，区分“该标注参与准入/筛选”和“作为训练目标或指令输入”；不能默认所有事件标注都用于损失计算。
同一版本变更不能自动影响使用旧版本的历史运行，须沿精确引用查找。

主动学习的报告、计划、交接和结果按[主动学习设计](active-learning-design.md)记录。
计划固定 reference_model_ref、反馈/库存版本与摘要、人工判断、两类额度、所选 episode 固定版本及理由；
确认后名单不可覆盖，修订保存新 revision、修订人/时间/原因及 supersedes 引用，实际结果独立追加。
登记时沿既有 evidence_ref 保存来源文件和记录位置，不另建重复训练或部署业务格式。
正向查询区分“作为验证案例影响了计划”“被计划建议选择”“实际交付”“快照包含”及“实际训练使用”；
规划关系不冒充模型参数依赖，也不因计划确认就自动派发、重训或部署。
实际交付后只能依据独立 snapshot/run/checkpoint 的消费记录建立训练关系，缺消费记录显示 unknown，
不能把它当作未使用；计划取消/替换也不抹去已经发生的工作与训练事实。
查询可同时列计划意图和实际结果差异，但不可将前者计入实际训练影响数量。

采集任务的版本、执行单和交付要求按[采集任务管理设计](collection-task-management-design.md)记录。
任务确认、执行方接收、现场报告完成、完整数据交付、验收合格及人工结项是独立事实。
支持从 episode 查询实际执行单及任务要求，或从任务正向查实际交付、固定验收、后续快照和真实训练使用。
任务要求或机器人计划值不能替代实际执行记录；离线取消、替换未获回执时不声称已停止。
任务/执行单绑定缺失时保留 gap，不按文件夹、文件名或当前最新版推断；合法补录/修正追加经办人与依据。
同源去重后的完成额度与实际交付工作量分别显示，结项后的证据失效保留当时依据并追加当前差异。
采集端现场传感器、关节等检测独立负责，本文不新增其健康检查报告的集中登记要求。

## 3. 证据、校验、修订与保留

### 3.1 来源与校验维度

证据引用至少包含固定包版本、Manifest 摘要、文件路径、文件 SHA-256 和记录定位。
定位支持整个 JSON、JSON Pointer、JSONL 行号；JSONL 行号从 1 开始，指向该摘要对应的固定文件。
平台已有审核记录可用固定 review_id/seq 定位，并保存未改写的导出证据及摘要。

| 维度 | 记录内容 | 不得推断 |
| --- | --- | --- |
| 生产端声明 | producer、程序版本、来源文件、声明的身份/时间 | 普通摘要不提供生产者身份认证或真实性证明 |
| 文件完整性 | `passed / failed / unavailable`，校验对象及时间 | 文件完整不意味着实际加载或使用行为真实 |
| 关联一致性 | `consistent / pending_reference / conflict / invalid`，检查依据及原因 | 引用存在不等于所有远端事实都经平台独立验证 |
| 资料可用性 | `available / deleted / missing / unreadable`，最后核查时间 | 曾经可读不保证现在仍能重放或复现 |
| 覆盖范围 | `complete / partial / unknown / not_applicable`，对应范围及原因 | 单条记录完整不等于整个闭环完整 |

线上 `deployment_ref.identity_status=verified` 仅表示生产端报告已完成实际会话绑定。
平台仍须展示自身文件和关联检查状态，不把该字符串提升为平台独立核实的事实。

字节 SHA-256、Manifest 摘要、LeRobot 文件集合摘要和语义内容摘要分别标明口径。
沿用转换报告的 `hdf5_digest`、`lerobot_digest`、`lerobot_content_digest`，不得互相替代或仅因语义相等合并实体。
训练检查点清单、部署 `model-files.json`、release 清单和 runtime 清单也分别记录，禁止统称一个模型 hash。

### 3.2 登记、乱序与修正

1. 经现有公开上传/发布 API 保存证据，固定版本；血缘登记只引用这些已保存文件，不读取机器人绝对路径。
2. 后续解析器核对项目、Manifest、实际条目、文件摘要、格式版本及必需字段；根据支持的业务格式生成关系，不接受客户端任意声称已验证的边。
3. 同批逐条登记，合法项可以接收；损坏/格式非法项列为 invalid，缺少被引用证据的合法项列为 pending_reference。
   清单承诺携带却缺失的文件是交付缺失；未随本批携带且明确声明的外部引用可以等待后续证据。
4. 引用的部署、训练或候选记录晚到时重新关联，并追加解析结果。原始文件与首次接收记录不改写。
5. 在同项目、同 producer 命名空间内，相同 record_id 和相同源内容摘要返回 already_received；不同内容记 conflict，不覆盖也不自动选择较晚一份。
   同一实体的后续合法事件使用新 record_id/序号；换 transfer_id 不创建新业务事实。
   同一不可变实体 ID 却声明不同内容摘要，即使使用不同 record_id 也登记 conflict；同一 episode 的不同原始内容不得覆盖。
   结果修正、后续状态事件与新标注版本按各自合法修订/版本规则处理，不误判成原始 HDF5 冲突。
6. 合法修订使用新 record_id，`supersedes_record_id` 指向旧记录，保存修订人、时间和原因；只允许修正同一主体的同类事实。
   不同主体/不相容并行修订进入人工冲突处理，不以文件时间或摆渡顺序自动取胜。

补录缺失证据和修正描述不能改写冻结的快照、已执行配置或历史实际数据使用。
例如修正标注会生成新包版本；历史运行仍指向原标注及原审核，新的训练需重新准入并生成新快照。
查询可查看指定登记水位时的平台认知和当前有效修订；保留旧说法及证据，不把新标注回填成历史使用版本。

### 3.3 时间与资料清理

生产事件记录带时区的 occurred_at，平台另记 received_at；保留原始业务时间字段，如 at/marked_at/observed_at。
同一操作以 event_seq 定序，不按跨设备墙钟或 USB 到达时间推导控制因果。
本机精确事件定位可附单调时钟值及 boot_id/clock_id；跨设备时间无法对齐时显式注明。

机器侧原始 episode 默认 90 天、平台版本删除后的回收期、快照/模型/血缘证据保留是不同规则。
平台版本 GET 返回 410 时标 deleted，404 时标 missing；暂时无法读取标 unreadable，保留具体原因，不伪造版本可用性。
已有血缘的稳定身份、摘要、关系和修订历史由人工保留，权重或原始文件清理不得连带抹去这些摘要记录。
证据文件也被删除后，仍保留登记记录和不可读提示，但不承诺证据全文可查。
未登记过且已删除的内容不能靠现有版本列表完整恢复；历史回填报告覆盖范围和无法恢复项。

## 4. 各端字段契约

### 4.1 通用记录与兼容方式

以下均为**后续接口要求**。新接入记录按表提供；历史字段不可恢复时保存 null/缺失原因并显示 partial/unknown。
必填项缺失使对应事实无法通过完整性验收，不阻止已有原始数据保存，不改变 P0 的训练准入或回流策略。
“条件必填”按实际行为判断，不允许用空字符串、固定 success 或固定 control_mode 冒充。
表内省略的上下文由同文件父对象或所引用清单提供，不能只给路径而不固定文件摘要。

不改写现有业务文件格式。通过可选的交付索引 `lineage-index.json` 增补通用元信息，业务字段仍在原有文件中。
该索引不重复列出全部训练数据或任意关系；它仅定位源记录、声明格式/生产者及补充修订信息。
已按现有契约提供的业务文件也可由平台适配器生成等价登记描述，不要求追溯性地重做旧交付包。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `schema_version`（integer） | 交付索引格式版本；导出端；业务文件保留自己的同名版本 | 新索引必填 | 导出 | 不支持的版本保留文件，停止对应解析 | `1` |
| `transfer_id`（string） | 本次摆渡身份；导出端 | 摆渡必填 | 打包 | 人工登记缺口，不当成实体 ID | `transfer-lineage-20261014-001` |
| `created_at`（timestamp） | 索引创建时间；导出端 | 新索引必填 | 打包 | 保留 unknown | `2026-10-14T09:00:00Z` |
| `records[].record_type`（string） | 解析的业务记录类别；导出端 | 每条必填 | 生成描述 | 未支持类别不生成可信关系 | `runtime_loaded` |
| `records[].record_id`（string） | producer 内稳定事实身份，重传不变；生产端 | 每条必填 | 首次产出事实 | 无稳定 ID 的历史资料只作有限回填并注明 | `service-robot007-20261014-001/loaded/1` |
| `records[].producer.component`（string） | 生产组件命名空间，包含设备或训练实例归属；生产端 | 每条必填 | 产出事实 | 不能完成去重/来源核对 | `robot_007/inference` |
| `records[].producer.version`（string） | 精确程序版本/提交；生产端 | 新接入必填 | 产出事实 | 标记版本来源缺口 | `orin-runtime-reviewed-001` |
| `records[].occurred_at`（timestamp） | 原始事实发生时间；生产端 | 已知事件必填 | 发生时 | 保留 null/原因，不能使用接收时间替代 | `2026-10-14T05:00:20Z` |
| `records[].event_seq`（integer） | 同 deployment/service/attempt 内事件序号；生产端 | 事件流必填，整份清单可不适用 | 追加事件 | 无法确认流顺序，注明覆盖缺口 | `1` |
| `records[].source.path`（string） | 本交付目录内源文件相对路径；导出端 | 每条必填 | 打包 | 缺文件登记 invalid/missing | `sessions/service-001/startup.json` |
| `records[].source.sha256`（SHA-256） | 源文件实际字节摘要；导出端 | 每条必填 | 文件封口/打包 | 不符不应用该记录 | 64 位十六进制 |
| `records[].source.locator`（object） | JSON Pointer 或 JSONL 行定位；导出端 | 每条必填 | 打包 | 不能定位则 invalid | `{"kind":"json_pointer","value":""}` |
| `records[].correction`（object/null） | supersedes_record_id、corrected_by、corrected_at、reason；修订方 | 修订必填，首次为 null | 修订时 | 不允许无依据覆盖 | `supersedes_record_id="…/r1"` |
| `record_sha256`（SHA-256） | 单条事实去重摘要；平台生成 | 每条登记时生成 | 解析 | 失败则不完成登记 | 与源文件摘要分开 |
| `received_at` / `received_by`（timestamp/string） | 接收时间/账号；平台生成 | 接收必填 | 登记 | 不由外部覆盖 | `2026-10-15T01:00:00Z` |

平台对 `{record_type, record_id, producer, occurred_at, event_seq, correction, payload}` 使用 RFC 8785
规范 JSON 的 UTF-8 字节计算 record_sha256；payload 是 locator 选中的未改写业务对象，缺省通用字段使用 null。
摘要不包含 transfer_id、文件路径/行号或 record_sha256 自身；因此搬动文件和重新分批不改变同一事实身份。
源文件 SHA-256 仍按实际字节校验。事件文件追加后整文件摘要会改变，不能据此把已接收的相同行记录误判成冲突。
此规范化仅服务新血缘记录去重，不替换当前 Manifest、转换器或标注摘要算法。

### 4.2 采集端与控制桥

沿用 `episode_summaries.jsonl` 和 `metadata/<attempt>.json`。
原始包 ID/版本与平台 Manifest 摘要由平台入库后建立映射，**不是采集端前置字段**。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `episode_id`（string） | 稳定尝试身份；采集端 | 每次尝试必填，包括未保存 | 尝试开始前 | 无法建立可靠 episode 映射 | `robot_007/batch-a/attempt-000001` |
| `robot_id`（string） | 真实机器人身份；采集端 | 每条必填 | 开始 | 缺口，不按文件名猜测 | `robot_007` |
| `collection_batch_id`（string） | 原始采集批次；采集端 | 每条必填 | 批次建立 | 分组不可信，不以 transfer_id 替代 | `batch-a` |
| `attempt_index`（integer） | 批次内不复用编号；采集端 | 每次尝试必填 | 开始 | 保留缺口，不复用中止编号 | `1` |
| `started_at` / `ended_at`（timestamp/null） | 开始/结束时间；采集端 | 开始必填，结束或异常终结后补结束 | 开始/终结 | 未正常终结注明原因，不用 mtime | `2026-10-14T06:00:00Z` |
| `recording_status`（string） | 正常保存状态；采集端 | 终结必填 | 文件关闭后 | unknown，不能猜有完整轨迹 | `saved` / `not_saved` |
| `original_filename`（string/null） | 实际原始文件名；采集端 | 正常保存时必填 | 关闭文件 | not_saved 时 null | `episode_1.hdf5` |
| `raw_files[]`（array） | path、size_bytes、sha256、digest_scope；采集/导出端，补充字段 | 导出完整原始文件时必填 | 正常封口后/导出 | 缺摘要不确认原始内容一致 | `digest_scope="file_bytes"` |
| `recorder_version`（string） | 采集器版本；采集端 | 新接入必填 | 开始 | 版本缺口 | `recorder-dr02-reviewed-001` |
| `profile_version` / `calibration_version`（string/null） | 实际采集配置/标定；采集端 | 使用相应配置时必填 | 开始 | 记未知或明确不适用 | `dr02-profile-reviewed-001` |
| `task` / `scene`（string/null） | 实际任务原文/场景；采集端或操作员 | 已知时填写，任务用于训练时必需可信 | 开始/确认 | 保留 null，不填示例文本 | `将杯子放到指定托盘` |
| `instruction_source`（object） | 原文来源、任务记录引用；任务系统/操作员，补充字段 | 训练用指令或声称已核实时必填 | 指令确认 | 标记未核实，不能默认来自 HDF5 | `source="operator_task_record"` |
| `collection_task_ref` / `execution_order_ref`（object） | 实际任务/执行单的稳定 ID、revision、要求文件 sha256；任务系统提供要求，采集端绑定 | 经采集任务管理执行的尝试必填；其他历史/线上记录明确不适用或缺失 | 尝试开始前绑定 | 保留缺口，人工补录有审计；平台包引用入库后补齐 | `execution_order_id="collect-order-20261015-a"` |
| `collection_mode`（string） | 真实控制方式；控制桥/采集端 | 新接入必填 | 开始/控制变化 | unknown，固定 control_mode 不作证据 | `teleop_only` / `policy_eval` / `mixed` |
| `control_evidence_ref`（file ref） | 实际控制来源及变化事件；控制桥，补充字段 | 声称全程纯遥操作或发生接管时必填 | 控制发生时 | 不能确认控制来源；不改变原准入要求 | 控制事件 JSONL 固定引用 |
| `result_raw`（string/null） | 录制器原始结果；采集端 | 原有字段存在时保留 | 保存 | 不作为人工任务结论 | `success` |
| `outcome` / `outcome_source`（string/null） | 操作员确认结果及来源 | 结束摘要必填；未确认为 ambiguous/null | 人工标记 | 未确认单列，不自动判失败 | `failure` / `operator` |
| `marked_by` / `marked_at`（string/timestamp/null） | 结果确认人和时间；操作员 | 已确认结果必填 | 标记/修订 | 无依据则结果待确认 | `operator_001` |
| `events[]`（array） | type、at、source；可加源帧/会话/日志引用；真实事件生产方 | 摘要必填，允许空数组 | 事件发生 | 缺事件记录不证明无异常 | `type="takeover"` |
| `deployment_ref`（object） | 实际使用会话及绑定来源；控制桥/采集端 | 使用模型时按下节必填 | episode 开始绑定 | missing/原因；纯遥操作 not_applicable | `identity_source="bound_runtime_session"` |
| `model_version` / `model_sha256` / `model_digest_scope`（string/null） | 实际发布版本与模型清单摘要；来自绑定会话 | 模型身份已核实时必填 | 绑定时 | 未核实不得从目标配置回填 | `deployment_model_file_inventory` |

raw_files 是详细原始数据证据的补充，可由交付 manifest.files 映射提供，无需在成功摘要中列出未交付的完整原始清单。
仅摘要成功样本仍须保留部署/会话身份；not_saved 不承诺原始摘要、源帧或完整轨迹，但保留尝试身份、已知事件和会话。
profile_version 指采集/profile 版本，不自动等同 QC 的 robot_profile_version；标定、机器人配置和采集格式分别保留来源。
这些版本有独立配置文件时一并固定文件引用和摘要；只有名称而无对应内容证据时，查询显示该层配置追溯缺口。

`deployment_ref` 逐字段要求：

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `identity_status`（string） | 绑定状态；控制桥 | 每条必填 | 绑定/结束 | missing 与 not_applicable 明确区分 | `verified` |
| `identity_source`（string） | 绑定来自实际使用的运行时会话 | verified 必填 | 绑定 | 不接受 desired_config 充当事实 | `bound_runtime_session` |
| `release_id` / `release_sha256`（string/SHA-256） | 实际发布版本及 release.json 摘要 | verified 必填 | 绑定 | 缺口，不能证明发布身份一致 | `release-dr02-pick-cup-20261014-001` |
| `deployment_id`（string） | 本次部署/启动操作 | verified 必填 | 绑定 | 待部署记录补齐 | `deployment-robot007-20261014-001` |
| `service_run_id`（string） | 实际使用的服务启动实例 | verified 必填 | 绑定 | 不能建立实际使用边 | `service-robot007-20261014-001` |
| `runtime_id` / `runtime_manifest_sha256`（string/SHA-256） | 实际运行时及摘要 | verified 必填 | 绑定 | 环境来源缺口 | `runtime-dr02-orin-001` |
| `bound_at`（timestamp） | 控制桥建立绑定时间 | verified 必填 | 开始使用前 | 保留缺口，不用导出时间代替 | `2026-10-14T06:00:00Z` |
| `missing_reason`（string/null） | 未能绑定的原因 | missing 必填 | 识别缺口时 | 不允许空泛标记 verified | `legacy_record_without_runtime_session` |

### 4.3 平台、转换及标注/QC/审核证据

这部分由平台及相关组件提供，不要求采集端或推理端生成。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `package_id` / `version` / `manifest_digest`（string/integer/SHA-256） | 平台固定包引用 | 建入库关系必填 | 发布后登记 | 不建立已入库边 | 原始包 v3、派生包 v6 |
| 原始文件 path/sha256（string/SHA-256） | Manifest 条目与机器 episode 的映射；接收方 | 原始文件已入库时必填 | 接收核对 | 摘要冲突登记，不覆盖 | `episode_1.hdf5` |
| 转换任务 ID、source/result 固定包版本、converter/version/parameters | 现有转换任务及报告字段 | 转换关系必填 | 任务创建/完成 | 失败保留失败任务，不伪造结果 | `hdf5-to-lerobot-v3` |
| `hdf5_digest` / `lerobot_digest` / `lerobot_content_digest`（SHA-256） | 原始字节、派生文件集合及语义摘要；转换器 | 报告支持时逐项保留 | 转换完成 | 明确缺失及口径，不能混用 | 当前转换报告同名字段 |
| episode_index、源时间戳/帧映射引用、mapping/profile/标定版本 | 转换报告及配套来源 | 建逐 episode 映射必填 | 转换完成 | 停在派生包粒度，提示 episode 断点 | `episode_index=0` |
| 标注包版本、annotation_digest、submission_id、操作者/时间 | 标注提交及固定版本 | 已标注时保留已有信息 | 提交发布 | 不用草稿或最新值替代历史 | v6、固定 JSONL 摘要 |
| QC 包/版本/报告引用、被检摘要、规则及关联配置版本、结论 | QC 报告 | 声称已 QC 时必填 | 检查完成 | 过期/缺依据单列，不能默认 PASS | `decision="REVIEW"` |
| review_id、review_seq、decision、reviewer_id、recorded_at、qc_ref | 现有追加审核记录 | 声称审核通过时必填 | 审核追加 | 无批准关系；不接受导入者伪造平台审核身份 | `decision="ACCEPT"` |

QC/审核引用与完整版本字段沿用[训练设计 §3.3](training-pipeline-design.md#33-逐-episode-最小证据)。
ontology、binding、template、annotation_tool、qc_rule、extractor、robot_profile、calibration、
converter、mapping、LeRobot/FFmpeg 版本有则逐项保留；不能以一个模糊 pipeline_version 替代。
平台审核身份来自已有认证审核记录，外部反馈中的同名文本只是外部声明。

### 4.4 训练端

沿用 snapshot.json、splits.json、run-config.json、run-record.json、events.jsonl、data-usage.json、
evaluation 文件和 candidate 清单，不引入第二套实验管理业务文件。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `snapshot_id` / `snapshot_sha256`（string/SHA-256） | 固定训练数据及证据；快照端/训练端引用 | 运行必填 | 冻结/接收 | 不能确认数据来源 | `snapshot-dr02-20261014-001` |
| `splits_sha256`（SHA-256） | train/val/test 实际名单 | 正式训练/评估必填 | 划分冻结 | 不推断用途或无泄漏 | splits.json 的字节摘要 |
| snapshot 的 episode/原始/LeRobot/标注/QC/审核固定引用 | 逐样本来源；快照端 | 每个成员必填 | 快照冻结 | 对应链路断点 | 训练设计 evidence/a01.json |
| `run_id` / `parent_run_id`（string/null） | 本运行及派生关系；训练端 | run 必填；无父运行为 null | 新运行创建 | 不按目录名猜运行 | `run-dr02-20261014-001` |
| `attempt_id` / 恢复检查点引用（string/file ref） | 运行内启动/恢复；训练端 | 每次执行必填；恢复必填来源 | 启动/恢复前 | 续训来源未知 | `attempt-001` |
| `frozen_config_sha256`（SHA-256） | 补齐并冻结的完整运行配置；训练端 | 开始训练前必填 | 冻结 | 草稿不可作为已执行配置 | run-config.json 实际摘要 |
| `openpi_commit`、adapter.source_commit、environment_lock_file（string/file ref） | 框架、适配器及依赖；训练端 | 新运行必填 | 冻结/环境核对 | 不可复现项单列 | `215abfb217dbac7d5f1273282331b9b1866c0479` |
| base_model、tokenizer 清单及摘要（file ref） | 初始化资产；训练端 | 依赖时必填 | 启动核对 | 继承模型来源缺口 | `pi05_base` 精确文件清单 |
| normalization_file、映射及解析配置引用和摘要 | train 统计量/输入输出语义；训练端 | 新运行必填 | 统计/冻结 | 缺摘要不确认版本一致 | `assets/norm_stats.json` |
| `training_status` / `evaluation_status` / `delivery_status`（string） | 三个独立状态；训练端/批准人 | 反馈必填 | 状态终结/反馈 | 未知不当成功 | `succeeded/completed/pending` |
| `data_usage_file`（file ref） | 实际使用清单；训练端 | 成功/失败反馈均必填或说明缺失 | 执行中累计、终结封口 | 没有记录不能拿快照替代 | `data-usage.json` |
| usage 的 episode_ref、split、effective_windows、sampling_exposures、exclusions | 实际 episode/窗口、train/val/test 用途及排除；训练端 | 每个相关成员必填 | 实际读取/计算后汇总 | coverage=partial/unknown | 源窗口起点 0–50、49 个尾部排除 |
| usage 的 attempt_id、through_step、coverage（string/integer/string） | 统计覆盖的执行与已完成训练步数；训练端，补充字段 | 检查点精确使用追溯必填 | 检查点写成时固定 | 仅标运行级关联，不能当检查点实际来源 | `through_step=1000` |
| checkpoint 的 step、inventory_file、inventory_sha256（integer/file/SHA-256） | 原生检查点文件索引；训练端 | 检查点引用必填 | 写入并校验后 | 不确认具体产物 | `step=1000` |
| checkpoint 的 data_usage_ref（file ref） | 截止该点累计使用证据，含恢复前来源；训练端，补充字段 | 声称检查点精确实际使用时必填 | 检查点封口 | 后续数据不得倒推到此前检查点 | 固定 data-usage 片段引用 |
| evaluation_config_sha256、evaluation_lists_file、被评检查点引用、指标报告 | 固定评估配置/名单及结果；训练端 | 已评估时必填 | 评估完成 | 无法对应的指标不挂到某候选 | val 选择、test 最终评估分别引用 |
| `candidate_id` / `human_approval`（string/object/null） | 候选及批准人、时间、理由；批准方 | delivery=approved 必填；pending 可 null | 人工确认 | 不自动创建已批准候选 | `candidate-dr02-20261014-001` |
| `failure_reason` / exclusions（string/array） | 失败、取消、数据排除原因；训练端 | 发生时必填；无排除显式空列表 | 发生/反馈 | 不把缺报告当作无排除 | `asset_missing` |

窗口固定源 episode、源帧起点/时间及 horizon=50，不跨 episode、不按 fps 重建时间轴。
“有效不同窗口数”“重复采样次数”“完成训练步数”分别保存；仅扫描或预取不等同完成梯度更新。
失败运行若只剩部分使用记录，标 coverage=partial；不能宣称未列出的数据一定没被读取。
恢复需要串联兼容检查点的既有使用证据；仅新 attempt 的清单不足以描述继承的参数来源。
首版先接受运行、交付清单和检查点的来源记录，实际使用记录允许后补，缺少时显示“实际使用尚未确认”。
本表是完整证据目标，不把消费跟踪改造作为首版接入前提；最低输入见 §9.2 和 Schema。
首版允许展示运行级实际使用；检查点级断言必须有 through_step 与累计 usage 证据，不要求逐步梯度贡献分析。

### 4.5 发布适配方与部署工具

沿用 release.json、runtime.json、provenance、部署操作 events.jsonl 和状态导出文件。
训练端 JAX 原生检查点继续保留；外部适配后的部署模型有独立文件清单摘要。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `release_id` / release 清单 SHA-256（string/SHA-256） | 不可变发布单元；发布适配方/导出端 | 发布必填 | 定版/导出计算摘要 | 缺少则发布身份不完整 | `release-dr02-pick-cup-20261014-001` |
| `source.candidate_id` / `source.run_id` / `source.snapshot_id`（string） | 训练来源；发布适配方 | 发布必填 | 发布定版 | pending_reference，不伪造训练记录 | `candidate-dr02-20261014-001` |
| `source.checkpoint_inventory_sha256` / `source.approval_file`（SHA-256/file ref） | 原生检查点和真实候选批准依据 | 可启用发布必填 | 适配前核对 | 缺批准不能确认候选到发布关系符合交付要求 | 原生检查点索引摘要 |
| `provenance` 内适配记录（file ref） | 源/目标摘要、转换程序/配置版本、执行人/时间、Orin 加载验证；外部适配方 | 发生格式转换或适配时必填 | 适配完成 | 保留来源声明，提示转换证据缺口 | `provenance/adaptation.json` |
| `model_inventory` / `content_index`（file refs） | 部署模型/基座与发布内容索引；发布方 | 发布必填 | 定版 | 不确认完整产物依赖 | `model-files.json` |
| `normalization` / `io_mapping` / `inference_config`（file refs） | 统计量、DR02 映射、推理配置及摘要 | 发布必填 | 定版 | 配置来源缺口 | `config/dr02-mapping.json` |
| `runtime.runtime_id` / `runtime.manifest_sha256`（string/SHA-256） | 精确运行环境引用 | 发布必填 | 定版 | 不能核对实际环境 | `runtime-dr02-orin-001` |
| runtime 的 files_index、compatibility、dependency_lock_file、程序版本 | ARM64/Orin/JetPack/L4T/CUDA/Python 与依赖/程序证据；运行时交付方 | 环境发布必填 | 外部验证/定版 | 不从训练服务器环境推测 | `aarch64`，精确版本见设备记录 |
| `validation`（file ref） | 目标机加载/无动作自检与设备清单 | 可启用发布必填 | 外部验证 | 缺失不宣称 Orin 可运行 | `validation/orin-load.json` |
| `deployment_id` / `parent_deployment_id`（string/null） | 单机器人操作和自动回退父操作；部署工具 | 每次操作必填，父操作按需 | 操作开始 | 不与 release 或 transfer 混用 | `deployment-robot007-20261014-001` |
| `robot_id` / `operator_id`（string） | 操作目标和本地经办人；部署工具 | 操作必填 | 操作开始 | 操作归属缺口，非平台认证身份 | `robot_007` |
| `kind` / `target_release_id` / `previous_release_id`（string/null） | 启用/启动/回滚和目标/此前版本；部署工具 | 操作必填，首次 previous=null | 操作开始 | 不能补猜旧版本 | `activate` |
| `event_seq` / `at` / `phase` / `failure_reason` | 操作序列、阶段和失败原因；部署工具 | 每个事件必填，原因按需 | 每阶段持久化 | 缺终结事件则未确认完成 | `phase="committed"` |
| `service_run_id` / `boot_id` / `systemd_invocation_id`（string） | 本次实际启动实例；部署工具与运行时核对 | 启动后必填 | 创建/启动 | 系统实例关联缺口 | `service-robot007-20261014-001` |
| `observed_at` / desired/last_confirmed/实际 service 状态 | 导出时观察时间与不同状态；部署工具 | 状态导出必填 | 实时探测/导出 | 只展示已知观察，不推断当前 | `service.state="ready"` |

release 自身摘要保存在外部交付/记录中，不加入自身内容造成自引用。
自动回退使用新的子 deployment_id 和 service_run_id，保留失败目标、旧版恢复结果和父操作引用。
启动时由部署工具创建 service_run_id 并传给运行时，运行时记录和查询接口必须报告同一身份，不各自生成不相容的 ID。
`validation` 区分**安装/就绪自检**与**任务效果验证**：加载成功、无动作自检和 `ready` 只能说明资产加载与可启动，不能证明任务成功率或效果；任务效果验证须另行提供实际 release/service 身份、尝试范围、分组/协议、分子/分母及未确认/缺失语义。

### 4.6 部署的推理程序

外部推理程序须提供**实际会话身份查询**并写入启动/加载记录；部署工具不能只读取待启动配置后替它声称加载成功。
启动过程区分加载中、加载成功、自检、就绪；只有核对实际资产成功的记录可填写实际 loaded 身份。
记录文件命名可适配外部项目，但内容字段遵守下表，并在导出索引给出固定定位。

| 字段（类型） | 含义及生产方 | 必填条件 | 记录时机 | 缺失处理 | 示例 |
| --- | --- | --- | --- | --- | --- |
| `robot_id` / `deployment_id` / `service_run_id`（string） | 本机、发起操作和实际进程会话；运行时接受启动身份并核对 | 每次启动必填 | 入口启动 | 无法绑定 episode 或部署操作 | `service-robot007-20261014-001` |
| `boot_id` / `systemd_invocation_id`（string） | 系统启动与 systemd 进程实例；运行时/监督器 | systemd 路径必填 | 启动 | 标实例证据缺口，PID 不能替代 | UUID / invocation 标识 |
| `release_id` / `release_sha256`（string/SHA-256） | 核验实际加载资产对应的发布身份；运行时 | load succeeded 时必填 | 加载核对后 | 不就绪；目标身份另记，不能冒充 | 发布清单 SHA-256 |
| `runtime_id` / `runtime_manifest_sha256`（string/SHA-256） | 实际程序/依赖环境；运行时 | 加载成功必填 | 运行环境核对 | 不确认环境一致 | runtime.json 的摘要 |
| `model_inventory_sha256`（SHA-256） | 实际使用模型/基座文件索引，必须核对索引内文件 | 加载成功必填 | 文件核对/模型加载完成 | 不从文件名或配置复述 | model-files.json 的摘要 |
| `normalization_sha256`（SHA-256） | 实际读取的归一化文件 | 模型依赖时必填 | 读取后 | 不就绪或明确加载失败 | norm_stats.json 的摘要 |
| `io_mapping_sha256`（SHA-256） | 实际三路图像和 DR02 16 维正逆映射 | 加载成功必填 | 配置生效后 | 不确认动作语义版本 | dr02-mapping.json 的摘要 |
| `inference_config_sha256`（SHA-256） | 实际生效的冻结推理配置 | 加载成功必填 | 默认值解析/配置核对后 | 未记录的运行时覆盖使版本不一致 | config/inference.json 的摘要 |
| `load_status` / `selftest` / `ready`（string/string/bool） | 加载、自检及当前就绪；运行时 | 每次状态记录必填 | 加载/自检/故障时 | 进程存活不能代替 ready | `succeeded/passed/true` |
| `observed_at` / `event_seq`（timestamp/integer） | 观察时间和本会话事件序号；运行时 | 每条必填 | 事件发生 | 不声称完整顺序 | `2026-10-14T05:00:20Z` |
| `event_type` / `failure_reason`（string/null） | 加载、就绪、故障、正常退出原因；运行时 | 事件必填，故障原因必填 | 发生时落盘 | 缺退出事件记覆盖缺口 | `loaded` / `faulted` |
| `episode_id` / `source_frame_index` / 源时间引用（string/integer/null） | 与任务/源帧关联；采集或控制桥协助 | 已能准确关联的事件必填，未知为空 | 发生/关联时 | 不虚构帧号或任务归属 | `source_frame_index=87` |

完整加载记录至少在首次允许外部控制桥绑定前落盘；记录失败不得宣称证据已齐全。
模型身份改变必须生成新 release/service 实例，不允许运行中悄悄替换文件后继续沿用原摘要。
若推理配置通过命令行覆盖，须归入冻结的实际配置并形成相应发布版本，不能只哈希未生效的原文件。

采集端绑定的是**控制系统真正使用输出的服务**；同机有一个 ready 服务不等于任务用了它。
服务退出、重启或切换后，原 episode 结束；异常无法正常结束时写明终止原因，新会话使用新 episode。
推理程序被强杀/掉电可能来不及写退出记录，部署监督器可追加“观察到进程退出/重启”的独立事实，不能伪造程序主动退出日志。
恢复服务不自动授权机器人运动，运行中故障处理继续遵守部署设计，不新增自动换模型行为。

首版不要求每帧存预测结果；可选 request_id/输出序号能增强某帧诊断。
没有逐次请求/输出映射时只能证明 episode 使用的会话，不能声称定位到了某个精确预测值。

## 5. 交付目录与记录示例

### 5.1 复用文件及独立交付

各端仍按原训练/线上/部署目录交付。可增加轻量索引，也可将既有记录另行导出为独立批次：

```text
transfer-lineage-20261014-001/
├── manifest.json                       # transfer 身份、实际文件清单与外部引用
├── lineage-index.json                  # 源记录定位和生产者信息
├── episode_summaries.jsonl             # 成功、失败、未保存尝试的原有摘要
├── sessions/service-001/startup.json    # 推理程序完整加载记录
├── sessions/service-001/events.jsonl    # 该会话的事件
├── deployments/operation/events.jsonl   # 部署工具已有操作记录
├── releases/release.json                # 可只带清单和来源，不重传权重
├── runtimes/runtime.json
├── provenance/                         # 按实际交付选择的来源证据
├── checksums.sha256
└── README.txt                          # 未携带依赖、保留位置、缺口及交接信息
```

这不是要求一个 USB 批次同时携带全闭环资料。训练使用记录、候选批准和原始数据可独立交付、乱序关联。
外部依赖须列出稳定身份和摘要；位置说明只辅助人工找回，不当作平台可访问链接。
manifest.files 为实际携带文件列相对路径、size_bytes、sha256，排除 manifest 和 checksums 自身；
checksums 覆盖 manifest 和全部实际文件，排除自身，避免循环摘要。
未列入的文件不静默解析；重复文件、路径逃逸、同名覆盖或校验失败列为交付问题。
含独立记录文件的包可将其原始证据 JSON/JSONL 作为 raw 条目、配套索引作为 auxiliary；
raw 仅表示该包原始业务内容，不意味着 JSON 是机器人原始轨迹。现有发布仍要求至少一个 raw，不能设计空 raw 包绕过约束。

以下示例均为未来接口结构示意。重复字符摘要、数量及时间不是实测值；真实交付按实际文件计算。
示例来源假定已有单独的候选批准和适配证据，不把训练设计中 candidate_id=null、delivery_status=pending 的示例当成已批准候选。

### 5.2 轻量记录索引

```json
{
  "schema_version": 1,
  "transfer_id": "transfer-lineage-20261014-001",
  "created_at": "2026-10-14T09:00:00Z",
  "records": [
    {
      "record_type": "runtime_loaded",
      "record_id": "service-robot007-20261014-001/loaded/1",
      "producer": {"component": "robot_007/inference", "version": "orin-runtime-reviewed-001"},
      "occurred_at": "2026-10-14T05:00:20Z",
      "event_seq": 1,
      "source": {
        "path": "sessions/service-001/startup.json",
        "sha256": "1111111111111111111111111111111111111111111111111111111111111111",
        "locator": {"kind": "json_pointer", "value": ""}
      },
      "correction": null
    },
    {
      "record_type": "episode_summary",
      "record_id": "robot_007/batch-online-20261014/attempt-000003/summary/r1",
      "producer": {"component": "robot_007/collector", "version": "recorder-dr02-reviewed-001"},
      "occurred_at": "2026-10-14T06:02:00Z",
      "event_seq": null,
      "source": {
        "path": "episode_summaries.jsonl",
        "sha256": "2222222222222222222222222222222222222222222222222222222222222222",
        "locator": {"kind": "jsonl_line", "value": 1}
      },
      "correction": null
    }
  ]
}
```

该示例只列两条记录描述，其他已携带文件只有在登记其支持的记录类型后才参与关系生成。
首版记录类型及其支持的业务 schema 已在 §10 和机器注册表冻结；未知格式只保存文件并报告不支持，不凭键名猜测。

### 5.3 推理程序实际加载记录

```json
{
  "schema_version": 1,
  "event_type": "loaded",
  "event_seq": 1,
  "robot_id": "robot_007",
  "deployment_id": "deployment-robot007-20261014-001",
  "service_run_id": "service-robot007-20261014-001",
  "boot_id": "00000000-0000-4000-8000-000000000001",
  "systemd_invocation_id": "11111111111111111111111111111111",
  "release_id": "release-dr02-pick-cup-20261014-001",
  "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
  "runtime_id": "runtime-dr02-orin-001",
  "runtime_manifest_sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
  "model_inventory_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
  "normalization_sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
  "io_mapping_sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
  "inference_config_sha256": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
  "load_status": "succeeded",
  "selftest": "passed",
  "ready": true,
  "observed_at": "2026-10-14T05:00:20Z",
  "failure_reason": null
}
```

本例为加载、自检后首次就绪的完整记录；loading/faulted 事件必须反映当时状态，不能沿用本例 ready=true。

### 5.4 绑定实际会话的线上摘要

为便于阅读使用展开 JSON；交付 episode_summaries.jsonl 时序列化为单行，保持同样字段。

```json
{
  "schema_version": 1,
  "episode_id": "robot_007/batch-online-20261014/attempt-000003",
  "robot_id": "robot_007",
  "collection_batch_id": "batch-online-20261014",
  "attempt_index": 3,
  "started_at": "2026-10-14T06:00:00Z",
  "ended_at": "2026-10-14T06:01:00Z",
  "recording_status": "saved",
  "task": "将杯子放到指定托盘",
  "scene": "tabletop_pick_place",
  "model_version": "release-dr02-pick-cup-20261014-001",
  "model_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
  "model_digest_scope": "deployment_model_file_inventory",
  "deployment_ref": {
    "identity_status": "verified",
    "identity_source": "bound_runtime_session",
    "release_id": "release-dr02-pick-cup-20261014-001",
    "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "deployment_id": "deployment-robot007-20261014-001",
    "service_run_id": "service-robot007-20261014-001",
    "runtime_id": "runtime-dr02-orin-001",
    "runtime_manifest_sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
    "bound_at": "2026-10-14T06:00:00Z"
  },
  "recorder_version": "recorder-dr02-reviewed-001",
  "profile_version": "dr02-profile-reviewed-001",
  "calibration_version": "cal-reviewed-001",
  "collection_mode": "policy_eval",
  "instruction_source": {"source": "operator_task_record", "record_id": "task-online-003"},
  "result_raw": "success",
  "outcome": "failure",
  "outcome_source": "operator",
  "marked_by": "operator_001",
  "marked_at": "2026-10-14T06:02:00Z",
  "failure_reasons": ["物体未放入托盘"],
  "events": [{"type": "emergency_stop", "at": "2026-10-14T06:00:55Z", "source": "control_bridge", "service_run_id": "service-robot007-20261014-001"}],
  "priority": "urgent",
  "retention_expires_at": "2027-01-12T06:01:00Z",
  "delivery_mode": "full"
}
```

本例是已保存严重失败，完整回流批次还须交付其 HDF5/配套元数据与清单，血缘证据批次可独立到达。
成功且无异常可改为 success/summary_only、空事件，仍保留完整部署引用；不需要平台已有完整原始轨迹才能追溯模型。
未保存尝试使用 not_saved/logs_only 并将原始文件信息设为空，不虚构 HDF5。

缺失和不适用的部署引用分别示例：

```jsonl
{"identity_status":"missing","missing_reason":"legacy_record_without_runtime_session"}
{"identity_status":"not_applicable"}
```

第二种仅用于实际未使用模型的纯遥操作，model_version/model_sha256/model_digest_scope 均为空。
若缺原始控制事件，不能因标记 teleop_only 就断言已满足成功纯遥操作训练准入。

### 5.5 训练检查点累计使用证据

以下是 data-usage.json 中某检查点对应条目的结构，父文件及片段由固定文件引用定位。
窗口范围的 start/end_inclusive 为源帧窗口起点，不表示只取一个 horizon 的片段。

```json
{
  "schema_version": 1,
  "run_id": "run-dr02-20261014-001",
  "attempt_id": "attempt-001",
  "snapshot_id": "snapshot-dr02-20261014-001",
  "through_step": 1000,
  "coverage": "partial",
  "coverage_reason": "example_lists_one_episode_only",
  "checkpoint_inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444",
  "inherited_usage_refs": [],
  "items": [
    {
      "episode_id": "robot_007/batch-a/attempt-000001",
      "split": "train",
      "snapshot_evidence_file": "evidence/a01.json",
      "effective_windows": {"source_frame_starts": [{"start": 0, "end_inclusive": 50}], "horizon": 50},
      "distinct_windows_consumed": 51,
      "sampling_exposures": 204,
      "exclusions": [{"source_frame_start": 51, "end_inclusive": 99, "reason": "incomplete_tail"}]
    }
  ]
}
```

此例刻意标 partial，不能作为完整使用清单验收结果。真实 complete 清单须覆盖全部实际消费、排除项和恢复前继承记录。
val/test 使用条目独立标用途，并由评估记录关联被评检查点；不得混入 train 消费次数或训练因果链。
检查点清单摘要不包含外部 usage 引用，运行记录关联二者；usage 不能反向加入同一检查点清单造成循环哈希。

## 6. 平台查询 API 与实现边界

### 6.1 拟议接口

以下接口已按 §11 在 cv=11 实现（2026-11-24 回填），但验收未全部执行，且仅覆盖 §10 注册类型；当前已注册路由以 [api.md](api.md) 的“已注册路由”清单为准，不把本表当作新增路由。
认证、错误结构、项目隔离和分页沿用现有契约。POST 查询只要求读权限，但浏览器 Cookie 的非安全方法仍须带 CSRF 头。
只读用户不能登记/修正证据；导入者不能通过文件伪造平台 reviewer_id 或已有审核决定。

| 拟议接口 | 最小输入 | 输出与语义 |
| --- | --- | --- |
| `POST /v1/lineage/imports` | 固定 source_ref、索引及交接清单的路径/摘要、transfer_id；Idempotency-Key | 202，import_id；创建后续解析登记任务，不表示全部证据已成功接收 |
| `GET /v1/lineage/imports/{import_id}` | import_id；逐项另读 `/items?limit=…&cursor=…` | 当前处理状态、逐项接收计数；明细保留首次与当前状态 |
| `POST /v1/lineage/trace` | root 固定实体引用、遍历限制、首屏 limit；可选 as_of_registration_seq | 200，反向来源首屏；以 query_id 和 cursor 读取固定报告续页 |
| `POST /v1/lineage/impact` | 同上；purposes 过滤 source/snapshot/declared/train/val/test/deployment/runtime | 200，正向直接/间接关联、用途与实际使用状态、模型/机器人影响清单 |
| `GET /v1/lineage/evidence/{evidence_id}` | 平台生成的不透明 evidence_id | 200，来源引用、校验/修订历史、资料可用性；原文件继续经现有固定版本/Blob API 获取 |
| `GET /v1/lineage/queries/{query_id}/export?format=json` | query_id，format 为 json 或 csv | 固定查询条件/水位的完整已枚举结果，附覆盖与截断说明；不自动补采或重跑成最新结果 |

未知 root 或无项目权限返回 404；已登记但源文件删除的实体可返回摘要关系并注明 deleted，不能伪装文件可读。
非法字段/游标返回 400；输入包版本已删除沿用 410；引用 Manifest/索引摘要不符或交付冲突明确返回错误/逐项原因。
登记的 HTTP 幂等键沿用现有幂等行为；键过期后仍由稳定 record_id 和单条事实摘要执行业务去重。
解析器按 §10 注册表实现，不能仅凭后缀允许任意输入改变关系。此表为业务概览；完整接口见 §11。

首版 root 使用 §10.1 的严格引用；下面的 feedback/plan/采集对象为扩展说明，首版请求拒绝这些 kind。
root 为带类型的固定引用：episode/run/release/service 等使用 kind/id；package/annotation/derived_episode
还需 version，逐 episode 对象需 episode_index；feedback/plan 还需 revision。
采集管理对象使用 collection_task/execution_order/collection_acceptance 的 id + revision，结项使用 collection_closure 的 id；
同时核对对应固定文件摘要，不把语义 task_id 当作采集任务身份。
已有摘要时同时校验，不允许用 latest 代替缺少的历史版本。
所有引用都在认证项目内解析，外部文件中的跨项目身份只显示不可关联，不泄露另一项目内容。

### 6.2 反向查询示例

```json
{
  "root": {
    "kind": "episode",
    "id": "robot_007/batch-online-20261014/attempt-000003"
  },
  "max_depth": 16,
  "max_nodes": 1000,
  "limit": 100
}
```

完整证据到齐时，页面应逐段展示：

```text
episode: robot_007/batch-online-20261014/attempt-000003
  → used service: service-robot007-20261014-001
  → deployment: deployment-robot007-20261014-001
  → loaded release: release-dr02-pick-cup-20261014-001
  → runtime: runtime-dr02-orin-001 + 模型/统计量/映射/配置各自摘要
  → adaptation evidence + approved candidate: candidate-dr02-20261014-001
  → native checkpoint: run/attempt/step + inventory digest
  → run: run-dr02-20261014-001 + initialization/resume sources
  → actual train usage through checkpoint / val selection / test evaluation
  → snapshot: snapshot-dr02-20261014-001 + exact splits
  → selected episode: robot_007/batch-a/attempt-000001
  → raw/LeRobot/annotation/QC/review exact versions and source files
```

分支并列展示，不把 runtime、评估或 QC 冒充数据加工步骤。
若只有 episode 摘要声称 service_run_id，但未收到启动记录，应显示“已报告使用该会话，缺少实际加载证据”，
而不是填入发布目标或以同机另一个会话补齐。收到服务记录但缺原生检查点来源时，停在对应断点。

### 6.3 正向影响查询示例

```json
{
  "root": {
    "kind": "annotation",
    "id": "22222222222222222222222222222222",
    "version": 6,
    "episode_index": 0,
    "digest": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
  },
  "purposes": ["train", "val", "test", "snapshot"],
  "max_depth": 16,
  "max_nodes": 1000,
  "limit": 100
}
```

| 查到的路径 | 影响清单表述 | 不得表述为 |
| --- | --- | --- |
| 只进入快照，尚无消费记录 | 数据选择相关，训练使用未确认 | 已影响模型参数 |
| 完整使用记录证明进入该检查点训练 | 该候选/发布具有训练依赖 | 已证明它导致线上失败 |
| 只用于 val 选点或 test 报告 | 评估/选择依据相关 | 样本参与梯度更新 |
| 只用于准入审核或诊断 | 筛选/诊断依据相关 | 事件标注必然是训练目标 |
| 仅指导主动学习计划或被建议选择 | 规划/选择依据相关，实际执行另查 | 已交付、已合格或已参与训练 |
| release 仅被导入/安装/设为目标 | 收到安装或部署目标记录 | 机器人实际运行或任务使用 |
| 实际加载记录到齐 | 指定机器人在 observed_at 加载过 | 机器人现在仍在运行 |
| episode 明确绑定该会话 | 指定任务使用该服务实例 | 未记录帧上的精确预测已可还原 |
| 训练使用证据 coverage=partial | 已确认部分关系，其余未知 | 未列出的样本一定未使用 |

影响报告保留路径和直接/间接层级；排除项可查但不计作训练依赖。
若新模型从受影响检查点初始化或恢复，沿 initialized_from/resumed_from 继续列为继承来源相关，不能只查最新一轮数据。
人工处置可以引用报告交接到现有问题跟踪流程，不在本次新增禁用规则或部署执行动作。

### 6.4 输出、分页与导出

每次查询固定 `query_id`、`as_of_registration_seq`、生成时间和 root/过滤条件，返回：

- `nodes`：实体固定身份、名称及版本、资料可用性、相关观察时间。
- `edges`：两端、关系类型、用途、直接/间接路径、证据 ID 和一致性状态。
- `gaps`：缺少的记录或字段、冲突/不支持格式/资料删除原因、已知负责提供方。
- `coverage`：平台已登记的资料范围、实际使用记录覆盖及未知项；不会声称覆盖未回传的机器人记录。
- `next_cursor`、`truncated`、`truncation_reasons`：分页续读及达到遍历边界的原因。

limit 沿用 1–200；max_depth 默认 16、范围 1–32；max_nodes 默认 1000、范围 1–5000。
按确定的关系类型和实体身份顺序遍历，游标绑定项目、查询条件及登记水位，不因新导入而跨页漂移。
达到深度/节点上限返回已枚举结果、边界节点和 truncated=true，不能将未遍历部分显示成“没有影响”。
正常分页使用 next_cursor；有后续页不等于证据缺失，遍历截断与资料缺口也分别标记。

as_of_registration_seq 表示平台在该登记水位时的认知，不表示所有设备当时的全局真实状态。
证据可读性另附最后核查时间；权限和当前删除状态每次重新核验，不因旧查询绕过访问控制。
query_id 对应结果及条件持久保存到人工清理，导出沿用相同水位；已清理查询返回 410，不悄悄重新查询最新结果。
JSON 导出包含全部已枚举分页和证据/断点；CSV 为影响行，重复列出 query_id、水位、生成时间、用途、路径、
观察时间、证据引用和截断标志，不因格式简化隐藏缺口。源版本改变后另发新查询，不改写旧报告。

### 6.5 存储与接口边界

生产证据文件经现有 Blob/包 API 保存，后续平台解析任务通过 StorageEngine 读取固定版本。
规范事实、修订/接收记录及关系提交经 Raft 状态机持久化，查询索引作为可重建投影保存于现有引擎，
不引入独立图数据库。每条事实和其关系可见性在同一提交边界推进；批次允许逐项成功，不承诺整批原子接收。
规范登记元数据包含必要的版本、摘要和定位，即使源文件后续删除仍能展示已登记摘要关系。

Gateway 只做协议翻译，调用 StorageEngine 接口；不得访问 RocksDB 键或拼本地文件路径。
Web、SDK、转换 Worker 只经公开 API 交互，导入者不能直接写 DB；后台解析也不绕过引擎可见性和项目校验。
登记/索引的命令版本、快照恢复、幂等、索引重建和配置契约见 §14；本文只设计，不实际创建 CF、迁移或服务配置。
重建索引从已提交规范记录及修订顺序恢复，原始证据仍保留用于审计，不能仅依赖会被清理的外部文件重建历史事实。
重建期间显示索引覆盖水位；未覆盖的范围不宣称结果完整。

## 7. Web 页面与人工 SOP

### 7.1 页面行为

页面由查询入口、链路图、证据详情和影响列表组成。输入 episode ID、固定包/标注版本、run/candidate/release/service 身份后查询，
不默认将一个名字解析成最新版本。图上按关系区分数据来源、训练使用、评估用途、发布目标与实际运行。
链路图与列表使用相同 query_id 和权限；结果很多时可逐层展开，达到边界显示“已截断”并保留续查入口。

证据详情显示生产者声明、文件校验、关联核对、源文件可用性和修订历史；缺失/冲突不能只用成功色或连实线掩盖。
目标版本、安装版本、最后确认版本和实际加载版本分别展示。机器人相关行必带 observed_at/接收时间及“离线回传记录”说明。
能力按 enabled 能力标记控制入口，不能因接口偶然返回成功而视为已支持；本轮不改动页面代码。

### 7.2 端到端交付及排查 SOP

| 步骤 | 责任方 | 操作与产出 | 异常处理 |
| --- | --- | --- | --- |
| 1. 采集 | 采集端/操作员 | 创建稳定尝试、记录真实指令/控制/结果；使用模型时绑定实际会话 | 缺信息明示；未保存只回摘要和日志 |
| 2. 平台加工 | 接收方/转换/QC/审核 | 固定入库映射、转换帧映射、标注/QC/审核版本 | 转换失败保留原始包及失败任务 |
| 3. 训练交付 | 数据管理员 | 准入、冻结快照/划分/证据，经 USB 交付 | 不替换历史版本或放宽准入 |
| 4. 训练与评估 | 训练端/批准人 | 实际使用、恢复、检查点截止使用、固定评估和候选确认 | 失败及部分使用也反馈；未批准不当候选 |
| 5. 发布适配 | 外部适配方 | 记录源检查点到 Orin 产物的转换、版本及验证 | 缺来源或验证保留缺口，不宣称可启用 |
| 6. 启动与绑定 | 部署工具/运行时/控制桥 | 记录操作、新服务实例、实际加载、自检和 episode 使用会话 | 加载失败不记就绪，运动授权由外部决定 |
| 7. 摆渡导出 | 各端导出方 | 沿用原文件、可增加轻量索引，固定文件清单/摘要 | 逐项列外部引用和未携带项，不要求同批齐全 |
| 8. 保存与登记 | 平台接收方 | 校验后通过公开 API 保存固定版本，发起血缘导入（仅注册类型） | 逐条处理缺失/冲突；反馈/计划等未注册类型仅保存原文件并人工登记 |
| 9. 查询补证 | 平台使用者/原生产方 | 反向排查或正向影响查询，按 gaps 找生产方补证 | 不推测填充；新证据到达后关联并生成新报告 |
| 10. 人工处置与保留 | 负责人 | 导出清单，人工决定修标/补采/后续模型操作，登记资料清理 | 不自动重训、禁用或部署；保留历史摘要关系 |

## 8. 后续验收场景与实施状态

### 8.1 功能验收场景

下表为后续实现验收要求，**不是本阶段已执行的功能测试**。

| 场景 | 预期结果 |
| --- | --- |
| 完整已保存严重失败 | 反向关联实际会话到发布、适配、候选、检查点、实际训练数据及逐样本版本证据 |
| 成功仅摘要 | 无完整原始轨迹仍可查实际模型身份；不能因此认定已有完整训练示范 |
| 未保存失败 | 保留尝试/结果/会话/日志，明确无 HDF5、完整轨迹或虚构源帧 |
| 纯遥操作未使用模型 | 模型链不适用；训练数据链仍可追溯；固定 control_mode 不作真实控制证据 |
| 历史部署身份缺失 | missing/原因；不能按目标、last_confirmed 或时间最近会话回填 |
| 标注旧版本被判有误 | 只命中精确引用该版本的关系；新版本不改写旧快照/旧训练事实 |
| QC 过期、REVIEW 已 ACCEPT、REJECT、未解决审核 | 保留原结论和对应版本审核，沿用训练准入规则；血缘不自动纠正结论 |
| 仅快照包含/已排除/仅评估使用 | 三类分别显示，不计作已确认梯度训练依赖 |
| 实际使用记录不完整或检查点早于使用记录 | 标覆盖缺口或运行级关联，不把后续消费倒推给早期检查点 |
| 恢复训练/从旧模型初始化 | 新 attempt/父运行和源检查点可查，保留继承来源及累计消费证据 |
| 窗口跨 episode、源时间轴改变或额外数据 | 使用记录与冻结快照不一致标 conflict/invalid，不默认为合法训练来源 |
| 候选 pending/未批准 | 能查检查点和评估，不能显示已批准候选或合规发布 |
| 原生检查点与部署模型格式不同 | 两套清单摘要及适配证据分别可查，不直接比较成相同 hash |
| 证据乱序或引用未随批携带 | 合法声明 pending_reference，补齐后关联，首次记录不改写 |
| 批次文件缺失、损坏或格式不支持 | 逐项失败；有效项可登记，不能将整个 USB 视为全部成功 |
| 相同事实重传/文件重排或 JSONL 追加 | 稳定 record_id 和事实摘要识别已接收，不因整文件摘要变化重复建关系 |
| 同 record_id 不同事实 | conflict，人工处理，不覆盖或按时间自动取最新 |
| 合法修订或并行修订冲突 | 修订链、经办人/原因可查；并行不相容修订待人工处理 |
| 部署目标与实际加载不一致/旧进程仍存活 | 分别显示声明及冲突，不能声称该目标已成功使用 |
| 回滚/服务重启/掉电无退出记录 | 新 service_run；操作父子关系保留；不伪造正常退出或继续就绪 |
| 同机服务 ready 但未被任务使用 | 没有实际绑定证据，不自动建立 used_by_episode |
| 旧机器人状态/时钟偏移 | 显示观察/接收时间、事件序号及时间对齐缺口，不显示为实时或确切跨机因果 |
| 平台源版本 410/404/暂不可读 | 分别标 deleted/missing/unreadable，已有摘要关系可查，原文件不保证可取 |
| 未登记源证据已删除或索引重建中 | 报历史覆盖缺口/重建水位，不声称全量恢复 |
| 跨项目、只读导入或伪造平台审核人 | 按现有权限拒绝或不关联，不泄露跨项目记录，不产生可信审核事实 |
| 深度/节点上限、分页期间有新数据 | 固定登记水位、游标续读；截断显式提示，不输出“无更多影响”的误判 |
| JSON/CSV 导出和历史查询 | 与固定 query_id/水位一致，包含证据/用途/观察时间/缺口/截断说明 |

### 8.2 实施状态

| 能力 | 当前状态 | 后续责任 |
| --- | --- | --- |
| 包/版本/Blob、转换来源、标注/审核及项目权限 | 可复用已有能力，仍按实际接口核对 | 平台及现有组件 |
| 机器稳定尝试、真实控制/结果/指令来源、运行时会话绑定 | 前序设计与本文字段契约，尚待端侧适配 | 采集端/控制桥 |
| 固定训练快照冻结、引用保护及导出 | 当前代码已有实现；本次仅静态核对，未重跑运行验收 | 复用平台能力 |
| 实际消费/恢复/检查点使用记录、评估/候选反馈 | 外部记录契约待接入；首版消费记录可后补 | 训练端 |
| Orin 适配来源、部署导出、实际加载身份及生命周期记录 | 部署设计与本文记录契约，尚待实现 | 外部适配/部署/推理端 |
| 轻量索引、解析器、规范记录和血缘投影 | 代码/API 已实现（2026-11-24 回填），验收未闭环 | 平台，通过 StorageEngine 承接 |
| 血缘登记/查询/导出 API、Web 链路和影响页面 | 已实现（cv=11，验收未闭环），仅覆盖注册类型 | 平台后端与 Web |
| 验证反馈/主动学习计划及采集任务关系 | 专项已有设计，首版范围外 | 后续独立接入 |
| 自动禁用/重训/部署 | 本次范围外 | 后续独立设计 |

本阶段仅检查文档一致性、字段对应、JSON/JSONL 示例语法、本地链接与现有接口边界。
没有开发外部端适配、登记工具、索引/API/Web 页面，没有修改服务配置或运行训练、部署及无关构建测试。
以上为设计阶段结论；后续实现状态与验收边界以[实施状态](lineage-implementation-status.md)及 §17 为准。

## 9. 首版闭环、权责与公共规则

### 9.1 已确认的实施边界

平台自动登记内部事实，外部训练/发布/推理端通过移动介质交付记录，平台显式导入。
平台不联网访问隔离机器，不调度训练或执行发布；本项目提供离线格式检查和打包工具。
首版覆盖数据、转换、正式标注、QC、审核、训练清单、训练运行、检查点、评估/候选、
发布/适配、环境、部署操作、实际服务和任务使用。主动学习和采集任务管理关系留待后续。

首版最小闭环是“查通来源”。交付 100 条数据产生模型 A 时，可先查到 A 对应哪次运行、
哪份交付清单及其中 100 条数据，同时明确“实际使用尚未确认”。后补实际使用的 80 条记录，
新查询才显示已确认使用的部分；旧报告不回填。不要求第一版同时改造训练框架的消费跟踪。

### 9.2 隔离侧的最低记录

训练操作者可按样例填写 run-record.json，已有程序也可直接输出等价记录；工具只做校验和打包。
最少携带 training_run、checkpoint 和 model_release 三类记录及各自引用的清单文件：

| 记录 | 值必须已知的内容 | 允许缺少但必须说明的内容 |
|---|---|---|
| training_run | schema_version=1、run_id、attempt_id、snapshot_id、snapshot_sha256、frozen_config_sha256、training_status | 实际消费、评估、基座或恢复来源；gaps 列明缺项，不默认成功或无继承 |
| checkpoint | run_id、attempt_id、step、inventory_file、inventory_sha256；清单文件必须随批携带 | 权重文件可不携带；交接清单 external_refs 写明位置和摘要口径 |
| model_release | release_id、source 的 run_id/snapshot_id/checkpoint_inventory_sha256、model_inventory 的 file/sha256 | candidate_id/批准、适配、runtime、验证材料可以后补；对应关系不得冒称已批准、已适配或已加载 |

training_status 只声明运行结果，checkpoint 必须有已写成的清单，失败运行也可登记实际产生的检查点。
平台核对 snapshot_id 和 snapshot.json 文件摘要，交付文件摘要不替换平台 manifest_digest。
运行内多个 attempt 独立编号；数据/配置变更新建 run，恢复和初始化分别记录来源检查点。
没有来源材料不能由文件夹或模型昵称推断。旧材料未满足最低字段仍可原样上传；登记对应项 invalid，
对格式合法但引用待补的项使用 pending_reference。需要允许未知的字段在 Schema 中明确 nullable。

权重不必回传。随批的 checkpoint/model 文件清单校验通过，仅证明清单文件完整；清单内权重未携带时，
其字节没有经过平台核验，availability=missing，不能显示“平台已验证权重”。推理端加载声明也单列来源方报告。

### 9.3 身份、摘要与权限

新平台 ID 为 32hex；外部业务 ID 为 1..256 UTF-8 字节字符串，保留原值，不改大小写或去空格后合并。
JSON 新对象拒绝未知键，原有业务 payload 可保留扩展键但解析器只读取注册字段；重复键、非法 Unicode、
NaN/Infinity 和超出 ±(2^53−1) 的整数拒绝。文件摘要覆盖实际字节，对象摘要使用 RFC 8785 JCS。

平台实体不能由外部索引创建或更正。内部 producer 使用保留前缀 `platform/`，由引擎填入；外部上传此命名空间
或平台专用 record_type 为 forbidden_record_type。外部 producer 是生产者声明，平台另记认证导入者，
不把声明字符串当成已认证设备身份，也不把外部 reviewer 文本认作平台审核人。

| 操作 | 权限 |
|---|---|
| 能力、解析器、证据、导入结果、矛盾项和查询/导出 | 本项目 data.read |
| 发起/取消/重试导入、历史补登记、处理矛盾、清理报告 | 本项目 data.manage |
| 开关、重建索引 | 平台管理员；项目仍明确指定 |
| 内部自动登记 | 原业务操作通过原有权限校验；不额外要求其操作者有 data.manage |

认证项目来自请求上下文；跨项目/不可见对象统一 404，已可见但无操作权为 403。
Cookie 非安全方法要求 CSRF；程序会话沿用现有认证，不增加外部 Worker 领取接口。
请求与 apply 均核验当前授权；报告生成仅要求读权限，服务端保存查询投影不授予调用者业务写权限。

所有新写入及 trace/impact POST 必带 Idempotency-Key（1..128 ASCII）；作用域为主体、项目、方法、路径、key。
请求按 JCS 指纹化，同键同内容重放原状态/正文，同键异内容 409 idempotency_conflict；
默认保留604800秒，沿用 IDEMPOTENCY_TTL_SECONDS。重放先复核认证和可见性。
缓存过期后导入按 `(project,transfer_id,交接manifest字节SHA)` 返回已有任务；同transfer异内容409 lineage_transfer_conflict。
retry 复用该任务；事实仍按 §4.1 的 producer/record_id/record_sha256 去重。
查询幂等过期允许新建报告，不承诺相同条件永远复用一个 query_id。

## 10. 实体、解析器及关系注册

### 10.1 严格实体引用

Schema 的 entity_ref 是带 kind 的联合；未列字段不接受，禁止 latest。实体键不包含展示名称、接收时间或位置说明。

| kind | 身份字段 | 摘要规则 |
|---|---|---|
| episode/run/snapshot/review/evaluation/candidate/release/runtime/deployment/service | kind、id | 可选 digest 为内容断言，不另造一个同名实体；同不可变身份异摘要进入冲突 |
| package | kind、id、version | 可选 digest 指平台 manifest_digest |
| derived_episode | kind、id、version、episode_index | 固定派生包及集；可选 digest 指平台 manifest_digest |
| annotation/qc | kind、id、version、episode_index、digest | digest 参与身份，分别为标注摘要/完整单集QC对象的JCS摘要（§17.2） |
| checkpoint | kind、run_id、attempt_id、step、digest | digest 为原生检查点文件清单字节 SHA-256，参与身份 |

node_id=SHA256(JCS({project_id,identity:剔除可选断言digest后的引用}))前32hex；必须摘要参与身份的引用不剔除。
node_id 是索引键，原始引用仍完整返回。引用已知而正文未到的节点可展示为 PENDING_REFERENCE，
不能仅因它有 node_id 就认定主体存在。未知 root 返回404；已登记占位 root 可返回200及缺口。
外部 ID 与平台 ID 精确对应，禁止按昵称猜匹配。review 的 id 使用原 review_id；同名 step 不能替代 checkpoint digest。

### 10.2 首版解析器

机器注册表见 [parser-registry.json](examples/lineage-v1/parser-registry.json)，关系方向见
[relation-registry.json](examples/lineage-v1/relation-registry.json)。两表是实施契约，不能由上传者修改。
索引每项新增必填 payload_schema_version；§5.2 早期样例缺此字段，仅作业务解释，不作为有效首版输入。
定位选中一个完整对象后读取其 schema_version，与描述值必须相同；JSONL 从1开始定位，空行亦计行号。
只解析交接清单中列出且索引显式指向的记录，不自动扫描后缀猜格式。

| 来源/record_type | 支持格式和字段投影 | 产生的主体或事实 |
|---|---|---|
| 内部 platform_package/conversion/annotation/qc/review/snapshot | native@1；Schema 的 native_fact 是现有业务数据的确定性投影 | 固定包与逐集映射、转换成功、正式提交、固定QC、追加review、冻结成员及证据 |
| 外部 episode_summary | v1；episode_id、recording_status、deployment_ref | 实际尝试；明确服务绑定后才生成 used_by_episode |
| 外部 training_run | v1；§9.2，初始化/恢复来源可选 | run、声明使用的snapshot、继承来源 |
| 外部 checkpoint | v1；run/attempt/step、inventory文件与摘要 | checkpoint及produced_checkpoint；清单必须是inventory@1 |
| 外部 data_usage | v1；run/attempt、snapshot、scope、through_step、checkpoint摘要、coverage、items | 运行级实际使用，或截止特定检查点的train使用；val/test独立 |
| 外部 evaluation | v1；evaluation_id、checkpoint_ref、split、report文件/摘要 | 某检查点评估；split只能val/test |
| 外部 candidate | v1；candidate_id、checkpoint_ref、approval | 候选声明；只有明确APPROVED且有批准文件才生成approved关系 |
| 外部 model_release | v1；§9.2及来源、模型清单、runtime引用 | release及声明来源；不自动证明适配或批准 |
| 外部 model_adaptation | v1；checkpoint_ref、release_id、目标模型清单摘要、程序/配置摘要 | 源检查点到部署产物的适配来源 |
| 外部 runtime_manifest | v1；runtime_id及files_index | 环境身份，依赖明细从固定文件索引核对 |
| 外部 deployment_event | v1；deployment_id、robot_id、kind、目标、event_seq、at | 部署目标与操作；不建立加载成功关系 |
| 外部 runtime_event/runtime_loaded | v1；service_run_id、event_type、event_seq、observed_at，loaded时实际资产摘要 | 服务/实际加载；runtime_loaded只接受event_type=loaded，作为§5.3兼容名 |

native@1 不是把原业务 schema_version 改成1；是平台适配器输出的投影协议。适配器分别从现有 Manifest/
转换报告、正式JSONL、QC及workflow历史、冻结snapshot文件取值。native_fact 明确源版本/摘要/定位，
必要字段缺失时输出gap，不猜测生成成功关系；历史已删除且没有元数据的资料标不可恢复。
证据的source_ref与native_ref恰有一个非null：普通文件用固定包版本；冻结清单使用
native_ref={kind:SNAPSHOT_EXPORT,snapshot_id,sha256}，审核历史使用WORKFLOW_HISTORY及包/集/review_id/seq/摘要。
沿用已有清单导出或审核历史接口读取，不强制把内部证据重新发布成普通包。规范副本及定位随登记保存。
外部业务扩展键不参与推断，但仍属于payload，进入record_sha256，不能丢字段后去重。

内部适配器的字段映射固定如下；先沿已有引擎读取接口取得原对象，再投影，不能接收外部提交的links：

| 适配器 | 现有来源及确定映射 | 缺失处理 |
|---|---|---|
| platform_package | 已发布版本的package_id/version/manifest_digest及Manifest.entries；有明确episode_id的入库映射才建stored_as | 文件夹名、HDF5文件名或标签不能代替机器episode_id；缺映射只登记包 |
| platform_conversion | 成功转换的source_package_id/source_version和结果包；conversion/report.json的provenance.episode_map（兼容顶层episode_map）将path映射到episode_index | 逐集原始episode_id必须再经入库映射；映射歧义保留gap；失败任务不建converted_to |
| platform_annotation | 正式submit生成的annotation_version、annotation_digest、episode_index及role=annotation条目；逐行定位正式JSONL | 草稿、AI候选和仅prepare结果不生成正式annotated_as |
| platform_qc | 固定qc_ref的package_id/version、report_blob_id/report_sha256、annotation_digest及versions；从结果Manifest按blob_id找单集报告路径，以完整单集对象的JCS摘要区分集 | 先核对报告实际字节和被检标注，过期QC仍是历史事实，不能充当新标注准入 |
| platform_review | 追加review的review_id/review_seq、包/集、qc_ref、decision；正文摘要以现有导出序列化字节为准并保存该副本 | 缺review正文或精确qc_ref只建占位及gap，不按当前review回填历史 |
| platform_snapshot | 冻结snapshot.json的episodes[].evidence_file/evidence_sha256指向逐集证据；读取其中lerobot.package_id/version/episode_index及annotation/qc/review；核对splits_file/splits_sha256 | 仅冻结清单建snapshot_contains/uses_evidence；成员split由固定splits.json经episode_id映射，不能重新随机划分 |

这些字段可对照当前engine_training.cpp的冻结导出和workflow/annotation记录；本次静态核对不构成运行验证。
QC实体的id/version使用QC结果包，episode_index为被检集；digest为完整单集QC对象的JCS摘要，报告实际字节摘要另存source。
同一正式标注文件包含多集时annotation.digest仍沿既有annotation_digest，不改成逐行摘要，episode_index区分实体。
native_id/source_event采用“record_type/固定源身份/原业务修订”；超过business_id的256字节时，
改用“record_type/”加完整身份JCS的SHA-256，完整source_event作为内部元数据另存，避免截短碰撞。
单个源先按§17.1全局规则规范化links/gaps，再每100条关系确定性分片，
native_id附part序号后执行上述长度校验；每片仍受payload/提交字节限制，outbox记录已完成片号，全部提交才标源事件完成。
单片超限则保留可诊断失败，不截断关系冒充登记完成；补登记使用相同分片算法。

### 10.3 关系及传播

注册表逐项冻结 allowed_from/allowed_to、trace方向、impact方向和分类；反向并非机械遍历入边。

| 关系 | 存储方向 | trace / impact | 结论或用途 |
|---|---|---|---|
| stored_as / converted_to | episode→package / package→package | 入 / 出 | 来源；转换失败不建成功边 |
| derived_from / materialized_in | derived_episode→episode / derived_episode→package | 出 / 入 | 原始来源和固定派生文件 |
| annotated_as / checked_by / reviewed_by | derived_episode→annotation / annotation→qc / qc→review | 入 / 出 | 标注和准入证据 |
| snapshot_contains / snapshot_uses_evidence | snapshot→derived_episode / snapshot→annotation或qc或review | 出 / 入 | SNAPSHOT_ONLY，证据用途默认ADMISSION |
| declared_input_of_run | snapshot→run | 入 / 出 | DECLARED_SOURCE，实际使用尚未确认 |
| consumed_by_run | derived_episode或明确目标annotation→run | 入 / 出 | RUN_USAGE_ONLY，不能给运行的所有检查点背书 |
| consumed_for_train | derived_episode或明确目标annotation→checkpoint | 入 / 出 | CONFIRMED_TRAIN_USE，仅scope=CHECKPOINT且版本、步数一致 |
| used_for_val / used_for_test | derived_episode或明确目标annotation→evaluation | 入 / 出 | EVALUATION_ONLY，不能计入参数训练依赖 |
| excluded_from_run | derived_episode→run | 入 / 出（仅展示，不继续） | EXCLUDED，不能计入实际使用 |
| produced_checkpoint | run→checkpoint | 入 / 出 | 来源；经过此边不把声明或运行级使用升级为检查点确认使用 |
| evaluated_checkpoint | checkpoint→evaluation | 入 / 出 | 评估对象；仅评估支路 |
| proposed_as_candidate / approved_as_candidate | checkpoint→candidate | 入 / 出 | 候选声明 / 有批准依据 |
| declared_release_source / adapted_to_release | checkpoint或candidate→release | 入 / 出 | 声明来源 / 有适配记录；两者不互相替代 |
| requires_runtime | release→runtime | 出 / 入 | ENVIRONMENT，仅环境分支 |
| targeted_by_deployment | release→deployment | 入 / 出（仅展示，不继续） | PLANNED_TARGET |
| operated_service | deployment→service | 入 / 出 | 操作关联；不能替代loaded_by_service |
| loaded_by_service | release→service | 入 / 出 | CONFIRMED_LOAD表示收到完整实际加载报告，不是平台独立观察 |
| used_by_episode | service→episode | 入 / 出 | CONFIRMED_EPISODE_USE表示明确会话绑定 |
| initialized_from / resumed_from | run→checkpoint | 出 / 入 | 继承来源；保留来源分支的证据等级，不能绕过未知消费 |

关系键为端点、类型、scope及支持事实摘要的JCS摘要前32hex；同一事实重传不新增边。
精确计算对象为{from:端点身份,to:端点身份,type,scope,record_sha256}，端点身份沿node_id规则去除可选断言摘要。
evidence_id=SHA256(JCS({project_id,producer:producer.component,record_id,record_sha256}))前32hex。
内部事实也按 §4.1 的完整对象计算record_sha256：record_id=native_id，producer.component=platform/<record_type>，
version=native@1，occurred_at/event_seq/correction为null，payload为native_fact；不另用摘要算法。
不同事实对同一业务关联提供证据时保留独立支持边；结论按§13完整传播状态去重，模型数按终点实体去重。
读取时只返回水位内有效事实支持的边；pending/conflict关系以gaps及证据历史展示为断点，不放入edges（§17.6）。
审批、适配、加载、会话绑定是独立维度，不能用一个总confidence替代。

train实际使用只对data_usage.items中明确列出的固定derived_episode建立；coverage=partial仍可确认列出的部分，
其余未知。完整声明需覆盖整个scope、排除项和继承来源，否则降为partial并报原因。
RUN级使用不经produced_checkpoint提升为检查点使用；缺through_step或检查点摘要时只能RUN级。
先前检查点不能使用后续消费记录；CHECKPOINT记录的run/attempt/through_step/清单摘要必须全匹配。
使用items的input_roles区分观察、动作目标、指令、标注目标；未声明ANNOTATION_TARGET时，标注只作为ADMISSION来源。
明确声明ANNOTATION_TARGET且有正暴露时，还从快照逐集证据中固定的annotation建相同用途的使用边，
不能使用当前最新标注替代。缺精确标注引用只保留该成员的数据使用及标注目标缺口，不确认任意标注版本参与训练。
val/test边只进入评估分支，不能借运行或发布关联变成训练依赖。恢复来源要继续查，但不宣称逐样本贡献或失败因果。

data_usage.items可带evaluation_ref={kind:evaluation,id[,digest]}；仅val/test使用该字段。
生成used_for_val/test还须收到该evaluation且split、checkpoint_ref与使用范围一致；缺绑定保留用途声明和
REFERENCE_MISSING，不猜测该运行唯一或最新评估。固定成员和split均须匹配snapshot的证据及splits.json，
episode_id兼容写法只有在该快照内唯一映射到固定derived_episode时才接受；双写时两者必须一致。
sampling_exposures为0或未提供时不产生确认使用边，未提供记使用量缺口；
有exclusions且仍有正暴露时同时保留使用和排除事实，不能把部分排除当全未用。

model_release.source未写attempt_id/step时，以同项目run_id+checkpoint_inventory_sha256精确查找检查点：
恰好一个才关联，零个为pending_reference，多个为conflict；已写字段必须全部匹配，不能退回只按run查找。
candidate_id存在时再核对候选指向同一检查点；来源声明不自动生成approved_as_candidate。
evaluation.report、candidate.approval.evidence、checkpoint.inventory_file、model_release.model_inventory和
runtime_manifest.files_index必须在本批manifest.files内，校验实际字节；缺承诺文件为invalid，不能用external_refs替代。
APPROVED必须有actor/at及完整批准文件。adaptation的检查点、release和model_inventory摘要全部一致才关联，
program_version/config_sha256仅是适配方声明；未携带配置正文不能显示为平台已核验配置。

## 11. 完整 HTTP 契约

### 11.1 方法、类型和权限

下列路由均待开发，使用认证项目。请求/响应名称对应Schema的同名$defs；未写请求的GET使用路径/查询参数。
列表默认50、limit范围1..200；GET详情与逐项列表分开，不能把整批记录塞进任务详情。

| 方法/路径 | 请求 → 响应 | 权限 |
|---|---|---|
| GET /v1/lineage/capability | → capability | read |
| GET /v1/lineage/parsers | → parser_registry（全表有界，不分页） | read |
| GET /v1/lineage/collection-trace | plan_id、revision、limit/cursor → collection_trace_page | read |
| POST /v1/lineage/imports | import_create →202 import_task | manage |
| GET /v1/lineage/imports | state、limit/cursor → import_list | read |
| GET /v1/lineage/imports/{id} | → import_task | read |
| GET /v1/lineage/imports/{id}/items | status、limit/cursor → item_list | read |
| POST /v1/lineage/imports/{id}/cancel或retry | task_action → import_task | manage |
| POST /v1/lineage/trace或impact | query_create →200 query_page | read |
| GET /v1/lineage/queries/{id} | limit/cursor → query_page | read |
| GET /v1/lineage/queries/{id}/export | format=json或csv → 固定报告和当前可读性覆层 | read |
| POST /v1/lineage/queries/{id}/purge | task_action →200 query_tombstone | manage |
| GET /v1/lineage/evidence/{id} | → evidence_record | read |
| GET /v1/lineage/conflicts | state、limit/cursor → conflict_list | read |
| GET /v1/lineage/conflicts/{id} | → conflict_record | read |
| POST /v1/lineage/conflicts/{id}/resolve | conflict_resolution →200 conflict_record | manage |
| POST /v1/lineage/backfills | backfill_create →202 maintenance_task | manage |
| GET /v1/lineage/backfills/{id} | → maintenance_task | read |
| POST /v1/admin/features/lineage | feature_write →200 feature_record | admin |
| POST /v1/admin/lineage/rebuilds | rebuild_create（project_id）→202 maintenance_task | admin |
| GET /v1/admin/lineage/rebuilds/{id} | → maintenance_task | admin |

read/manage分别为data.read/data.manage。cancel/retry是两个实际路由，不接受客户端任意action/op。
trace与impact共享请求类型，方向由路由固定；GET续页不重查图。清理报告携带expected_revision及reason，墓碑返回410。
外部文件读取继续使用已有固定版本/Blob API，不提供任意本机路径或远程URL读取接口。

`GET /v1/lineage/collection-trace` 是采集任务历史的专用只读投影，不是通用 lineage
注册/回填：根为曾确认的 AL 计划修订（含确认后取消），沿冻结 `plan_ref` → 任务修订
固定引用 → 执行单 `collection_task_ref`/结项 `task_ref` 精确边展开。节点和边带稳定 ID，
冻结投影与 live 状态分开；旧执行单缺少权威 `collection_task_ref` 时，只用固定
`ref.sha256` 能否由 r1 任务引用重算证明，不能证明才保留为未绑定缺口，
不用当前任务引用回填。整页在单个 RocksDB Snapshot 上读取，读后比较恢复代次，恢复/关闭
返回 `snapshot_changed`；游标绑定项目、计划、修订、计划摘要和续扫键，不承诺跨 HTTP
请求同一快照。响应保持 `training_usage=unknown`，不声称已用于训练。
详见[采集任务管理设计 §7.3](collection-task-management-design.md#73-只读采集追溯collection-trace)。

import_create固定source_ref、index_path/index_sha256、transfer_manifest_path/transfer_manifest_sha256和transfer_id。
先核对已发布未删除版本与平台Manifest、两份索引文件的真实条目；根清单损坏同步422，不先创建成功任务。
其余逐项文件缺失/格式/业务问题由后台列结果。新任务QUEUED、revision=1、attempt=0，创建原子pin该输入版本。
源版本摘要不符409 lineage_source_conflict，版本不可见404，已删除410。字节上限同步413。

capability返回enabled、command_version=11、automatic_registration、external_import、supported_kinds、
limits、registration_seq、index_watermark、backfill_state。关闭时禁止新任务/新查询/新处理，
仍可读历史任务、证据和报告，允许取消和报告清理。已有业务操作不依赖血缘可用性。

### 11.2 错误和分页

错误形状 `{error:{code,message},details?:{...}}`，不按message判分支，不回显原始敏感payload。

| HTTP | code | 条件 |
|---|---|---|
| 400 | invalid_request | JSON、必需头、非法kind/字段/游标/参数 |
| 400 | lineage_watermark_out_of_range | 请求登记水位高于项目当前已提交水位；details返回requested_registration_seq/current_registration_seq |
| 401/403/404 | unauthorized/forbidden/not_found | 认证、操作权、可见性 |
| 409 | idempotency_conflict / lineage_transfer_conflict | 幂等键或transfer身份异内容 |
| 409 | lineage_revision_conflict / lineage_invalid_state | revision过期、非法任务/冲突动作 |
| 409 | lineage_source_conflict / lineage_disabled | 源版本摘要不符 / 能力关闭 |
| 410 | version_deleted / lineage_query_purged | 输入版本已删除 / 报告已清理 |
| 413 | lineage_capacity_exceeded | 请求、索引、文件、记录或报告配额超过硬上限 |
| 422 | lineage_invalid_index / lineage_invalid_manifest | 根索引/交接清单损坏、循环引用、清单不一致 |
| 429 | lineage_queue_full | 项目活动导入或保存报告配额已满 |
| 503 | cluster_version_too_old / lineage_index_not_ready | 成员能力不足 / 索引未覆盖请求水位 |

逐项status固定accepted/already_received/pending_reference/invalid/conflict/unsupported/canceled。
reason_code固定FILE_MISSING/HASH_MISMATCH/INVALID_PAYLOAD/UNSUPPORTED_PARSER/FORBIDDEN_RECORD_TYPE/
REFERENCE_MISSING/IMMUTABLE_CONFLICT/PARALLEL_CORRECTION/INVALID_CORRECTION/NATIVE_SOURCE_DELETED/
TASK_CANCELED；无问题为null。暂时I/O错误保留可重试任务，不冒充永久FILE_MISSING。

任务/矛盾列表按(created_at,id)升序，游标绑定项目、过滤、创建水位及最后扫描键；字段状态是当前读取值，
不是历史快照。最多扫描10*limit，空页可有next_cursor；truncated表示本页扫描预算触顶。
逐项按index_ordinal升序，返回当前status及initial_status，两者分开；引用补齐后任务原终结状态不回写。
query_page分页规则和稳定水位按 §13，不复用上述动态列表游标。

## 12. 导入、自动登记、修订与恢复

### 12.1 输入限制与逐项处理

UTF-8索引≤8MiB、每批≤10000条描述、单条payload≤1MiB、单个可解析业务文件≤64MiB。
交接清单≤10000文件，metadata文件合计≤256MiB；权重与原始视频不是本模块解析对象，不受此metadata总量计算。
不解压归档，不跟随符号链接；沿用平台路径段/冲突规则，拒绝绝对路径、上跳、反斜杠、重复路径和父子文件冲突。
JSON Pointer只取单个对象；JSONL行号必须存在，不重写文件。文件内容先经StorageEngine读取并校验，
规范结果在Leader提交前生成，apply只复核确定输入、源可用性、任务代次/授权和复制状态。

每次最多100条或512KiB规范结果写一次Raft；每条事实、关系、反向索引、接收记录、进度和幂等结果同批更新。
跨批不承诺原子。进度以已提交index_ordinal为准，失败或重启从首个未完成项继续。
源版本在执行期间pin；终结后释放任务pin，规范记录保留。后续源文件可按原策略删除，证据标不可读。

### 12.2 任务状态机

| 触发 | 行为 |
|---|---|
| 创建/领取 | QUEUED→RUNNING，attempt+1，执行epoch+1，服务端租约120秒 |
| 续租 | Leader处理器每30秒续租，带epoch；只更新仍有效租约 |
| 正常处理完 | 全部accepted/already_received为SUCCEEDED；存在待补、损坏、未知或冲突为PARTIAL，即使全部项均有问题 |
| 基础设施失败 | 保留已提交项，进入FAILED；last_error_code为lineage_source_temporarily_unavailable或lineage_storage_unavailable时可显式retry，总计最多3个attempt |
| 取消 | 追加cancel_requested；QUEUED直接CANCELED，RUNNING拒绝后续批次并在维护轮收束；已提交事实保留 |
| 显式retry | 仅FAILED且存在暂时错误、attempt<3，回QUEUED；不重试invalid/unsupported/conflict项 |
| 租约过期/切主 | 每5秒有限扫描，CAS旧epoch/截止时间后重排或FAILED；旧执行者后续批次拒绝 |

任务汇总包括initial_counts、current_counts、processed/total、attempt/max_attempts、revision、
cancel_requested、last_error_code、created/started/completed时间；initial_counts随首轮接收封口，current_counts随补证变化。
每个已处理项恰计入一种状态，两个counts的合计均等于processed，processed≤total。
initial_counts记录每项首次处理的状态并在任务终结后冻结；current_counts随后随关联复核变化。
SUCCEEDED/PARTIAL为本次处理已终结，原终结结果不随补证重写，不表示资料覆盖完整。
修复格式错误须新transfer和新固定包版本。

### 12.3 乱序关联和业务去重

稳定事实键为(project,producer.component,record_id)，相同record_sha256返回already_received；不同摘要生成冲突项。
新producer版本不改变命名空间。重传可以增加接收回执，不重复建立实体/关系或推进图水位。
同不可变业务身份异内容，即使record_id不同也冲突，不能绕过去重。

上述业务身份校验不等于“同一实体只能有一条记录”。不同attempt、使用范围和生命周期事件可以并存：

| 主体 | 固定断言与并存规则 |
|---|---|
| run | run_id的snapshot_id/snapshot_sha256/frozen_config_sha256固定；attempt_id区分启动/恢复，不同attempt的状态和恢复来源分别保存；同attempt状态变化须更正链或不同序号的事件依据 |
| checkpoint | run/attempt/step/清单摘要共同标识；同step不同摘要是不同检查点，不能按step覆盖；每个摘要必须对应清单真实字节 |
| data_usage | run/attempt/scope/through_step/检查点摘要定义覆盖范围；不同范围可并存；同一成员的split须一致，非负暴露数不跨重叠报告累加；重叠记录只合并已证实成员集合 |
| release/runtime/evaluation | 同id的源检查点/产物清单、环境清单或评估对象/split固定；补证可追加，变更实际资产创建新id |
| deployment/service | 同deployment的目标固定；同service的实际release/runtime/模型清单固定；不同event_seq的阶段/就绪/故障可并存，同一流同序号异事件冲突 |
| episode | 同episode的实际会话绑定不可用另一次服务替代；补字段或纠错须带更正依据 |

事件流的序号作用域为(producer.component,record_type归一后的业务流类型,主体id)，runtime_loaded归一到runtime_event。
索引event_seq/occurred_at非null且payload有对应字段时必须一致，否则INVALID_PAYLOAD。
producer之间对同一不可变断言给出不同值也进入同一矛盾组；人工决定不改原始材料，兼容的补充证据不因payload不同而冲突。

pending引用建立反向等待索引，新的主体或处理决定提交后将相关项入待复核队列；每轮最多100项。
每60秒另扫有限页兜底，保存扫描位置，避免只靠易丢失的进程通知。复核采用expected记录修订号CAS，
成功关联生成新的登记序号，保留首次接收状态/证据；合法缺口不使用耗尽后丢弃的任务重试次数。
缺口和冲突可长期保留，不将没有回传记录解释成实际未使用。

### 12.4 更正与人工决定

更正使用新record_id及correction={supersedes_record_id,corrected_by,corrected_at,reason}，
必须同producer、record_type、业务主体，不能变更不可变资产内容；资产内容变化应建新业务身份或版本。
更正链以明确父引用定序，不按源时间取最新。父记录未到为pending；环、跨主体或假平台记录为invalid。
两个不相容更正同时指向同一父记录时，主体进入CONFLICT，两个分支都不作为无争议当前依据。

conflict_resolution={expected_revision,decision,selected_record_sha256,reason}：
decision=SELECT_DECLARATION选择某一已登记且合法的声明，或REJECT_ALL拒绝本矛盾组；拒绝时selected为null。
理由必填≤512 UTF-8字节，服务端填actor/time和resolution_revision。只能处理外部来源声明，
不能覆盖平台包、审核、训练清单或被历史文件精确引用的摘要。修改决定用新revision，保留旧决定。
人工确认表示当前采用该来源声明，不将文件校验提升为真实训练/加载的独立认证。

## 13. 历史查询、影响分类和报告

### 13.1 固定登记水位

每项目registration_seq从1递增，分配于Raft apply；新事实、关联复核、更正、矛盾及人工决定等改变图认知的
事件才递增。无修改重放不递增。seq=0表示空图，不等于Raft日志索引或设备时间。
首次查询指定as_of_registration_seq或取已提交最新值；大于已知水位400 lineage_watermark_out_of_range，索引未覆盖该值503。

事实和支持边保留valid_from_seq/valid_to_seq（右开，未终止为null）。在指定水位先选当时有效修订和处理决定，
再构图；被取代说法及冲突分支进history/gaps，不作为无争议有效依赖。明确引用旧版本的边始终指旧实体，
更正仅调整相应声明的可采信状态，不把新内容替换到历史快照或检查点。
已登记但参考正文未到的引用进PENDING_REFERENCE节点及gaps；冲突可疑关系在gaps/历史保留供解释，不进入edges或传播。

### 13.2 遍历与限制

query_create={root,purposes,max_depth,max_nodes,max_edges,limit,as_of_registration_seq}；可省略后五项使用默认。
purposes默认全部：source/snapshot/declared/train/val/test/deployment/runtime；planning/diagnostic首版400。
类型的“入/出”遵循 §10.3，采用广度优先，按(relation_type,另一端node_id,relation_id)稳定排序。
purposes筛选结论分支，必要的中间来源节点仍保留，不能提前删掉连接train结果所需的桥接边。
visited按(node_id,传播状态,剩余深度)剪枝；同状态相同或更深路径不重复展开，环只保留回边不无限遍历。
报告保留已枚举子图；IMPACT的impacts包括每个可达非根实体的不同传播状态，TRACE的impacts为空。
同一终点同一传播状态保留一条最短说明路径，等长按关系ID字典序；不枚举指数级所有路径。

默认max_depth=16、max_nodes=1000、max_edges=5000；硬上限32/5000/20000。
另有单次扫描100000条边、单调钟执行预算2000ms、固定报告16MiB上限；每100条边检查时间。
触顶返回已枚举结果与DEPTH_LIMIT/NODE_LIMIT/EDGE_LIMIT/SCAN_LIMIT/TIME_LIMIT/BYTE_LIMIT原因，
保留边界节点，不将未遍历部分计作没有影响。BYTE_LIMIT按JCS报告字节裁剪完整记录，至少保留root及截断说明。
裁剪须同时移除失去端点的边、失去路径边的impact及其统计；保留的路径必须包含全部支持边和端点，不能输出悬空引用。
节点上限包含占位节点。完整计数仅针对已枚举子图；coverage明确标“平台已登记范围”，不声称外部全量。

classification固定SOURCE/SNAPSHOT_ONLY/DECLARED_SOURCE/RUN_USAGE_ONLY/CONFIRMED_TRAIN_USE/
EVALUATION_ONLY/EXCLUDED/PLANNED_TARGET/ENVIRONMENT/CONFIRMED_LOAD/CONFIRMED_EPISODE_USE；
is_inherited另列布尔，ADMISSION/ANNOTATION_TARGET等input_role另列，不能靠一个分类丢失其它维度。
经过loaded或used边增加观察结论，不提升前面的训练来源证据；每条impact行保留training_basis和runtime_basis。
两个已知训练样本可能映射到同一模型，模型数按实体去重，不把关联数量当失败原因或梯度贡献。

遍历状态包含classification、training_basis、runtime_basis、is_inherited及input_roles；
分支独立复制状态，不能把一条已确认路径的等级传播给另一条仅声明路径。
SOURCE结构边保持已有训练依据，snapshot包含设置SNAPSHOT_ONLY；declared仅在尚无RUN_USAGE_ONLY/CONFIRMED时设置DECLARED，
consumed_by_run设置RUN_USAGE_ONLY，consumed_for_train设置CONFIRMED；后续produced_checkpoint不升级RUN_USAGE_ONLY。
val/test和evaluated_checkpoint进入EVALUATION_ONLY支路，excluded只输出EXCLUDED并终止。
requires_runtime切入ENVIRONMENT支路并设training_basis=NOT_APPLICABLE，仅解释环境依赖；targeted设置TARGET_ONLY并终止。
loaded设置LOAD_REPORTED，used设置EPISODE_USE_REPORTED，保留原training_basis；继承边只设is_inherited=true。
classification优先反映当前运行观察/用途，training_basis独立保留；同终点相同classification但training_basis不同的结论
保留不同impact行，最短路径去重键为(终点,classification,training_basis,runtime_basis,is_inherited,input_roles集合)。
计数模型/机器人时仍按实体去重。等长路径比较完整relation_id序列的字典序，不能按关系名称决定胜出。

### 13.3 持久报告和当前可读性

在200响应前将完整已枚举结果封成受保护Blob，并提交query_id、revision=1、条件、水位、内容摘要及引用。
生成中断不留下成功报告；未引用Blob沿现有孤儿策略回收。图查询本身不触发外部文件读取或补采。
报告含nodes/edges/gaps/impacts/coverage、条件、水位、observed_at、truncated/truncation_reasons；
原始源文件的可读性核查在报告之外，避免每条边查询触发网络I/O。

分页将固定报告按nodes、edges、gaps、impacts顺序展平，limit为总记录数（1..200、默认50）。
query_page各数组只放本页相应项，并带cursor及完整已枚举counts；边的端点可在其它页，客户端按ID逐页合并。
cursor绑定项目、query_id、报告摘要和偏移，不能带新条件续查。has_next_page与truncated分别表达分页/遍历截断。
逐层展开以新root、新查询和相同水位进行；新报告单独展示，不合并计数冒充原报告未截断。

每次读取/导出重新核验项目权限，附availability_overlay={checked_at,items:[evidence_id,state,reason]}；
原报告的摘要与内容不变，覆层只表示当前文件available/deleted/missing/unreadable。
证据页使用固定平台版本元数据和已知对象状态核查，暂不可判定为unreadable，GET404/410按现有规则映射。
JSON导出 `{report,report_sha256,availability_overlay}`；CSV每行impact，带query_id、水位、时间、分类、
training_basis/runtime_basis、路径、证据、gap代码及truncation字段；零impact也输出REPORT行保留缺口和截断。
CSV单元格以=、+、-、@或控制字符开头时前置单引号，文件为UTF-8；CSV不作为可重导入的原事实格式。
CSV列顺序固定为row_type,query_id,as_of_registration_seq,observed_at,entity_json,classification,training_basis,
runtime_basis,is_inherited,path_json,evidence_ids_json,gap_codes_json,truncated,truncation_reasons_json。
数组/实体列使用紧凑JSON，布尔输出true/false，REPORT行的entity_json=null、classification为空，其余缺口仍填写。

报告与登记记录默认保留至人工清理。报告purge在逻辑上释放自己的Blob引用并保留轻量墓碑，GET/导出410；
物理 Blob 释放按 §13.3.1 的两阶段设计执行，当前尚未实现/验收。
每项目最多10000份未清理报告，触顶429；不后台静默删除旧报告。规范事实和冲突历史首版无物理删除接口。
源证据不因血缘自动永久pin，源删除保留摘要；运行中导入和已保存报告的自有Blob按 §13.3.1 受引用保护
（新报告由 typed hold，legacy 仅 protection-only）。

#### 13.3.1 报告 Blob 保护与回收（P2 目标设计）

本节是待实现设计，不是现状。现有血缘报告路径已有正文 Blob 发布编码、读取、墓碑/配额维护和
`lineage_report_audit.h` 只读判定；审计不写键、不授权 GC，`legacy_unprotected` 只是
“没有已落盘 owner”，不是删除授权。staging、typed owner/Phase A hold、legacy adoption 与
Phase B 回收均未实现/未验收。cv11/24 命令字节、apply 分支和已有 v1/v2 记录语义不变；
新增键只由新固定版本 op 写；实现时不改共享命令版本常量、parser/SDK 或通用对象读取语义；
通用对象写入仅增加 reservation 冲突拒绝，不改变既有对象内容/摘要规则。

**ID、保留与落点。** 不引入 `report-` 前缀；复用现有 opaque 32hex 对象 ID，避免 parser、SDK、
读取与对象校验的全面改动。stage op 用真实 replicated typed reservation 分配 ID：写
`lineage/report-stage/<seg(blob)>`，并检查 owner/object 冲突；通用对象/块写入在 `put_object`
前必须拒绝已有 report-stage/owner 的 ID，stage/publish 也必须拒绝已有 object/owner 的 ID。
报告语义只由 typed owner 表达，不靠 ID 形状。复用现有 CF，不新增 CF：

| 键族（CF） | 作用 |
|---|---|
| `lineage/report-stage/<seg(blob)>`（meta） | 写前 reservation：stage epoch、content identity、chunk/代际计划、目标副本、状态 |
| `lineage/report-owner/<seg(blob)>`（meta） | typed owner/hold：`owner_kind=report`、project/query/blob/sha/size、generation、state、adopted、gc_eligible |
| `lineage/report-retire/<seg(blob)>`（meta） | Phase B 精确证明：owner generation、purged revision、object digest、chunk 集/代际 |
| `lineage/query/<len>:<project>/<query_id>`（meta） | 现有 v2 receipt；不新增字段 |
| `lineage/quota/<project>`、`lineage/report-staging/<project>`（meta） | `reports` 计数；staging 数量/字节与保留的歧义 stage |
| `object/<blob>/chunk/<index>`（meta）、`chunkref/`（chunkrefs）、`chunkgc_pending/`（chunks） | 权威 hold、反向索引与既有逐代回收 |
| 幂等回执（idempotency） | 发布/清理重放 |

不写 `blob-owner/`：该键族是数据包归属，不是报告 hold；`chunkref/` 的 `o`/`s` 与
`blob-owner/` 都不能当作报告保护或删除授权。

**Phase A：写前 hold，禁止泛化 orphan 清理。** Phase A 只保护，不物理删除对象/块。

1. **STAGE**：计算规范报告、`query_id`、摘要/大小（≤16MiB），在项目内分配单调 stage
   generation 和 32hex 对象 ID。apply 严格读取报告记录和 `lineage/quota/<project>`：
   已有可见同摘要报告返回 `already_received`；已清理 410；异内容 409。staging 上限建议
   `LINEAGE_REPORT_STAGING_MAX_COUNT_PER_PROJECT=64`、
   `LINEAGE_REPORT_STAGING_MAX_BYTES_PER_PROJECT=268435456`；超限 429/413，损坏计数 fail closed。
   **保留的歧义 stage 也计入 count/bytes；不得靠丢弃未验证 hold 腾容量。**
   stage 记录与全部 chunk hold 必须在写任何副本文件前落盘；hold 未齐不得开始副本写入。
2. **写前 hold**：对每个 chunk index，在写任何副本文件前持久化 exact stage epoch、content
   identity（chunk_id/sha/length）、generation reservation、target replica list，并写
   `object/<blob>/chunk/<index>` 权威 hold；启用索引时同批写 `chunkref/<chunk>/o/<blob>/<index>`。
   hold 值至少含 `chunk_id`/`length`/`generation`/stage epoch/target replica list；既有 GC
   只取 `chunk_id`，附加字段不影响引用枚举。该键族由现有
   `collectAuthoritativeChunkRefs`/`decodeObjectFamilyChunkRefs` 读取，泛化 orphan sweep
   会把它算作引用。Phase A 失败/放弃的 stage 仍被 hold 保护，不得落入 generic orphan sweep；
   Phase A 不清理这些 hold，容量按 count/bytes 封顶并在满时拒绝新 stage。只有后续独立精确
   放弃流程/Phase B 证明才可交换其精确 chunk 集，或继续保留。
3. **写副本**：持 hold 写文件/复制；现有块提交路径不得用缺少 stage 元数据的值覆盖该 hold
   （同键写必须保持 stage epoch/generation/replica list），只补充块记录/代际。失败即返回；
   stage 与 hold 保留，不写 receipt/owner/配额，同请求可复用精确 stage，其他情况保留待审计。
4. **PUBLISH**：不使用 generic final `put_object`。一个新 publish applyBatch 一次安装
   COMMITTED object 记录、最终 `object/<blob>/chunk/<index>` holds、`chunkref/` 反向引用、
   报告 v2 receipt、typed owner `HELD`、`reports+1`、staging 计数/字节释放与幂等回执；同批用
   最终 hold 覆盖 stage hold（同键交换）并删 stage-only 键，保证没有“最后一个 hold 消失”的窗口。
   任一项失败则整批不生效：stage/hold 保留，报告、owner、配额均不写。

**失败与 purge 状态。** STAGE 拒绝 = 不写文件；写文件失败 = stage/hold 保留；PUBLISH 失败 =
对象/hold/stage 保留但报告不可见；以上均不进入 orphan sweep。新 purge op 在同一批次写轻量
墓碑、`reports-1`、owner `PURGED` 与 `purged_revision`；不物理删除对象/块。读取见墓碑即 410。
legacy 无 owner 时 purge 只写墓碑和配额，不补造 owner。发布重试遇到已清理 query 返回 410，
不得借同摘要复活。

**启用 fence。** 新增 replicated `report_blob_gate` 状态，由独立固定 op 登记；在其 apply 条目
之前，旧 cv11/24 日志按原字节重放。新 stage/publish 只在 gate 启用后可用。启用后，旧 publish
只能对已存在且无 typed/adopted row 的 legacy 报告做幂等重放，不得新建报告键；目标已有
typed/adopted row 时返回 409 且不写。旧 cv11/24 purge 在写墓碑/配额前必须检查
typed/adopted row；命中即 409，不得用旧墓碑覆盖 typed record。任何路径都不得从 legacy
tombstone 推断 owner 或 PURGED；typed row 与 legacy tombstone 并存时保留并记 gap，
Phase B 跳过。

**Legacy adoption（只保护）。** Phase A 维护 op 按页扫描可见 v2 记录；报告记录、
`report_blob_id`、对象 tenant/COMMITTED/摘要/大小全部精确一致才写 typed owner
`adopted=true`、`gc_eligible=false`、`state=HELD`，不改记录、revision 或配额。v1 内联无
Blob owner；已清理、损坏、缺对象、异项目、同一 blob 多报告引用等歧义记 gap、不写 owner、
保留对象。adoption 永不授权 GC。

**Phase B：原子交换，不先删对象再 `releaseChunks`。** Phase A 完成后才启用。候选仅限
owner `state=PURGED`、`gc_eligible=true`、`adopted=false`、exact generation 的 typed 报告；
报告墓碑 `purged_revision` 与 owner 一致，object digest/chunk 集与记录一致。
变更前做权威引用检查：object holds、chunkrefs、OPEN/ASSEMBLING 会话、其他在途 stage
reservation/assembly 全部计入，包括 stage 记录中已预留但尚未落 hold 的 chunk/代际；
只排除本报告自己的精确 hold。每个 chunk 必须由本报告独占且
当前代际与记录代际精确相等；出现任何其他引用、共享、旧/歧义、未注册/不完整、或在登记前
已存在的文件窗口而未独立证明者，保留对象与全部 hold，不进入 GC。
检查通过后，一个 applyBatch 原子地把每个精确代际交换为现有 v2 删除意图（与
`delete_chunks_v2` 同一写集）：写 `chunkgc/<chunk>` 墓碑、推进 `chunkgen` max_gc、写
`chunkgc_pending/<chunk>/<be64 generation>`（generation/target replica list 取 hold 记录），
并删 chunk 记录；同批删除报告 object 记录、本报告 own `object/<blob>/chunk/<index>` holds、
own `chunkref/` 与 stage 键，owner 置 `RETIRING`。删除目标只取 final hold 记录的 exact
generation；chunk 记录当前代际只作等值
核对，绝不重读 latest generation 决定删除。任何代际/引用/摘要不符则整批放弃并保留。之后由
现有 `processPendingChunkGcV2`/`ChunkRetireOutcome` 逐副本 retirement：仅
`kDeleted`/`kAlreadyAbsent`/`kNewerPreserved` 算确认，`kRetry` 保留 pending；全部确认后
owner 置 `RETIRED`，报告墓碑保留。

**设计决定。** D1：32hex opaque ID + replicated typed reservation，不引入前缀。
D2：Phase A hold 放现有 `object/<id>/chunk/<index>` 键族，靠既有 GC/反向引用枚举生效。
D3：发布不用 generic `put_object`，object/report/owner/receipt/quota/staging 同一 applyBatch。
D4：Phase B 用一次原子交换复用 `chunkgc`/`max_gc`/`chunkgc_pending`，不先删对象后 `releaseChunks`。
D5：legacy/共享/歧义/未注册/登记前文件窗口一律保留；启用后旧 publish/purge 先 fence。

**判定用例。**

| 用例 | 期望 |
|---|---|
| 新报告 happy path | STAGE→写前 hold→副本写入→PUBLISH 单批 receipt/owner/quota；无 hold 空窗 |
| staging/quota 超限 | 写文件前拒绝；保留的歧义 stage 仍占 count/bytes |
| 写文件失败 | stage/hold 保留；无 receipt/owner/quota；不进入 generic orphan sweep |
| PUBLISH 失败 | stage/hold 保留；报告不可见；无 owner/配额；可复用精确 stage |
| 同 query 同摘要/已 purge 重试 | 幂等返回或 410；不覆盖、不复活 |
| purge | 墓碑+配额递减+owner PURGED 单批；不物理删除；读取 410 |
| 启用后旧 publish/purge 命中 typed/adopted | 409 且不写；不得用 legacy tombstone 推 owner/PURGED |
| legacy 可见 v2 无 owner | adoption 写 adopted HELD、gc_eligible=false；记录/配额不变 |
| Phase B 精确独占 | 单批交换 tombstone/max_gc/pending；逐副本确认后 owner RETIRED |
| Phase B 共享/歧义/未注册/登记前窗口 | 整对象与 hold 保留，不进入 GC |

**已知证明缺口。**

- 当前只有只读审计和发布编码；没有 staging/owner/Phase A hold/Phase B 写入路径或活跃报告 GC。
- 未验证真实多节点逐副本 retirement、崩溃/掉电、RPC 不可达、部分副本失败与报告专用引用检查。
- 未验证 replicated gate、旧 publish/purge fence、混合版本旧 Leader 行为及历史重放边界。
- 未盘点 legacy 报告与 retained ambiguous stage 数量；adoption 未实现，容量/配额压力未验收。
- 未审计所有通用对象/块写入路径对 report-stage/owner reservation 的冲突拒绝；也未证明
  报告 retire 与 orphan/快照/在线重建并发无删除竞态。

## 14. 引擎接口、复制和运维

### 14.1 接口和记录

StorageEngine增加ILineageStore：lineageCapability/listLineageParsers、create/get/listLineageImports、
listLineageImportItems/actionLineageImport、createLineageQuery/getLineageQuery/exportLineageQuery/purgeLineageQuery、
getLineageEvidence/list/get/resolveLineageConflict、create/getLineageBackfill、setLineageFeature/create/getLineageRebuild。
方法参数固定认证上下文、project、路径ID、Schema请求和幂等键，返回现有EngineResult；Gateway只翻译HTTP。
内部方法appendLineageOutbox/processLineageJobs/reconcileLineageReferences只供领域事务/维护调用，不暴露任意事实写API。

复用现有MetaState CF，不引入图数据库。逻辑键前缀如下；编码采用现有keycodec转义，不能直接拼未转义外部ID。

| 前缀 | 数据 |
|---|---|
| lineage/feature；lineage/seq/<project> | 功能revision；项目登记序号 |
| lineage/outbox/<project>/<source_event> | 原业务事务保存的待登记事项、源引用/必要投影及处理进度 |
| lineage/import/<project>/<id>；lineage/transfer/<project>/<id> | 任务/租约；不随HTTP缓存过期的交付身份 |
| lineage/item/<project>/<import>/<ordinal> | 初次状态、当前状态、事实/证据引用 |
| lineage/fact/<project>/<fact_key>/<record_sha> | 原始payload规范副本、摘要、来源、修订及可见区间 |
| lineage/lifecycle/<project>/<source_event> | 删除/停用审计回执；无图可见区间，不推进registration_seq（§17.4） |
| lineage/entity/<project>/<node>；lineage/edge/<project>/<relation> | 主体/支持关系及历史可见区间 |
| lineage/conflict/<project>/<id>/<revision> | 矛盾组及追加的人工处理 |
| lineage/wait/<project>/<reference>/<fact> | 待补引用反向索引 |
| lineage/graph/<project>/<generation>/... | 按端点、类型和有效区间的派生邻接索引 |
| lineage/query/<project>/<id> | 固定报告元数据、Blob引用或清理墓碑 |
| lineage/maintenance/<project>/<id> | 补登记/重建任务和扫描位置 |

事实保留足够的确定内容和修订事件，源文件已删除仍能重建关系；不能只存原文件路径。
正文大对象走已有Blob/ChunkStore，Raft批次上限512KiB，payload过大按 §12 拒绝不静默截断。
同事实的首次接收和更正内容不可变；可见区间结束及新历史事件在同一WriteBatch提交。

### 14.2 内部自动登记与补登记

源触发点：版本发布及删除、转换终结、单集正式submit、规则QC完成、人工review追加、snapshot冻结/停用。
原业务命令在血缘已启用时，与业务事实同事务写确定性source_event及投影或稳定引用；source_event由
业务对象固定身份+事件类型+原业务修订生成，不依赖本机时钟随机数。删除事件携带必要旧身份/摘要。
删除/停用按§17.4仅追加审计回执，不新增边、关闭旧边或推进图水位；文件当前状态由availability_overlay提供。
提交时不执行图遍历或文件解析；失败不创建半个outbox。领域事实已成功但后台失败时，待办保留。

开启前从当前可读取的固定版本/历史记录补登记，起始扫描水位固定，扫描位置入Raft；扫描期间新事件仍进outbox。
补登记和实时路径使用相同source_event去重。按真实版本列表遍历，禁止猜1..latest；快照、workflow历史分别扫。
已清理正文且元数据不足时记NATIVE_SOURCE_DELETED，不声称覆盖以前所有历史。
只有回填到起始水位且待办追平时可报告本次平台可恢复范围已覆盖；全链完整仍取决于外部回传。
关闭期间的业务操作照常执行，不要求新版本命令；重开必须执行新一轮补登记并显示空档覆盖情况。

### 14.3 命令版本、快照和索引

当前源码 `include/engine/command.h` 的最高版本为 `kCurrentCommandVersion=44`（2026-12-07
核对；旧文“当前最高版本 11”是已过期的历史快照）。最高版本只表示本二进制可理解的命令版本
上限，不改变各命令的固定字面版本：QC 固定使用 cv=10（安全阈值 9、写请求/配置/提交/能力
领取均为 10），血缘固定使用 `kLineageCommandVersion=11`，血缘维护固定使用
`kLineageMaintenanceCommandVersion=24`，均不得回改；当前最高版本由主动学习 cv41/42/43 与自动 Placement cv44
等独立登记的固定字面量抬高，不改变旧命令语义。

历史记录：AI 曾仅预留 cv=12、血缘曾讨论 cv=13 协议草案；二者在仓库内仍无对应登记常量与
apply 分支，属未实现的早期预留，不计入当前节点能力，也不得据此放行对应写入。已落盘的
QC=10、血缘=11、血缘维护=24 不回改。

`quality_interpretation_version=2` 一类语义版本字段只解决**历史回放**区分，不阻止运行中的旧
cv=10 或旧血缘 cv=11 写入方忽略新字段而混跑分叉；启动水位是事后防降级，不证明提交前能力。
混跑风险**尚未闭环**：不得把历史回放兼容写成滚动升级验证通过，也不在本文件单方面认定某个
部署方式已是发布前提。

- **隔离范围**：历史日志解释隔离只作用于回放语义，**不等于**新旧二进制混跑安全。旧 cv=10
  进程（或旧血缘 cv=11 写入方）可能完全忽略 QC 语义版本字段，照旧写日志并继续服务。
- **门控现状**：提交入口 `commandVersionAcceptedForSubmission` 按已上报命令版本拒绝能力不足的
  提交（`503 cluster_version_too_old`，cv≥5 要求全部 voter 与 learner），cv=11 血缘写入已受其
  约束；但它证明的是**命令版本能力**，旧 cv=10/11 进程上报同一个数字即可通过，语义版本仍无
  提交前协商。`GET /v1/lineage/capability` 与 `/v1/quality/capability` 的 `command_version`
  是只读报告，供人工核对；本轮不新增 cv 协议、不改门控算法。
- **可选待批准方案**：全部节点停机升级到同一构建并禁止旧构建重新加入**只是一个候选方案**，
  尚未批准、未演练、未验证；采纳与否由发布裁决决定。在此之前不得对外写成“部署流程已通过”
  或“升级方案已验证”。
- **AI cv=12**：仍只是未实现的预留号，不因上述讨论而启用。

新增lineage_admin/import_create/import_lease/import_batch/import_action/reconcile/conflict_resolution/
query_publish/query_purge/maintenance等固定op；带自动登记的原业务命令使用明确cv=11扩展路径。
无血缘功能时原命令版本不抬高；开启后不得落回旧写路径漏待办。能力门控覆盖全部voter/learner，
旧/未知/未确认成员返回503 cluster_version_too_old；写入11之后不支持降级旧二进制。

规范记录、outbox、任务/租约、seq、报告引用及派生索引随现有MetaState快照和InstallSnapshot恢复。
apply不读取网络、文件、本机时间或环境配置，时间/限额/源校验内容由Leader固化于命令，apply复核当前复制条件。
必须原子：业务+outbox；导入创建+身份+pin；逐项事实+边+邻接+seq+checkpoint；冲突决定+可见性；报告+引用；purge+引用释放。

索引重建采用新generation：从规范事实及修订事件按seq恢复，在线新变更同时写当前代和正在重建代。
重建完成追平到一次提交的seq后，Raft原子切换active_generation；未完成不替换旧索引。
旧索引有效时继续服务；旧索引损坏则新查询503，历史已保存报告仍可读。回收旧代先确认无读取句柄，
不影响规范记录或报告；恢复中显示覆盖水位，不伪装全量完成。

### 14.4 配置和运行门槛

新增有效配置（本次只设计）：LINEAGE_ENABLED=false、LINEAGE_JOB_LEASE_SECONDS=120、
LINEAGE_JOB_MAX_ATTEMPTS=3、LINEAGE_MAX_ACTIVE_IMPORTS_PER_PROJECT=20、LINEAGE_MAX_REPORTS_PER_PROJECT=10000。
解析/查询硬限制见 §12–13，首版不允许用户抬高；服务端配置中影响裁决的值随创建命令冻结。
后台每5秒处理任务，pending兜底扫描60秒；每轮有界，记录积压、最老待办年龄和处理错误。
feature关闭阻止新导入/查询/决定。QUEUED/RUNNING导入在关闭命令后拒绝新批次，按cancel收束为CANCELED，
未处理项记canceled/TASK_CANCELED并释放pin，已提交事实保留；不自动重开已取消任务。
重新启用后以新Idempotency-Key和新transfer发起剩余材料导入，已有事实去重；暂时失败且未被关闭取消的任务仍按retry规则处理。
补登记/重建保存扫描位置后停在QUEUED，重开续做；保留历史读和人工核心业务。

指标至少包含lineage_outbox_pending、lineage_imports_total{state}、lineage_items_total{status}、
lineage_registration_lag、lineage_queries_total{direction,truncated}、lineage_conflicts_open及reconcile/rebuild耗时。
日志只写任务/实体ID、摘要、序号和code，不写完整payload、外部敏感路径或认证令牌。
发布顺序：全部节点支持11→部署适配器/离线工具/Web→Schema与样例校验→小项目补登记→检查覆盖→启用导入查询。
真实训练/发布/机器人联合验收独立执行；模拟数据通过不能证明生产记录真实性。

## 15. 离线工具和 Web 交互

### 15.1 无网络工具

提供两个待实现命令，随Python发行包携带Schema/注册表及其固定版本，不运行时下载：

```bash
sp-admin lineage check --input <交接目录> --json
sp-admin lineage pack --input <业务材料目录> --records <记录描述JSON> --transfer-id <ID> --created-at <RFC3339> --output <新目录> --json
```

不要求storage-root/server-bin/平台凭据；纯文件操作，不读DB、不调训练框架、不联网。
records文件是index.record数组，操作者给稳定record_id、producer、定位、事件时间及更正依据；
pack计算真实source.sha256，payload_schema_version取已声明值核对，不能自动编造身份或加载成功。
pack保留业务文件原字节，复制明确列入的业务文件与依赖元数据；权重不默认递归收集，external_refs显式列出未携带项。
未列入的材料目录文件不打包、不解析；符号链接/路径逃逸拒绝。输出目录必须不存在，先建临时兄弟目录，
校验完成后原子改名；失败清理自身临时目录，不覆盖原数据。生成固定index、manifest、checksums，摘要无循环。

records文档形状为pack_records={records,external_refs,metadata_files}，metadata_files为显式相对路径数组。
index不包含自身摘要；manifest.files包含index及全部metadata_files，排除manifest/checksums；checksums覆盖manifest和files。
check逐一核验清单、摘要、Schema和本批可满足引用，外部明确未携带项报gap；0=本批格式/完整性通过，
不表示训练/发布成功或外部引用都齐全；1=无效材料/缺少承诺文件，2=命令参数错误。JSON输出tool_report。
上传后构造平台Manifest：至少一份业务记录为raw，其余索引/交接清单为auxiliary；保留原路径，固定发布版本。
离线manifest.files与平台Manifest.entries是两种对象；包创建/上传继续使用已有API。

### 15.2 页面和状态

| 路由 | 内容/动作 |
|---|---|
| /lineage | 选择实体类型，输入精确ID、版本和必要摘要；trace/impact、用途过滤；可选历史水位 |
| /lineage/queries/:id | 链路图/表格/影响清单同一报告；续页、证据、导出；边界节点可新查相同水位 |
| /lineage/imports[/:id] | 选择已发布证据包及索引，创建/进度/逐项结果，取消或基础设施重试 |
| /lineage/evidence/:id | 原声明、校验维度、源文件可读性、首次/当前接收状态、修订及处理历史 |
| /lineage/conflicts[/:id] | 差异、双方依据、人工SELECT_DECLARATION/REJECT_ALL；manage权限才有按钮 |

搜索不按昵称或latest自动选择。报告明确展示“声明交付100条”“已确认使用80条”“其余未知”；
没有消费记录不能显示0条已使用；实际加载/任务使用报告均带观察时间和“离线回传”说明。
图中未知/冲突/声明/确认使用使用文字标记及不同线型，不能只靠颜色。
加载失败、无登记、待补证、矛盾、文件删除、查询截断、真正无关联分别处理。

页面先读capability。关闭时保留历史入口，新操作显示原因；任务3秒轮询，终态/离开停止。
同一写入响应丢失复用key；409保留输入，刷新revision供人处理，不自动覆盖。
切项目、root、报告或注销递增请求代际，丢弃旧响应；图分页按node_id/relation_id合并，不从当前页推算总量。
摘要缺失允许展示缺口，但不能把未知值渲染成0/成功。管理员处理矛盾只改变新水位结论，旧报告给出另查最新入口。

## 16. 文档闭合、开发顺序与验收矩阵

开发顺序：Schema/注册表与校验器→cv11/原子待登记及规范存储→自动登记/补登记→离线check/pack→
导入/恢复/引用复核→固定水位查询/报告→矛盾处理→Web→分布式与真实离线联调。
Schema、样例和方向表属于开发依据，不能作为已实现服务的通过证据。

下列场景均为后续验收要求，初始NOT_EXECUTED。C=契约，E=引擎/HTTP，T=离线工具，B=真实后端浏览器，
D=分布式，R=真实隔离训练/发布/机器人交接。既有训练快照测试不代替血缘测试。

| 场景ID | 输入/操作 | 必须结果 | 层次 |
|---|---|---|---|
| JA-LINEAGE-001 | 原始→转换→标注/QC/review→冻结100成员 | 自动登记精确版本及证据；不改变业务结论 | C/E |
| JA-LINEAGE-002 | 只有run/checkpoint/release，无usage及权重 | 可从release追到交付100条；DECLARED_SOURCE，使用未知，权重未在平台 | C/E/T/B |
| JA-LINEAGE-003 | 后补80条CHECKPOINT消费，coverage=partial | 新报告80条确认；剩余20未知；旧报告仍只声明来源 | C/E/B |
| JA-LINEAGE-004 | RUN级/早检查点/后步数/val/test/排除 | 不误计检查点训练；用途与覆盖分别显示 | C/E |
| JA-LINEAGE-005 | 机器人材料先到，训练材料后到 | pending补关联，首次状态保留；没有加载记录不虚构 | C/E/B |
| JA-LINEAGE-006 | 相同事实重传、追加JSONL、换行号/transfer | 接收回执可增加，事实与影响计数不增加 | C/E/T |
| JA-LINEAGE-007 | 同身份异内容、并行更正、处理并发 | 冲突显式；manage可追加决定；CAS拒绝旧revision | C/E/B |
| JA-LINEAGE-008 | 更正链/环/跨主体/伪平台审核 | 合法更正留历史；非法拒绝，不改平台版本/历史报告 | C/E |
| JA-LINEAGE-009 | 原业务提交与待登记边界故障 | 业务+待办全有或全无；后台失败仍可恢复 | E/D |
| JA-LINEAGE-010 | 登记中切主/重启、旧epoch、响应丢失 | 从checkpoint继续，旧执行者不提交，不重复事实 | E/D |
| JA-LINEAGE-011 | cancel与batch提交顺序互换 | 按日志先后裁决，已登记事实保留，无半条关系 | E/D |
| JA-LINEAGE-012 | 分页中新增/修正；历史水位查询 | 固定报告/游标稳定；人工决定只影响新水位 | C/E/B |
| JA-LINEAGE-013 | 高扇出、环、深链、超时/字节触顶 | 有限遍历；完整截断说明；计数仅已枚举子图 | C/E |
| JA-LINEAGE-014 | 源文件删除/暂不可读、报告purge | 摘要关系留存；当前覆层准确；purge后410 | E/B |
| JA-LINEAGE-015 | 索引重建期间写入、快照安装 | 追平后原子切代；无源文件也能恢复已登记事实 | E/D |
| JA-LINEAGE-016 | 跨项目、只读导入、提交前撤权 | 404/403，apply再核验，无伪可信事实 | E/B |
| JA-LINEAGE-017 | 路径上跳/软链/坏摘要/未知版本 | 工具/服务一致拒绝对应项；合法项部分成功 | C/E/T |
| JA-LINEAGE-018 | 最小材料pack→check→上传→导入 | 无网络、无DB、无权重也能查来源，交接与平台摘要分开 | C/T/E |
| JA-LINEAGE-019 | 图/列表/JSON/CSV、零结果/截断 | 同query_id/水位/分类/缺口；CSV保留REPORT行 | C/E/B |
| JA-LINEAGE-020 | 关闭重开、旧成员、历史补登记 | cv11门控；核心业务继续；恢复范围/历史空档显式 | E/D |
| JA-LINEAGE-021 | 真实隔离机与移动介质多次交接 | 核对实际ID、字节摘要、材料位置和缺口；无实时状态假象 | R |

本次仅运行样例Schema、摘要/清单、注册表、关系预期和本地链接校验；结果见样例说明。
运行中的 API、离线命令和 Web 已实现（2026-11-24 回填）；E/T/B/D/R 验收仍未全部执行。
能力状态按 `CURRENT`（代码/API 已实现）记录，不得据此把任何未执行验收标为通过。

## 17. 引擎实施决策附录（2026-11-11）

本附录是native@1及首版契约的规范补充；修改Schema与合成向量不表示引擎已经实现。

### 17.1 内部投影在计算摘要前规范化

JCS保留数组顺序，因此**实时登记、历史补登记、重试和索引重建必须共用同一内部投影规范化函数**：

1. 每个link的input_roles按字符串UTF-8字节升序排序并去重。
2. links按`(type, JCS(from), JCS(to), scope, JCS(input_roles))`升序排序；引用使用完整对象，
   包含可选摘要断言。字符串与JCS结果均按无符号字节比较，不用本地语言排序规则。完全相同link只保留一条。
3. gaps只有field/reason，按`(field, reason)`的UTF-8字节排序，完全相同项去重；不得把gaps套用link的排序键。
4. 排序去重后再每100条link分片；单片不加part，多片从1开始附`/part/000001`等至少六位十进制序号。
   每片复制相同的已规范化gaps和源引用，再计算native_fact的record_sha256；native_id长度规则沿§10.2。

from/to可选断言摘要仍留在native payload中；仅计算node_id/relation_id时沿§10剔除非身份摘要。
原业务对象中的events/issues/episodes等数组保持原顺序，**外部payload也不做上述排序**，仍按未改写对象计算摘要。
apply核对投影已经规范化及注册表约束，不接受非规范数组后自行落库；同一source_event的实时/回填结果必须逐字节相同。

### 17.2 QC实体的唯一摘要对象

`qc.digest = SHA256(JCS(parseStrict(qc/episodes/{episode_index:06d}.json的完整对象)))`。
使用已发布QC结果包中的单集文件，包括schema_version、episode_index、annotation_digest、decision、scores、
events、issues及所有实际扩展字段；不能取qc/index.json的汇总行、decision子对象或平台补充issue_id后的对象。
episode_index与被检标注摘要必须匹配。source.path固定该单集路径，locator为整个对象的JSON Pointer `""`，
source.sha256/report_sha256是**原文件字节**摘要，与qc.digest分开保存。
只改变文件空白/对象键顺序不改变qc.digest；数组顺序或任意字段值变化会改变它。缺单集文件时不从索引推造QC实体。

### 17.3 每种关系的scope和角色约束

[关系注册表](examples/lineage-v1/relation-registry.json)逐项新增必填allowed_scopes、allowed_input_roles、
min_input_roles。Schema的relation_assertion和edge按type施加同一限制；解析阶段和apply都核验，不能仅由Web约束。

| 关系 | allowed_scopes | input_roles |
|---|---|---|
| consumed_by_run | RUN | 至少1项使用角色 |
| consumed_for_train | CHECKPOINT | 至少1项使用角色 |
| used_for_val / used_for_test | RUN、CHECKPOINT，沿来源data_usage.scope | 至少1项使用角色 |
| excluded_from_run | RUN、CHECKPOINT，沿来源data_usage.scope | 可空；非空时仅使用角色 |
| snapshot_uses_evidence | RECORD | 必须且只能为ADMISSION |
| 其余关系，包括snapshot_contains | RECORD | 必须为空数组 |

使用角色只允许OBSERVATION/ACTION_TARGET/INSTRUCTION/ANNOTATION_TARGET/UNKNOWN；源usage未声明角色时投影为UNKNOWN。
ADMISSION是已有快照证据语义的唯一非使用例外，不能混入训练使用角色。scope不受调用方随意覆盖，且参与relation_id。

### 17.4 删除/停用只记录审计证据

VERSION_DELETED、SNAPSHOT_DISABLED、SNAPSHOT_PURGED写入Schema定义的native_lifecycle_receipt，
复用outbox事务和source_event去重，保存删除前固定subject、源摘要/修订及原事件时间；**不作为native_fact创建图事实**。
回执落`lineage/lifecycle`，receipt_sha256为该对象JCS的SHA-256；接收时间和处理进度另存，不进入回执摘要。
同source_event同摘要重放不新增回执；同source_event异摘要作为内部投影不一致挂起待办并告警，不覆盖回执、不制造外部声明矛盾组。
source_sha256沿删除前证据的source.sha256：包为Manifest证据副本字节摘要，快照为冻结文件字节摘要；
subject.digest仍沿实体原摘要口径，包的manifest_digest不能替换source_sha256。
这是内部生命周期处理分支，不新增第七个native解析器，也不开放外部导入或独立HTTP写入/读取入口。

回执不创建实体/边、不关闭旧边、不改变节点状态、不分配registration_seq；随MetaState快照保存。
既有事实、历史报告及其摘要不变，当前源文件可读性一律走overlay。停用但文件仍在为available，
reason说明停用不代表删除；purge/版本删除按当前对象事实映射deleted/missing，临时故障为unreadable。
在首次登记前已删除且不能恢复的内容只报告覆盖缺口，不借删除回执补造原始关系。

### 17.5 六类内部适配器的引用组合

完整输入、投影和期望哈希见[内部适配器样例清单](examples/lineage-v1/native-adapter-cases.json)，各有一条native_fact。

| record_type | subject | source_ref / native_ref | source定位 |
|---|---|---|---|
| platform_package | 已发布package版本 | null / PACKAGE_MANIFEST | manifest.json整个对象 |
| platform_conversion | 成功转换结果package版本 | 结果包固定版本 / null | conversion/report.json整个对象 |
| platform_annotation | 正式annotation固定身份 | 标注提交的固定包版本 / null | 正式JSONL的对应行 |
| platform_qc | QC固定身份 | QC结果包固定版本 / null | qc/episodes/NNNNNN.json整个对象 |
| platform_review | review_id对应review | null / WORKFLOW_HISTORY | workflow/reviews/{review_id}.json整个对象 |
| platform_snapshot | 已冻结snapshot | null / SNAPSHOT_EXPORT | snapshot.json整个对象 |

PACKAGE_MANIFEST在native_source_ref中固定package_id/version/manifest_digest/sha256，供没有普通文件条目的
平台Manifest使用；不得强行查找一个并不存在的Manifest.entries条目。
该源副本与WORKFLOW_HISTORY源副本分别为已发布Manifest原对象/不可变review原正文的`JCS对象字节 + LF`，
sha256覆盖该副本字节；沿现有引擎读取对象后保存副本，不把可变HTTP响应封套加入摘要。
manifest_digest沿平台既有口径，不等于上述副本sha256。SNAPSHOT_EXPORT沿已冻结的原文件字节；其余普通文件保持原字节。
每条source_ref与native_ref恰有一个非null；subject不等于source包时仍按本表取值。
样例清单同时列出合成的可信平台上下文source-context.json，明确入库episode映射、成功转换及正式提交来源；
仅有Manifest不能凭文件名或标签推造episode，真实平台读取不到对应映射时须省略关系并保留gap。
样例均为合成投影，不能当成真实训练快照、QC准确性或审核授权的通过证据。

### 17.6 水位错误、下载头与节点/关系状态

请求水位超过已提交水位返回400 `lineage_watermark_out_of_range`，details只含本项目requested_registration_seq及
current_registration_seq；负数/非整数仍为invalid_request，合法水位尚未被索引覆盖仍为503 lineage_index_not_ready。

导出固定`Content-Type: application/json; charset=utf-8`或`text/csv; charset=utf-8`，均无BOM；
`Content-Disposition: attachment; filename="lineage-{query_id}-{as_of_registration_seq}.{json|csv}"`。
文件名只含服务端32hex ID、十进制水位及固定扩展名，不拼外部业务ID；`Cache-Control: private, no-store`，
`X-Content-Type-Options: nosniff`。重新导出仍是同一report及当前overlay，不能以响应字节摘要替代report_sha256。

edge无独立state字段：edges仅含该水位有效且关联一致的支持边。pending/conflict的关系放gaps及证据历史，
Web可画带文字的断线，但不把它们纳入edges、路径、计数或继续传播。某条关系有争议不会自动污染两端实体。
端点缺合法定义或自身冲突时，相应关系也放gaps，不通过非KNOWN端点继续传播；邻居节点不因此自动变成CONFLICT。
node.state只描述该节点的主体定义：不可变身份断言自身未解决冲突时CONFLICT；否则缺合法主体定义为
PENDING_REFERENCE；已有合法定义为KNOWN，优先级CONFLICT > PENDING_REFERENCE > KNOWN。
定义已知但某条外部关系待补/冲突时节点仍KNOWN；源文件删除也不改变KNOWN，资料可读性由overlay说明。
