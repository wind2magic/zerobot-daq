# 采集任务管理设计：成功示范的分工、交付与验收

**方案性质：架构设计与流程规范，含已实现的平台人工采集闭环。**

采集任务、执行单、交接和批次回流的跨阶段状态及验收以[数据闭环联合验收规范](data-loop-joint-acceptance.md)为准；本文负责任务内部字段和人工 SOP。

**设计日期：2026-10-15。**

**文档版本：v1.1。**

关联文档：[主动学习设计](active-learning-design.md)、
[训练流水线设计](training-pipeline-design.md)、
[数据血缘追溯设计](data-lineage-design.md)、
[线上 Episode 回流设计](online-episode-feedback-design.md)、
[物理隔离闭环方案](isolated-data-loop-design.md)、
[标注数据契约](annotation-data-contract.md)、
[HTTP API](api.md)、[存储引擎设计](store-design.md)。

## 1. 目标、已确认选择与职责

主动学习决定“补什么、为什么补、补多少”；采集任务管理承接“谁来采、用哪台机器人、按什么要求采、交付后多少条合格”。
首版只管理**新增成功纯遥操作示范**，用于主动学习复采或人工提出的新任务、新场景及日常补采需求。

**创建任务 → 人工分配执行单 → 离线交接 → 外部采集 → 返回数据与执行记录
→ 平台转换、标注、QC 和审核 → 核算合格数 → 人工补采或结项。**

| 已确认选择 | 首版要求 |
| --- | --- |
| 管理范围 | 平台任务管理及采集端交付契约；不设计采集端操作界面或控制机器人 |
| 需求来源 | 已确认主动学习计划，或负责人直接提出的人工需求 |
| 人员与设备 | 人工指定操作员、机器人和计划时间，人工协调冲突；无自动排班或设备预约锁 |
| 交接方式 | 固定版本文件经 USB 等离线介质交接，状态允许延迟 |
| 现场检测 | 采集端独立检测传感器、关节等状态并决定能否采集；检测结果不进入平台任务管理 |
| 平台验收 | 使用平台既有转换、标注、QC 和审核链路；采集端允许录制不代表平台验收通过 |
| 完成依据 | 新增合格示范数达到目标后人工结项，不以尝试、保存或上传数量代替 |

不新增现场预检、保存后快检、传感器健康上报或持续监测接口。
已有任务结果、真实控制来源和接管等业务事件仍按既有契约提供；这些是示范准入证据，不是现场健康检查报告。
验证、诊断专用采集任务不在首版；实际采集产生的失败和接管记录保留实际事实，但不能冲抵成功示范目标。
不增加主动模型评分、自动训练/部署、远程采集启停或自动补采。

| 责任方 | 负责内容 |
| --- | --- |
| 任务负责人 | 确认需求、真实指令、目标、分工、版本变更、补采和结项，协调人员设备 |
| 平台 | 保存任务/执行单及审计、离线交接登记、数据归属、平台验收证据、计数和缺口 |
| 采集端项目 | 按固定执行单采集，独立处理现场检测，提供稳定身份、结果与控制来源等已有记录 |
| 操作员及交接人 | 确认接收版本和实际使用设备，记录真实任务结果及交付、未交付事项 |
| 转换、标注、QC 与审核方 | 沿用各自公开接口及已有审核职责，产出对应固定版本的证据 |

平台已提供人工采集任务、执行单、首版离线交接与批量回流、验收计数和人工结项 API/Web，复用已有包/版本/Blob、
转换、标注/QC/审核及项目权限。当前能力和主动学习计划联动等后续范围见 §7。
训练结果与部署验证由隔离平台产出，平台只接收/登记并对已注册类型做血缘导入；不运行训练、部署或验证。

```mermaid
flowchart TD
    A[已确认主动学习计划] --> C[人工创建并确认采集任务]
    B[人工采集需求] --> C
    C --> D[人工分配操作员、机器人和执行单]
    D --> E[离线交接固定版本并登记回执]
    E --> F[采集端独立检测及执行]
    F --> G[离线返回执行记录与正常保存的完整原始数据]
    G --> H[平台校验入库并关联实际 episode]
    H --> I[平台转换、标注、QC 和人工审核]
    I --> J{新增合格数达到目标}
    J -->|否| K[人工核对待处理库存并决定补采]
    K --> D
    J -->|是| L[人工处理剩余执行单并确认结项]
```

## 2. 身份、版本与归属

### 2.1 两层工作对象

**采集任务**管理目标和最终验收。一个任务固定一个任务 × 场景分组和一份指令规范；
多分组需求分别建任务，便于核对主动学习每组目标，不用其他场景数量抵扣缺口。
**执行单**管理分工，引用已经确认的任务版本。一个任务允许多张执行单，每张明确一名负责操作员和一台机器人；
更换人员、设备或采集要求时建立新执行单或新修订，并交接变更，不覆盖旧记录。
分配数量用于安排工作，最终是否合格仍由平台核定；操作员可报告额外尝试，但不能自行提高任务目标。

| 身份 | 用途与边界 |
| --- | --- |
| `collection_task_id` + `revision` | 平台采集任务及不可变要求版本，不与语义任务 `task_id` 混用 |
| `execution_order_id` + `revision` | 一次分工要求的固定版本，引用任务版本；不是采集批次或 episode |
| `plan_id` + `revision` + 分组定位 | 主动学习需求来源；引用已确认计划及其具体 task_id/scene_id，不只写计划名称 |
| `collection_batch_id` | 真实采集批次，机器侧生成；补采创建新批次，不能改名旧数据冒充新增 |
| `episode_id` / `attempt_index` | 稳定录制尝试及批次内不复用编号，未保存尝试也有身份 |
| `transfer_id` | 一次物理交付；同一执行单、episode 可分批交付或重传 |
| 包固定引用 | 平台生成 package_id/version/manifest_digest，逐文件保留 path/sha256 和定位 |
| `record_id` / `acceptance_id` / `closure_id` | 独立执行事实、平台验收和人工结项记录；不改写任务要求 |

任务确认后冻结正文。修改指令、任务/场景、目标或来源依据时创建新 revision，经人工重新确认；
状态和交接事件独立追加，不将后来接收的数据塞回原任务文件导致历史摘要变化。
执行单要求同样冻结，旧版和已发生工作保留。新任务版本不自动迁移或撤销旧执行单。

### 2.2 实际归属与血缘

每次尝试在开始前绑定实际执行的 `collection_task_ref`、`execution_order_ref`；
先在离线文件里引用稳定 ID、revision 和文件摘要，平台入库后补包版本引用。
机器侧沿用 [线上回流 §3](online-episode-feedback-design.md#3-机器侧信息与稳定标识) 和
[血缘 §4.2](data-lineage-design.md#42-采集端与控制桥) 的 episode、控制来源、结果等记录。
历史缺少任务绑定时保留缺口，不能按文件所在文件夹猜测归属；人工补录须保留依据、经办人、时间和原因。

一个唯一来源示范在本轮采集管理中只归一个明确的任务/执行单完成额度；派生片段、多次转换或重新交付不能增加完成数。
同一主动学习计划分组关联多项采集工作时，按同源身份汇总实际交付，不把每个任务的自填完成数直接相加。
发现重复分配或归属冲突时暂不计合格，由人工核对；合法归属修正追加新记录，保留原始采集声明及历史结算依据。
执行单分配、采集实际交付、验收合格、快照包含和实际训练消费分别建立关系，不相互推导。

## 3. 生命周期与离线变更

### 3.1 任务状态

| 状态 | 进入条件和允许操作 | 责任方 |
| --- | --- | --- |
| `draft` | 编辑需求、来源和目标；未确认不交接执行 | 负责人 |
| `confirmed` | 已核对并冻结任务版本，可人工建立执行单 | 负责人 |
| `in_progress` | 已发生分配/交接，分别展示最后报告的执行事实与平台验收进度 | 平台登记、负责人核对 |
| `pending_acceptance` | 负责人登记本轮现场工作已结束，继续处理交付、转换和审核；不足可返回 in_progress 安排补采 | 负责人 |
| `completed` | 当前合格数达标、依据完整，负责人记录剩余执行单处理并确认结项 | 负责人 |
| `cancelled` | 人工取消并说明原因及已做工作；不自动表示离线执行方已停止 | 负责人 |

修订不是把 confirmed 正文改回 draft；新 revision 独立草拟和确认，旧版保留 superseded 事件。
取消或缩减目标不得抹去实际交付。未达标结束应记 cancelled 及实际数量，不记 completed。

### 3.2 执行单的三个独立状态

| 维度 | 状态或事实 | 语义 |
| --- | --- | --- |
| 要求及交接 | draft、issued、received；另记变更/取消请求与回执 | issued 仅表示已交接，received 必须有执行方确认，不能等同已开采 |
| 现场执行 | unknown、not_started、in_progress、reported_done、stopped | 来自最近一次执行记录，附 occurred_at 和平台 received_at；不声称实时状态 |
| 平台验收 | 未交付、部分交付、待处理、部分合格、达到分配额度 | 由实际 episode 与固定证据聚合，与现场 reported_done 独立 |

负责人可撤销尚未交接的草稿；已交接执行单的取消/替换先记请求，再登记执行方确认。
平台不能在等待回执时声称“机器人已停采”。超额、暂停、补采和设备冲突由负责人处理，平台不发控制指令。

### 3.3 变更、迟到数据与结项

修改或取消经离线交接生效，记录发出版本、接收人、时间和回执；重传不改变原确认时间。
旧版在途数据照实接收和保留原归属，是否计入当前目标须核对其真实指令、分组、适用版本与人工处置依据，不能静默归入新版。
换人或换机器人不使旧执行单凭空结束；必须记录旧单剩余额度及取消确认、已交付工作和新单安排。
分配前显示已分配、尚在执行、待处理、已合格和目标缺口，避免只按当前合格缺口重复分配。
不自动放大目标、追加执行单、调剂其他任务额度或持续无限补采。

结项保存 `closure_id`、任务版本、验收查询水位、合格名单与证据摘要、当时计数、剩余执行单处置、确认人/时间。
离线取消尚未确认的事项必须在结项中明确列出，不伪造已确认停止；后续到达的数据另记差异并人工处理。
结项后源文件不可读、QC 过期或审核结论变化时，追加差异和当前有效数，不覆盖当时结项依据，也不继续宣称当前合格数不变。
负责人可明确重新开启并安排补采，或记录其他处置；不自动重训、回滚或删除已收数据。

### 3.4 完成生命周期、pending 回流与观察导出（cv23）

完成生命周期使用独立 `cv=23` 命令（`collection_task_completion_v1`），能力位
`task_lifecycle_enabled`、`pending_returns_enabled`、`observation_export_enabled` 分别控制
Web 入口；任一为 `false` 或缺键时不显示，不能由请求成功推断支持。具体路由见
[采集任务 API](api.md#完成生命周期与观察导出cv23)。

- **待验收、恢复与取消**：`pending_acceptance` 只从 `in_progress` 进入，登记后暂停新分配、
  新签发、修订/激活/丢弃和替换执行单；既有执行单处置、登记/交付及取消请求/确认继续。
  `resume` 返回进行中。`cancel` 只在未达标时可用，保存当时计数和观察时点，是终态；
  完成不应使用取消，取消也不声称设备已停止。
- **pending 回流**：仅在已签发出站记录被证明不存在（读取错误不降级为缺失）且清单固定
  任务/执行单引用能绑定当前任务/执行单时，`POST .../returns` 暂存 `pending_reference`。
  请求保留完整五字段 artifact pin，`transfer_id` 按项目唯一归属；暂存不增加尝试、交付、
  合格或额度。签发出站到达后，只有同一五字段 artifact 加新的 `Idempotency-Key` 才重新
  求值并写最终回执；旧键只重放 pending 回执。首次 pending 回执不被改写，最终回执保留其
  `pending_reference` 历史并按首张重放；不同已发布包即使清单字节相同也冲突，重放不重复
  计合格数。
- **历史签发**：已存在的签发出站仍是回流依据，迟到数据按签发时的固定任务/执行单引用
  接收并保留原归属；pending 分支不替换、补发或改写已签发交接，旧 cv17/18/22 也不能创建
  pending。
- **观察导出**：`GET .../observation/export?expected_state_version=N` 只读，要求任务状态
  版本精确一致，并在慢读取后核对任务、执行单报告投影和 Episode 固定 pin/守卫；任何变化
  返回版本或证据变化错误，不返回混合快照或部分名单。结果可交给
  `sp-admin collection export`，不推进任务状态、不改变计数。
- **迟到事实**：取消/结项后的条目只保留回执或审计，不改变历史结项依据、当前合格数、
  额度或设备状态；无签名报告保持未知，不按 0 处理。

cv23 软件证据与范围见[采集任务交接与联合验收](collection-task-acceptance-plan.md#cv23-p1-完成生命周期操作走查软件验收范围)：软件范围已核对，真实现场录制器身份、控制来源、USB 介质与真实混合 cv23 滚动升级仍未验收。

## 4. 平台验收与统计口径

### 4.1 合格判定

完整入库、转换成功和 QC/审核合格是不同事实。逐 episode 沿用
[训练准入](training-pipeline-design.md#2-训练准入)，不另建 `qc_score` 门槛：

| 条件 | 任务验收 |
| --- | --- |
| 任务生效后实际新采，分组/真实指令符合要求，原始与派生版本完整可读，来源可信 | 继续核对 QC/审核，不仅靠操作员自填成功 |
| 有效 QC PASS 且对应版本人工审核通过，或有效 REVIEW 已被对应版本明确 ACCEPT；其他准入条件齐全 | `qualified`，按唯一同源示范计数 |
| 缺指令/来源、结果未确认、控制证据不足、QC 过期、待审核或转换失败 | `pending`，列明阻塞阶段；不计合格 |
| QC REJECT 或人工 REJECT_DATA | `rejected`；旧 ACCEPT 不覆盖当前拒绝 |
| 实际失败、部分成功、自主或接管轨迹、错任务/场景、旧数据或同源重复 | `excluded` 并保存原因；不自动截取片段凑示范 |
| 文件缺失、损坏或摘要不符 | 交付校验未完成；登记问题，不能计完整交付或合格 |

当前录制器固定 `result="success"` 只表示保存，固定 `control_mode=1`、`gate=0` 不证明任务成功或纯遥操作。
记录真实操作员结果，控制来源须有覆盖整个 episode 的可信依据；有冲突先待核对。
真实指令及英文版本遵守训练侧既有规范，不能用示例文本补位。
**回放验证继续不作为首版训练硬门槛**；保留其状态，不伪造通过，也不声称满足采集侧既有回放契约全部要求。
已知回放发现的问题继续按 QC/审核处理。
验收合格不等于已被训练使用；新快照仍按批次/同源隔离及既有 train/val/test 规则选择。

### 4.2 计数与缺口

每次统计固定 `observed_at`、验收水位、任务版本和 episode 实际名单；展示覆盖范围和已知缺口。
外部声明的次数与平台从已接收记录算出的次数分列，不依赖自填汇总验收。

| 字段 | 口径 |
| --- | --- |
| `target_count` | 当前确认任务版本要求的新增合格示范数，正整数 |
| `assigned_quota` | 当前分配要求；同时保留旧版及取消确认状态，不与合格缺口简单相减 |
| `reported_attempt_count` / `reported_saved_count` | 执行方声明的实际尝试/保存总数；未提供均为 null；0/0 是合法声明，不替代平台登记数 |
| `coverage` | 报告自身覆盖范围：新声明只允许 complete/partial；unknown 只表示没有可信完整分母（缺失/历史投影），不能判为 0 |
| `registered_attempt_count` | 已接收、去重并绑定此任务的尝试身份数，包括 not_saved |
| `saved_count` / `not_saved_count` | 已登记尝试中正常保存/未保存数量，保存声明不表示文件已收到 |
| `delivered_count` | 原始完整文件校验并入库成功的唯一 episode 数；仅摘要或仅上传未核验不算 |
| `delivery_pending_count` | 已声明 saved、但完整原始数据尚未校验入库的数量；损坏项保留问题 |
| `qualified_count` / `pending_count` / `rejected_count` / `excluded_count` | delivered 名单在该验收水位的互斥分类；排除原因可多项，但 episode 只计一次 |
| `shortfall` / `surplus` | max(target_count-qualified_count, 0) / max(qualified_count-target_count, 0) |
| `target_met` | 当前证据和覆盖满足验收要求且 qualified_count >= target_count；不是任务 completed |

target_met 要求合格名单自身的证据、归属和去重可核对；其他尝试总数未知时仍展示覆盖缺口，不能填零。
`reported_*` 与平台侧 `observed_attempt_count` 分列；前者只是外部声明，不影响
qualification、交付/合格、分配额度、执行单或设备停止判断。
若缺失记录影响合格名单的同源或归属判断，相关条目继续 pending，不先算达标。
`delivered_count = qualified_count + pending_count + rejected_count + excluded_count`。
未保存尝试不进入 delivered 的分类分母，单列结果与已知事件；无法确认保存状态时单列未知，不强行补齐 saved+not_saved。
损坏和缺失的文件在交付问题中记录，不伪装平台 QC 已拒绝。
重复来源仅允许一个明确主条目计 qualified，其余 delivered 条目标 excluded，仍保留实际交付工作量。
若还不能可靠确定同源和归属，相关条目 pending，不能先计合格再忽略冲突。

例如目标 100，已交付 100，其中合格 75、待处理 15、拒绝 10：当前缺口 25，
但不能据此自动再派 25 条，负责人应考虑待处理 15 条及现场未交付数量再安排。
首版不新增平台成功率 KPI；已有任务结果统计如展示比例，必须给分子、确认结果分母和未确认数，不能把 QC 拒绝率当任务失败率。

## 5. 字段与离线交付契约

### 5.1 通用约定

沿用已有摘要、配套元数据和血缘证据引用，不复制一套原始、控制、QC 或审核格式。
新增的任务和执行单业务文件使用 `schema_version=1`；事件保留 record_id、生产程序及版本、occurred_at 和流内 event_seq。
时间使用带时区的 RFC 3339；平台另记 received_at/received_by/transfer_id，不用接收时间替代采集时间。
固定文件引用含相对 `path`、`size_bytes`、`sha256`；简写引用的字节数可从交付清单 files 取得。
摘要按文件实际字节，清单不摘要自身造成循环引用。
平台引用沿用 package_id/version/manifest_digest/path/sha256/locator，不使用 latest。
示例中的摘要是 64 位十六进制占位值，真实交付必须计算文件实际摘要；示例不是当前 HTTP 请求或现成采集器输出。

### 5.2 平台生成的要求

| 字段 | 类型/必填条件 | 生产与记录时机、缺失处理 |
| --- | --- | --- |
| `collection_task_id` / `revision` | string/integer，必填 | 平台创建/修订，不与语义 task_id 混用 |
| `source.kind` | manual/active_learning，必填 | 负责人建任务；人工需求保留需求说明及确认人 |
| `source.plan_ref` / `source.group_ref` | object，主动学习来源必填 | 固定已确认 plan_id/revision/sha256 及 task_id/scene_id；缺失不能宣称承接该组额度 |
| `task_id` / `scene_id` / `context_mapping_ref` | string/string/fixed ref，必填 | 项目内语义及字典版本；不从视频自动识别场景 |
| `task` / `scene` / `instruction_source` | string/string/object，必填 | 真实指令原文、场景说明及来源；英文版本按训练规范另固定引用 |
| `target_count` / `priority_order` / `owner_id` | integer/integer/string，必填 | 人工确定合格目标、优先序和负责人；不自动从指标推算数量 |
| `effective_at` / `confirmed_by` / `confirmed_at` | timestamp/string/timestamp，确认后必填 | 冻结时记录，新采依据须结合真实采集及接收执行单记录，不靠改文件时间 |
| `supersedes_ref` / `change_reason` | object/null、string/null，修订必填 | 指向旧版并说明原因，首次为 null |
| `execution_order_id` / `revision` / `collection_task_ref` | string/integer/fixed ref，执行单必填 | 平台分配时固定身份及任务版本 |
| `allocated_count` / `operator_id` / `robot_id` | integer/string/string，执行单必填 | 人工设置；allocated_count 为正整数，不代表只允许相同次数的尝试 |
| `planned_start_at` / `planned_end_at` | timestamp/null | 人工计划安排；未知显式 null，不代表设备预约已锁定 |
| `delivery_requirements` | object，必填 | 完整正常保存原始数据、配套元数据、控制和结果依据；不含现场健康检测上报 |

### 5.3 采集端和交接人提供的事实

| 字段 | 类型/必填条件 | 记录时机及缺失处理 |
| --- | --- | --- |
| `collection_task_ref` / `execution_order_ref` | object，任务采集每次尝试必填 | 开始前绑定实际要求版本；缺失保留数据并待核对归属，不按目录猜测 |
| `event_type` / `record_id` / `event_seq` | string/string/integer，执行事件必填 | received、started、reported_done、cancel_received 等真实事件发生时；重传保持身份 |
| `operator_id` / `robot_id` | string/string，必填 | 记录实际人员设备，不把计划值当实际值；偏离要求时登记差异 |
| `episode_id` / `collection_batch_id` / `attempt_index` / 起止时间 | 已有字段，尝试必填 | 沿用机器侧身份，未保存也登记；时间未知显式注明 |
| `recording_status` / `raw_files` | 已有字段，正常保存交付时提供完整清单摘要 | not_saved 不提供虚构轨迹；仅保留摘要及异常日志，不增加临时文件恢复 |
| `task` / `scene` / `instruction_source` | 已有字段，示范采集必填 | 提供实际执行内容和来源，任务要求不能替代现场实际执行确认 |
| `collection_mode` / `control_evidence_ref` | 已有字段，成功示范准入必需 | 提供可信控制来源；固定 control_mode 不作证据 |
| `outcome` / `outcome_source` / `marked_by` / `marked_at` | 已有字段 | 操作员确认任务结果；未确认单列，不自动判成功或失败 |
| `recorder_version` / `profile_version` / `calibration_version` | 已有版本及证据引用 | 复用实际采集信息，未知版本形成缺口，不生成默认版本 |
| `transfer_id` / 文件清单 / `undelivered_items` | 交付身份、固定文件引用数组/问题数组 | 打包与交接时记录；同内容重传不改变 episode 和执行事件身份 |

执行回执中的 `reported_done` 可携带执行方声明：`reported_attempt_count`（0–1000000）、
`reported_saved_count`（0..attempt）、`coverage`（新提交仅 `complete`/`partial`）、可选
`attempt_ids`（唯一、≤512 项，只是声明的尝试身份，缺失不补造）和可选
`supersedes_report_id`。这些字段只允许出现在 `reported_done`；任一汇总字段出现时三个
计数/覆盖字段必须齐全。声明按提交值 append-only 保留，平台另记 `observed_attempt_count`
等观测投影，不覆盖声明，也不据此改变 qualification、交付/合格、分配额度、执行单或设备
状态。`coverage=complete` 表示执行方声称已枚举全部尝试（0/0 合法），`partial` 表示只覆盖
部分；`unknown` 只用于没有可信完整分母的缺失/历史投影，不是可提交值，也不能被强制当作 0。
同一 `producer.component`+`record_id` 只在项目/任务/转移/`execution_order_ref` 与首次
落盘绑定整体相同且内容一致时幂等重放；换任务、换转移或换执行单固定引用按冲突处理，
不写事件、不改变第二个执行单的报告投影。绑定相同但内容不同冲突；替换当前报告必须显式
`supersedes_report_id` 精确等于当前 `report_record_id`，且 `event_seq` 严格增大、
`occurred_at` 不早于当前；被替换报告保留在 append-only 事件历史，只切换 current 投影。

纯遥操作未使用模型时 deployment_ref 显式 not_applicable；
若实际发生自主或接管，沿用实际会话及事件记录，并从首版成功示范目标排除。
不要求逐帧重复任务正文，也不要求提供现场传感器、关节检测结果或现场快检结论。

### 5.4 平台验收与结项记录

| 字段 | 类型/必填条件 | 生产时机和要求 |
| --- | --- | --- |
| `acceptance_id` / `revision` / `observed_at` / `registration_watermark` | string/integer/timestamp/string，必填 | 平台核算时固定；重算产生新记录，保留旧依据 |
| `episode_refs[]` | array，必填 | episode_id、source_group_id、任务/执行单引用及固定原始/派生/标注证据 |
| `qualification` / `reason_codes` / `evidence_refs` | enum/array/array，必填 | 平台派生状态；证据覆盖 QC、审核及控制/任务结果；缺证不能自填 qualified |
| `delivery_issues` / `assignment_differences` | arrays，必填 | 逐项记录损坏/缺失/冲突、错版本/人员/机器人，已解决也保留历史 |
| `counts` / `count_scope_ref` | object/fixed ref，必填 | 本文口径、实际去重名单、覆盖范围；外部声明和平台核算分列 |
| `closure_id` / `acceptance_ref` / `remaining_order_dispositions` | string/fixed ref/array，结项必填 | 保留当时合格名单及剩余执行单处理，未确认取消显式标记 |
| `confirmed_by` / `confirmed_at` / `reason` | string/timestamp/string，人工确认必填 | 来自平台认证用户和实际操作，不能由导入文件伪造平台审核人员 |

## 6. 目录与 JSON/JSONL 示例

### 6.1 离线文件组织

```text
collection-handover/<transfer_id>/
├── manifest.json                       # 交付身份、方向、文件清单，不含自身摘要
├── checksums.sha256                     # 校验 manifest 及 files，不包含自身
├── tasks/task-r1.json                   # 平台冻结的任务要求
├── orders/order-a-r1.json               # 固定执行单；一个交付允许多张单
├── source/                             # 指令/字典/主动学习计划等固定证据
├── records/execution-events.jsonl       # 执行方回执及工作记录
├── episode_summaries.jsonl              # 已有格式，所有已知尝试
├── metadata/                           # 已有 episode 元数据及任务绑定引用
├── control/                            # 已有真实控制来源记录
├── raw/                                # 仅返回方向，正常保存的完整 HDF5
├── logs/                               # 已有未保存尝试的异常日志，不是健康检查报告
└── README.txt                          # 交接人、未交付项和差异说明

platform-evidence/                      # 平台后续生成，不要求采集端预先提供
├── receipt.json                        # 接收时间、transfer、包版本映射及逐项结果
├── acceptance-r1.json                   # 固定验收依据与计数
└── closure.json                        # 仅人工结项后生成
```

交付方向为 outbound/return。外发不含尚未发生的采集记录；返回不必重复携带平台已保存的要求正文，
但必须引用准确 ID/revision/sha256，引用材料缺失先标待补齐。
原始文件按现有包协议发布，清单 path 均为本交付相对路径；上述目录是文件契约，不是 API 层本地存储布局。
清单复用[线上回流清单约定](online-episode-feedback-design.md#42-清单与摘要)：schema_version、transfer_id、created_at、episodes、files，
扩展 direction=outbound/return 及固定任务/执行单引用。外发的 episodes 为空，返回时枚举实际尝试及 full/logs_only 等交付方式；
成功示范的正常保存原始数据使用 full，未保存记录不伪造 raw_path。
files 列出所有实际携带业务文件的 path/size_bytes/sha256，不列 manifest.json 或 checksums.sha256；
checksums.sha256 覆盖 manifest.json 及 files 中全部文件，不含自身，不允许夹带未登记的原始数据。
证据保留由人工管理；任务、执行单、交接和验收证据不套用机器侧原始数据 90 天期限，也不触发自动删除。

### 6.2 任务与执行单

下面任务承接主动学习示例的 pick_cup × table_01 分组，目标为 3。
plan_ref 的摘要在真实交付时须指向已确认计划；其余来源文件在实际完整包中提供。

```json
{
  "schema_version": 1,
  "collection_task_id": "collect-demo-20261015-001",
  "revision": 1,
  "source": {
    "kind": "active_learning",
    "plan_ref": {"plan_id": "al-plan-dr02-20261015-001", "revision": 1, "sha256": "1111111111111111111111111111111111111111111111111111111111111111"},
    "group_ref": {"task_id": "pick_cup", "scene_id": "table_01"}
  },
  "task_id": "pick_cup",
  "scene_id": "table_01",
  "context_mapping_ref": {"path": "source/context.json", "size_bytes": 256, "sha256": "2222222222222222222222222222222222222222222222222222222222222222"},
  "task": "将杯子放到指定托盘",
  "scene": "table_01",
  "instruction_source": {"source": "operator_task_record", "path": "source/instructions.json", "size_bytes": 512, "sha256": "3333333333333333333333333333333333333333333333333333333333333333"},
  "target_count": 3,
  "priority_order": 1,
  "owner_id": "collection_owner_001",
  "effective_at": "2026-10-15T08:00:00Z",
  "confirmed_by": "collection_owner_001",
  "confirmed_at": "2026-10-15T08:00:00Z",
  "supersedes_ref": null,
  "change_reason": null
}
```

人工来源改用 `source.kind="manual"`，提供需求说明、提出人及确认记录，plan_ref/group_ref 不适用，不伪造模型验证依据。

```json
{
  "schema_version": 1,
  "execution_order_id": "collect-order-20261015-a",
  "revision": 1,
  "collection_task_ref": {"collection_task_id": "collect-demo-20261015-001", "revision": 1, "sha256": "4444444444444444444444444444444444444444444444444444444444444444"},
  "allocated_count": 3,
  "operator_id": "operator_001",
  "robot_id": "robot_007",
  "planned_start_at": "2026-10-16T05:00:00Z",
  "planned_end_at": null,
  "delivery_requirements": {
    "purpose": "successful_teleop_demonstration",
    "raw_delivery": "complete_normally_saved_hdf5",
    "episode_metadata": true,
    "operator_outcome_evidence": true,
    "control_source_evidence": true
  },
  "issued_by": "collection_owner_001",
  "issued_at": "2026-10-15T08:10:00Z",
  "supersedes_ref": null,
  "change_reason": null
}
```

### 6.3 执行回执与 episode 绑定

执行事件示例只表达收到执行单及本轮报告结束，不据此判断机器人当前状态或任务验收完成。
这里报告四次尝试，三次保存；第四次未保存，只提供已有摘要和异常日志。

```jsonl
{"schema_version":1,"record_id":"collect-order-20261015-a/received/1","producer":{"component":"robot_007/collection","version":"collector-contract-example-001"},"event_type":"received","event_seq":1,"occurred_at":"2026-10-16T05:00:00Z","execution_order_ref":{"execution_order_id":"collect-order-20261015-a","revision":1,"sha256":"5555555555555555555555555555555555555555555555555555555555555555"},"operator_id":"operator_001","robot_id":"robot_007"}
{"schema_version":1,"record_id":"collect-order-20261015-a/reported-done/2","producer":{"component":"robot_007/collection","version":"collector-contract-example-001"},"event_type":"reported_done","event_seq":2,"occurred_at":"2026-10-16T06:00:00Z","execution_order_ref":{"execution_order_id":"collect-order-20261015-a","revision":1,"sha256":"5555555555555555555555555555555555555555555555555555555555555555"},"operator_id":"operator_001","robot_id":"robot_007","reported_attempt_count":4,"reported_saved_count":3,"coverage":"complete","attempt_ids":["robot_007/batch-recollect-20261016-001/attempt-000001","robot_007/batch-recollect-20261016-001/attempt-000002","robot_007/batch-recollect-20261016-001/attempt-000003","robot_007/batch-recollect-20261016-001/attempt-000004"]}
```

该示例的 `coverage:"complete"` 与 4 个已枚举 `attempt_ids` 一致；只枚举部分尝试时应改为
`partial`，`unknown` 不是执行方提交值。

下例为已有 metadata 文件中的任务绑定扩展片段，完整文件仍须包含既有指令、版本、控制和结果字段。
绑定实际发生在尝试开始前；SHA-256 指向封口后的要求文件，不重复保存任务全文。

```json
{
  "schema_version": 1,
  "episode_id": "robot_007/batch-recollect-20261016-001/attempt-000001",
  "robot_id": "robot_007",
  "collection_batch_id": "batch-recollect-20261016-001",
  "attempt_index": 1,
  "collection_task_ref": {"collection_task_id": "collect-demo-20261015-001", "revision": 1, "sha256": "4444444444444444444444444444444444444444444444444444444444444444"},
  "execution_order_ref": {"execution_order_id": "collect-order-20261015-a", "revision": 1, "sha256": "5555555555555555555555555555555555555555555555555555555555555555"},
  "recording_status": "saved",
  "outcome": "success",
  "outcome_source": "operator",
  "marked_by": "operator_001",
  "marked_at": "2026-10-16T05:10:00Z",
  "collection_mode": "teleop_only",
  "control_evidence_ref": {"path": "control/a01.jsonl", "size_bytes": 1024, "sha256": "6666666666666666666666666666666666666666666666666666666666666666"},
  "deployment_ref": {"identity_status": "not_applicable"}
}
```

### 6.4 平台验收与数量示例

此处是平台在证据到齐后的固定验收摘要，不是采集端自填结论。
四条尝试与[主动学习复采示例](active-learning-design.md#55-实际复采反馈片段)一致，第四条未保存不增加交付和合格数量；
实际交付目录仍须包含全部逐项文件。
source/*.json 在真实平台证据包中展开对应包版本、标注/QC/审核或任务结果证据。

```json
{
  "schema_version": 1,
  "acceptance_id": "collect-accept-20261017-001",
  "revision": 1,
  "collection_task_ref": {"collection_task_id": "collect-demo-20261015-001", "revision": 1, "sha256": "4444444444444444444444444444444444444444444444444444444444444444"},
  "observed_at": "2026-10-17T06:00:00Z",
  "registration_watermark": "example-watermark-001",
  "count_scope_ref": {"path": "source/accepted-items.json", "size_bytes": 4096, "sha256": "7777777777777777777777777777777777777777777777777777777777777777"},
  "episode_refs": [
    {"episode_id":"robot_007/batch-recollect-20261016-001/attempt-000001","source_group_id":"source-recollect-a01","delivered":true,"qualification":"qualified","reason_codes":[],"evidence_refs":[{"path":"source/a01.json","sha256":"8888888888888888888888888888888888888888888888888888888888888888"}]},
    {"episode_id":"robot_007/batch-recollect-20261016-001/attempt-000002","source_group_id":"source-recollect-a02","delivered":true,"qualification":"rejected","reason_codes":["review_reject_data"],"evidence_refs":[{"path":"source/a02.json","sha256":"9999999999999999999999999999999999999999999999999999999999999999"}]},
    {"episode_id":"robot_007/batch-recollect-20261016-001/attempt-000003","source_group_id":"source-recollect-a03","delivered":true,"qualification":"excluded","reason_codes":["task_failure"],"evidence_refs":[{"path":"source/a03.json","sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]},
    {"episode_id":"robot_007/batch-recollect-20261016-001/attempt-000004","source_group_id":"source-recollect-a04","delivered":false,"qualification":"excluded","reason_codes":["not_saved"],"evidence_refs":[{"path":"source/a04.json","sha256":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}
  ],
  "counts": {"target_count":3,"assigned_quota":3,"reported_attempt_count":4,"reported_saved_count":3,"registered_attempt_count":4,"saved_count":3,"not_saved_count":1,"delivered_count":3,"delivery_pending_count":0,"qualified_count":1,"pending_count":0,"rejected_count":1,"excluded_count":1,"shortfall":2,"surplus":0},
  "coverage": "complete",
  "target_met": false,
  "delivery_issues": [],
  "assignment_differences": [],
  "closure_ref": null
}
```

即使执行方 reported_done，仍只有 1 条合格、缺 2 条，任务不能 completed。
负责人查看全部待处理和未交付记录后决定补采；新执行单及新采集批次关联原任务，不改写本次验收记录。
若只有部分执行记录，reported_attempt_count/coverage 如实标未知或 partial，不能把已登记 4 次解释为现场总共只有 4 次。
执行方的 `reported_done` 汇总经独立 `cv=22` 命令（`collection_task_order_report_v1`）随回流清单提交；
报告事件只追加生产者声明，原始计数、`coverage`、`attempt_ids`、`producer`、`record_id` 和前驱按
提交值保留，回执标记 `report_only`，不替代已登记尝试、交付/合格、分配额度或设备状态。
新报告只接受 `coverage=complete/partial`（0/0 合法）；`unknown` 只表示没有可信完整分母
（缺失/历史投影），不能按 0 处理，也不是可提交值；无签名报告时的读取投影同样为 `unknown`。
同一执行单只有一个当前报告，新记录必须显式 `supersedes_report_id` 且事件序号严格增大、
时间不得倒退；被替换报告保留在 append-only 事件历史，不删除或改写。

完成生命周期、pending 回流提升和观察导出另用独立 `cv=23` 命令
（`collection_task_completion_v1`）；路由、能力位和 pending 的五字段 artifact/项目级
`transfer_id` 归属见 §3.4 与[采集任务 API](api.md#完成生命周期与观察导出cv23)。cv22 的
执行方报告语义保持不变。

## 7. Web、公开 API 与实现边界

### 7.1 已实现：独立人工采集闭环

通过[采集任务 API](api.md#采集任务与执行单)或 Web「采集任务」，负责人创建一个人工需求草稿，确认不可变要求后，
人工分配一个或多个固定执行单。执行单指定一个操作员、一台机器人、分配额度和可选计划时间。
状态从 `draft` 到 `confirmed`，分配后为 `in_progress`；截止目标达成后，也只有人工结项才进入 `completed`。
平台不调度硬件。`reported_done` 记录人工收到的结束报告，`cancel_unconfirmed` 记录未确认的取消，绝不当成停止证明。

任务确认与执行单创建分别返回 `ref`，携带各自 ID、固定 `revision=1` 和要求摘要。离线采集方在实际记录中绑定这两个
引用。首版支持单执行单签发、CLI 核验和打包、联网发布、批量回流及首张回执重读，也保留手工登记固定 Episode JSON
供后续补证。签收和取消回执仅记录执行方报告，不推进机器或执行单状态。采集端适配器与真机批次仍需现场联合验收。
cv23 已接通 `pending_acceptance`/`resume`/`cancel`、待补引用 pending 回流和只读观察导出；API/Web 入口分别受
`task_lifecycle_enabled`、`pending_returns_enabled`、`observation_export_enabled` 控制，观察导出文件可交给既有
`sp-admin collection export`。cv23 软件证据见[采集任务交接与联合验收](collection-task-acceptance-plan.md#cv23-p1-完成生命周期操作走查软件验收范围)；真实现场录制器身份、控制/USB 与真实混合 cv23 滚动升级仍未验收。
具体步骤见[交接与联合验收](collection-task-acceptance-plan.md#首版交接步骤)。

**当前登记文件 `schema_version=1`：**

| 情形 | 固定文件与最小字段 |
| --- | --- |
| `recording_status=not_saved` | 文件本身携带 `episode_id`、`collection_batch_id`、`task_id`、`scene_id`、`started_at`、实际 `operator_id`、`robot_id`、`instruction`、`collection_task_ref`、`execution_order_ref`。不提供虚构的原始轨迹，不计交付。 |
| `recording_status=saved` | 描述文件携带 `episode_id`、`collection_batch_id`、`task_id`、`scene_id`、`collection_task_ref`、`execution_order_ref`、`source_group_id`、`original`、`provenance_ref`，以及可选的 `derived`。`original` 为固定原始 HDF5 文件，`source_group_id` 必须与核验的原始 SHA-256 一致。`provenance_ref` 指向固定采集来源文件。 |
| 保存尝试的来源文件 | 携带上述未保存尝试的相同身份、真实要求与归属字段，但 `recording_status=saved`；另含 `source_group_id`、`outcome`、`outcome_source`、`marked_by`、`marked_at`，以及真实控制来源 `control: {mode,coverage,autonomous_intervals,takeover_count,evidence_ref}`。采集记录与描述文件的身份必须一致。 |
| 转换及审核完成后 | 沿用[主动学习库存单 Episode 的固定证据格式](active-learning-evidence-artifacts.md)，`derived` 绑定固定包版本、`episode_index` 和数据文件。可使用更新后的描述文件重新登记同一尝试；不改变其原归属、事实和规范同源身份。 |

时间须带时区；平台比较实际开始时间和任务确认、分配时间。错误绑定不串单，项目内重复 Episode/同源原始数据不重复获得额度。
服务端核验实际原始文件、固定派生数据条目 `derived.data_entry_ref` 的字节摘要、转换来源和绑定版本的 QC/审核，
沿用训练准入；外部自填合格、保存成功或审核通过均不计分。
交付先于合格：服务端分块读取并核对清单中 `role=raw` 的 `.hdf5` / `.h5` 文件实际字节摘要；
即使尚未转换，核验后的原始文件也可计为已交付、待处理。未保存和交付待核验与已交付的分类分开。
要验证正向结项路径，应先在部署中启用既有质量工作流，再完成对应转换、标注提交、QC、人工审核和训练证据确认；采集任务不会替代这些操作。

已登记任务和统计通过 `StorageEngine`、Raft 复制，使用已认证项目。详情展示最近核验结果；点「重新核验」后可查看最新差异。
人工结项会再次核验，检查当前任务状态版本，保存当时合格名单、固定证据和执行单处置。完结后的证据变化不覆盖历史，负责人可人工重开。

### 7.2 目标范围和后续扩展

下表描述完整方案。未在 §7.1 和 API 契约列明的能力不视为已支持。现有通用上传/包 API 和血缘导入
（仅注册类型）仍可用于保存任务相关原文件及已注册的训练/部署结果。

完整离线链路、不可变修订、计划反馈和现场验收的开发与验收边界见
[采集任务交接与联合验收](collection-task-acceptance-plan.md)。

| 能力 | 最小输入 | 输出和行为 |
| --- | --- | --- |
| 创建、修订及确认任务 | 来源、任务/场景、真实指令、目标、负责人；修订提供预期版本及原因 | 任务固定版本、摘要和确认事件；引用主动学习计划不自动创建执行单 |
| 人工分配、修订及取消执行单 | 固定任务版本、人员/机器人、额度、计划时间、预期版本 | 固定执行单及变更请求；取消回执和现场执行状态独立 |
| 导出交接文件 | 固定任务/执行单版本、交付清单、transfer_id | 可校验的离线证据包和交接登记，不包含账号令牌 |
| 登记离线回执与结果 | 已保存的固定包版本、清单摘要、transfer_id、记录定位 | accepted/already_received/pending_reference/invalid/conflict 逐项结果，不能由导入自报审核通过 |
| 数据归属与差异处理 | episode 固定身份/证据、实际执行单、原归属、修正理由 | 追加关联或人工修正记录；不改写原始元数据 |
| 验收查询与统计 | 任务/执行单版本、证据水位、limit/cursor | 实际名单、阶段、数量、缺口、覆盖与未知项；不能用截断列表算完整总数 |
| 人工结项或重新开启 | 固定验收记录、预期任务状态版本、剩余单处置、理由 | 不可变结项/重开记录；达标提示不自动结项 |
| 完成生命周期、pending 回流与观察导出（cv23） | 预期任务状态版本、原因、完整五字段 artifact、当前状态版本 | pending_acceptance/resume/cancel；缺失签发的 pending 暂存与同 artifact 新键最终提升；只读观察快照可交给既有 collection export |
| 导出记录 | 固定任务版本及查询水位 | JSON 证据明细、CSV 工作清单，附观察时间、范围和截断说明 |

HTTP 认证、错误格式、分页和写入幂等沿用 [API 契约](api.md)。
项目作用域取自认证上下文，导入文件不能越权指定项目；只读用户只能查询，修改要求现有项目写权限。
Cookie 非安全方法使用 CSRF；SDK/Worker 使用程序会话，不将凭据写入交付文件或日志。
负责人、操作员是业务分工，不自行新增一套认证角色；人工平台确认记录使用实际登录账号，不能直接信任文件自填平台审核身份。
任务要求的并发修改使用预期 revision/状态版本检查，不匹配返回冲突供人工核对；事件追加使用稳定身份幂等去重。

同身份同内容重传返回已接收；同身份异内容登记冲突，合法修订以新版本及 supersedes 引用处理。
允许回执、要求文件和数据乱序到达；仅已签发出站被证明不存在且 cv23 可用时进入 `pending_reference`，完整五字段 artifact pin 按项目唯一 `transfer_id` 暂存，不用当前最新版补齐；最终提升须同 artifact 新键重新求值。
文件摘要和关联校验与生产方声明分别显示，摘要一致不能证明实际操作员做了正确任务。

Web 提供任务看板、任务详情、执行单与交接记录、逐 episode 验收和差异列表。
突出“已交付/待处理/合格/缺口”和执行信息的观察时间；任务达标提示与人工结项分别呈现。
新能力可用性依据服务器 `enabled` 字段，不以请求成功推断支持；无字段/未启用时不展示可操作入口。

API 层仅协议翻译，领域写入、审计与统计索引通过 `StorageEngine` 承接，遵守 Raft 可见性和项目隔离；
不直接访问 RocksDB、拼接引擎本地路径、旁路写业务数据库或引入独立调度服务。
Worker/Web 只访问公开 API；转换、标注领取/租约及审核优先级沿用既有机制，任务优先级不抢占已有租约。
固定任务及验收证据通过既有包/版本/Blob 能力保存，聚合状态与血缘索引引用这些固定证据。
低容量写入按既有 507 行为处理，任务管理不自动删除业务数据腾空间。

### 7.3 只读采集追溯（collection-trace）

采集任务历史记录的只读追溯使用 `GET /v1/lineage/collection-trace?plan_id=...&revision=...`
（可选 `limit` 1..50、`cursor`），要求已认证项目与 `data.read`；路由位于 lineage
命名空间，但读取、校验和一致性由采集任务引擎承接，不写通用血缘注册表，不做回填或重放登记。
实现状态由维护方在 §9.2 统一记录，本节只定义契约。

- **根**：指定 `plan_id`/`revision` 的主动学习计划修订必须在事件中曾经确认；草稿或未确认
  修订返回 `revision_not_confirmed`。确认后取消的修订可读，`revision_status=cancelled`
  并带 `cancelled_after_confirm=true`；历史已确认、后来被取代的修订仍可读。
  引擎以计划修订正文的规范摘要固定 `sha256`，不接受客户端另传摘要。
- **图**：返回 `nodes`/`edges`，节点稳定 ID 为 `plan_revision:<plan_id>:<revision>:<sha>`、
  `collection_task_revision:<task_id>:<revision>:<sha>`、
  `execution_order:<order_id>:<revision>:<sha>`、`collection_closure:<closure_id>`。
  边类型为 `requested_by_plan`（任务修订指向计划修订）、`assigned_by_order`（执行单指向
  精确任务修订）、`closed_with_acceptance`（结项指向精确任务修订）、`supersedes` 与
  `closed_with_disposition`。这些是追溯页内边，不是通用 lineage 注册关系。
- **精确绑定**：只有正文 `source.plan_ref` 与根计划 ID/修订/摘要逐字一致的不可变任务修订
  才进入图；执行单只用自身 `collection_task_ref` 精确绑定任务修订；结项只用自身
  `task_ref` 精确绑定，并重新核对固定结项证据摘要和保存的剩余执行单处置。旧执行单没有
  `collection_task_ref` 时，只有能用 r1 固定引用重算并逐字匹配其固定 `ref.sha256` 才视为
  已证明绑定；不能证明的保留为 `unbound_legacy` 节点并计入 `gaps`，**不**用当前任务
  引用回填。任何跨项目、身份/摘要不一致、缺失证据或损坏链接失败关闭，不返回猜测图。
- **冻结与当前投影**：计划修订正文、任务修订要求、执行单要求和结项记录按冻结投影返回；
  计划/任务生命周期状态和执行单当前状态/处置明确标记为 live 投影。
- **一致性**：整页在一个 RocksDB Snapshot 上读取，期间不持全局锁、不阻塞通用写入；
  读完后重新捕获快照并比较恢复代次，整体恢复或关闭会返回 `snapshot_changed`。快照只覆盖
  单个 HTTP 页，**不**承诺跨请求一致；`cursor` 绑定项目、计划、修订、计划摘要和续扫键，
  跨计划/跨项目或损坏游标返回 400。`pagination.complete`/`has_more`/`truncated` 明确
  本页是否覆盖全部匹配任务；每页默认 25、最多 50 个任务，单页扫描任务数也有硬上限。
- **训练声明**：追溯只列采集任务版本、执行单与结项依据，`training_usage` 保持
  `unknown`/`verified=false`；不声称已用于训练、验收或部署。

## 8. 人工执行 SOP

1. **建立需求**：负责人选择已确认主动学习计划分组或填写人工需求，确认任务/场景、真实指令、合格目标和新采要求。
2. **确认任务**：核对现有库存和正在执行的工作，冻结要求与来源；确认计划不自动派发采集。
3. **分配执行单**：人工指定操作员、机器人、额度及计划时间，协调冲突，明确剩余工作；不要仅按当前合格缺口重复分配。
4. **离线交接**：导出固定要求与校验清单，登记 transfer/经办人/时间；执行方确认版本及实际设备，平台回执未到时显示待确认。
5. **执行与记录**：采集端自行检测并采集，尝试前绑定实际执行单，操作员标记结果。检测结果不进平台，未保存只提供既有摘要/异常日志。
6. **交付接收**：交接正常保存的完整原始数据和配套证据；平台逐项校验、去重、登记固定包版本、缺失和冲突，分离声明和校验结论。
7. **平台处理与验收**：经现有转换、标注、QC、人工审核，按实际匹配版本和同源名单生成验收记录，pending/rejected/excluded 均不算合格。
8. **核算和补采**：查看待处理、在途、未交付和合格数量，负责人决定等待、补证、新执行单补采或修订目标，新的补采使用新真实批次。
9. **结项与反馈**：达到目标后人工处置剩余执行单并结项，将实际结果关联主动学习计划；不自动加入训练，后续消费另有快照/run 证据。
10. **处理后续变化**：迟到记录、归属修正、证据失效和结项差异追加保存，由人工决定重新开启或其他处置，不覆盖历史。

## 9. 后续验收与实施状态

本阶段交付记录直接套用联合验收规范 §14.2 的 `COLLECT`/`HANDOVER` 模板；场景编号使用
`JA-COLLECT-001` 至 `JA-COLLECT-004`，跨阶段完成判定仍以联合验收规范为准。

### 9.1 验收场景

| 场景 | 应有结果 |
| --- | --- |
| 已确认计划或人工需求，多操作员/机器人和多执行单 | 来源及固定任务版本明确，人员设备人工协调，汇总按实际唯一示范 |
| 同一计划分组重复建任务、同源不同版本或派生片段 | 显示重复/归属问题，不能重复冲抵任务或计划目标 |
| 保存数或交付数达标，但合格不足；存在待审核或在途数据 | 不自动完成，不自动按缺口重复派发，展示阶段及待处理量 |
| 正常保存 result=success、固定 control_mode，实际失败/接管 | 不冒充成功纯遥操作，缺证待补或明确排除 |
| 错任务/场景、缺真实指令或控制来源、历史旧数据 | 不计合格；保留来源和差异，不能修改批次冒充新增 |
| QC PASS/REVIEW ACCEPT、REJECT、过期及审核版本不符 | 复用训练准入；有效 REVIEW ACCEPT 可合格，拒绝/过期/错版本不能绕过 |
| 任务变更未收到、取消后继续采或迟到交付、换人换设备 | 保留实际执行版本及观察时间，离线取消不冒充已停止，人工处置归属 |
| 要求、回执、数据乱序，重复交付或身份异内容 | 待补引用后关联、同内容幂等、异内容冲突，不静默用最新版 |
| 缺失/损坏文件或摘要不符、只有摘要成功样本 | 不计完整交付；成功线上摘要不自动成为示范原始数据 |
| 未保存失败或转换失败 | 前者仅摘要/日志且不计交付，后者已交付但待处理，不计合格 |
| 任务达标但未人工确认、未达标结束或剩余取消未确认 | 达标不等于 completed；未达标取消如实记录，剩余单状态不得伪造 |
| 结项后 QC/审核失效、资料删除或合法归属修正 | 保存历史依据，追加当前差异和有效数，人工处理 |
| 无训练消费证据或新快照仍需划分 | 训练使用 unknown，不把任务验收关系作为实际训练依赖，不破坏同源隔离 |
| 跨项目、只读写入、旧版本并发修改或结果截断 | 按权限/版本拒绝；限制和不完整覆盖显式提示，不输出伪完整计数 |
| 采集端传感器/关节健康检查存在或缺失 | 由采集端自行负责；任务管理不接入、不展示、不据此替代平台验收 |

### 9.2 实施状态

| 能力 | 状态 | 后续责任 |
| --- | --- | --- |
| 包/版本/Blob、转换、标注/QC/审核、项目权限 | 复用既有能力，按实际接口核对 | 平台现有组件 |
| 人工任务、固定执行单、Web/API、版本与审计 | 已实现 §7.1、离线交接、不可变任务修订、改派及取消回执；新版交接已通过真实 API/CLI 往返。归属差异审计与 CV21 纠正已接通 API/Web：hold/no_credit 只追加审计（no_credit 可撤销当前信用）；已登记 Episode 的 resolve 只对完整登记、可核验且当前合格的证据生效，限同任务、仅目标数量变化的等价目标，且需服务端可证的固定依据（缺依据返回 `equivalence_basis_missing`）。回执条目的 resolve 另由增量能力 `attribution_receipt_resolve_enabled` 控制，缺省不显示入口；只在服务端核验的嵌套 Episode/来源 pin 能证明实际任务/执行单时，才按该原始引用 resolve 并把 credit 固定到当前生效修订，错误外层 A 原样保留在 `event.original_reported`，不重写回执；错选 A、缺少/不匹配 pin 或历史 credit 均拒绝，缺/坏嵌套 pin 只能 hold/no_credit 审计。后端/HTTP 已有错误外层 A→实际 B 回归；真实浏览器回执流程已通过：错误外层 A 被拒绝，可从已授权精确修订中该 Episode 绑定的执行单选择真实 B，服务端核验嵌套 Episode/来源 pin，原回执不可变，无需已登记 Episode 行，credit 仅记当前生效修订（`/tmp/opencode/fixer-logs/smoke-0956.log` 该日志记录 67 项检查、0 失败）；真实现场归属批次仍待验收 | 平台及任务负责人 |
| 执行方 `reported_done` 汇总（cv22） | 已实现回流清单声明、saved<=total、coverage 枚举、append-only 重放/冲突与显式 supersedes；只作报告展示，不影响计数/设备状态。真实现场出件仍待外部验收 | 平台及外部采集项目 |
| 完成生命周期、pending 回流与观察导出（cv23） | 路由、能力位、pending 五字段 artifact pin/项目级 `transfer_id` 归属、终态取消快照和只读观察导出已接通；软件范围证据见[交接与联合验收](collection-task-acceptance-plan.md#cv23-p1-完成生命周期操作走查软件验收范围)：settled 409 passed/0 skipped、同构建 ctest 4/4、Web 43/43、浏览器 mocked route、final 12 passed/0 skips；真实现场录制器身份/控制/USB 与真实混合 cv23 滚动升级仍待验收 | 平台及任务负责人 |
| 任务绑定、实际执行记录与完整数据交付 | 支持固定 Episode 单条登记和按签发执行单批量回流；真实采集端出件及现场批次待验收 | 外部采集项目及交接方 |
| 验收聚合、计数、人工结项与重开 | 已实现 §7.1；固定结项明细可导出，和最近观察分离 | 平台及任务负责人 |
| 主动学习计划分组联动、跨阶段血缘 | 已确认分组来源与固定结项反馈（`cv=19`）已提供 API/Web，真实后端回归及 Web 定向测试通过。沿用既有入账与复核，不代表自动训练或完整跨阶段血缘 | 平台及任务负责人 |
| 采集端现场质量检测与采集许可 | 采集端独立负责，不纳入平台任务管理 | 外部采集项目 |
| 自动排班、现场检测上报、自动补采/训练/部署 | 首版范围外 | 不列为本文验收要求 |

本项目验收边界：经用户批准，本任务以一次同批本地服务/CLI 合成路径替代现场运行（见[采集任务交接与联合验收](collection-task-acceptance-plan.md#本项目合成验收门槛替代本次现场运行)）；合成夹具不构成物理机器人/传感器/操作员/USB/模型证据，生产/现场上线仍保留独立可选真实现场评估，且不把组织级 `MANUAL_OFFLINE` 重新标为真实现场完成。

HTTP 回归位于 `python/tests/test_collection_tasks.py`、`test_collection_handover.py`、
`test_collection_revisions.py`、`test_collection_capture_integration.py`、
`test_collection_plan_feedback.py` 和 `test_collection_attribution.py`，用合成材料和真实本地服务验证交接、修订、登记、验收、人工结项、计划反馈、CV20/CV21 归属审计、已登记 Episode 纠正，以及错误外层回执 A/实际执行单 B 的回执条目纠正（错选 A、历史 credit 拒绝，`original_reported` 保留），不运行机器人或模型。
CV22 执行方声明另有真实 HTTP 覆盖（`test_collection_handover.py` 的 0/0、partial、未知投影和显式替换）及 CLI 保留/拒绝覆盖
（`test_collection_handover_cli.py`、`test_collection_capture_cli.py`）；`pack-capture`/`publish-capture` 原样保留声明与 `supersedes_report_id`。
结项与最近观察的导出由 `test_collection_export_cli.py` 覆盖。
cv23 完成生命周期、pending 回流与观察导出的软件范围证据为：settled pytest 409 passed / 0 skipped、同构建 ctest 4/4、Web npm 43/43、浏览器 mocked route artifact，以及最终窄修复后 final pytest 12 passed / 0 skips；均为合成夹具/本地服务，不覆盖真实录制器身份、控制/USB 或真实混合 cv23 滚动升级。
报告计数只作执行方声明并 append-only 展示，0/0 合法，不增加平台计数、额度或设备状态。
Web 定向契约由 `web/test_collection_attribution.mjs` 覆盖，包括回执 item 从 revision GET 派生证据 pin 与
`attribution_receipt_resolve_enabled` 闸门。本地真实服务加浏览器 smoke
`web/smoke_collection_attribution.mjs` 覆盖既有已登记 Episode 的 CV21 resolve/撤销，以及回执 item 流程：拒绝错误外层 A、从已授权精确修订选择真实 B、服务端核验嵌套 pin、原回执不变、无需登记行、仅记当前 credit（`/tmp/opencode/fixer-logs/smoke-0956.log` 该日志记录 67 项检查、0 失败；证据 `/tmp/opencode/cv21-browser-evidence-fixer-0956/`）。检查项计数以该日志为准，不据转述抬高；这些仍是合成数据/本地服务验收，不替代真实现场字段验收。
这些均为合成数据回归，不替代现场出件。
§9.1 及联合验收规范中的跨系统场景仍需按各自范围独立验收。
