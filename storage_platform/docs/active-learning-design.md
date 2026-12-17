# 主动学习设计：基于验证反馈的数据选择与定向复采

**方案性质：架构设计与流程规范。**

**本阶段仅编写设计文档，不开发代码；新增能力待后续实施。**

计划、库存、交接和复采回流的跨阶段状态及验收以[数据闭环联合验收规范](data-loop-joint-acceptance.md)为准；本文负责选择规则和计划字段。

**设计日期：2026-10-15。**

**文档版本：v1.1。**

**采集任务管理关联更新日期：2026-10-15。**

关联文档：[训练流水线设计](training-pipeline-design.md)、
[线上 Episode 回流设计](online-episode-feedback-design.md)、
[数据血缘追溯设计](data-lineage-design.md)、
[采集任务管理设计](collection-task-management-design.md)、
[物理隔离闭环方案](isolated-data-loop-design.md)、
[模型部署设计](model-deployment-design.md)、[HTTP API](api.md)、
[标注数据契约](annotation-data-contract.md)与[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)。

利用实际训练消费与逐案例评估生成待确认复采请求的新增能力见[从训练反馈生成定向复采请求](active-learning-recollection-design.md)。

## 1. 目标、已确认选择与职责

首版将主动学习定义为**消费验证反馈，规划下一轮数据投入**：

**接收验证反馈 → 人工确认薄弱任务/场景 → 核对已有数据 → 人工填写额度
→ 系统选择数据并生成建议 → 人工确认计划 → 交接执行 → 回收结果并观察后续验证变化。**

| 已确认选择 | 首版行为 |
| --- | --- |
| 验证来源 | 兼容训练侧离线验证、真机验证与线上反馈；已有哪类使用哪类，不要求同批齐全 |
| 情境粒度 | 仅按任务 × 场景组织，不增加光照/遮挡等条件标签，也不自动识别视频情境 |
| 薄弱判定 | 负责人查看原始指标、样本数及验证端结论后人工确认，排序亦由人工确定 |
| 数量 | 人工分别填写各任务/场景的标注额度、复采目标；系统选择已有数据，不自动推算预算或调剂额度 |
| 执行 | 计划经人工确认后交接，不自动派发采集任务、不自动训练或部署 |

本环节不运行模型、不新增逐样本模型评分、不计算通用置信度、样本梯度贡献或统一 DVS 分数。
不采用固定混合采样比例，不用场景在平台的占比直接判定数据充足，不承诺固定标注节省比例。
采集批次轮转只是可复核的数据选择规则，不宣称等同于模型驱动的不确定性采样或语义多样性算法。
模型实际验证、推理算法及自动训练/部署由各自项目或后续设计负责。
成功示范采集的任务、人工分配与离线交接由[采集任务管理设计](collection-task-management-design.md)承接，
不因主动学习计划确认而自动派发；自动设备调度仍不在首版范围。

```mermaid
flowchart TD
    A[离线验证报告] --> D[固定证据登记与任务/场景核对]
    B[真机验证报告] --> D
    C[线上全部尝试摘要及诊断反馈] --> D
    D --> E[负责人确认薄弱项、优先级及两类额度]
    E --> F[固定时点库存、实际训练使用与隔离名单]
    F --> G[复用建议与批次轮转标注名单]
    F --> H[复采、诊断或补充验证建议]
    G --> I[人工确认计划版本并交接]
    H --> I
    I --> J[外部采集/现有标注与 QC、审核]
    J --> K[实际交付和有效数据反馈]
    K --> L[重新准入、新快照、后续训练与验证]
    L --> D
```

当前可复用公开文件/包版本 API、转换与标注/QC/审核链路；
**报告检查/登记、固定库存、计划草稿/确认/导出及复采结果记录等人工工作流已实现**（见 [HTTP API](api.md#主动学习验证反馈与人工计划)）。
计划确认仍不自动派单、训练或部署，跨阶段对账与现场批次待验收。
`sp-admin export-training` 已可运行（停机整包导出）；但主动学习闭环中的自动重训触发仍未实现，导出结果不等同于可直接训练的闭环。

| 责任方 | 输入/产出责任 |
| --- | --- |
| 训练端 | 执行原有离线验证，提供固定模型、验证名单、分任务/场景指标及配置证据；不在主动学习里重复跑模型 |
| 真机验证/线上反馈生产方 | 提供实际使用的 release/service 身份、尝试范围、任务结果、事件、分母及案例引用 |
| 平台 | 核对固定证据、展示指标/库存、按额度生成名单、冻结计划与交接记录、展示执行反馈 |
| 负责人 | 确认薄弱项及原因、优先顺序、额度、计划和后续效果判断 |
| 标注/审核及采集执行方 | 执行交接后的工作，提供实际文件、版本、结果和失败原因；成功示范任务按采集任务管理设计人工分配 |

## 2. 验证反馈契约

### 2.1 来源、用途与固定引用

三种来源通过支持的报告适配器接入，指标分别保留，不相加、不转成一个总分：

训练执行/评估与候选、Orin 部署及真机验证均在物理隔离平台完成；本平台只接收固定报告和身份证据，不重复运行模型、训练或部署。安装/就绪自检只说明资产加载与可启动，不能充当任务效果验证；真机任务效果须固定实际 release/service、尝试范围、协议、分组和分子/分母。

| source_kind | 示例指标 | 必须保留的计数/范围 | 含义边界 |
| --- | --- | --- | --- |
| `offline_validation` | 归一化动作 MAE、关节 rad MAE、夹爪 MAE | 独立 episode、有效窗口、排除数、固定 val/诊断名单 | 动作误差不等于真机任务失败率 |
| `robot_validation` | 成功率、接管率、失败原因分布 | 验证任务尝试总数、已确认/未确认结果及事件覆盖 | 特定验证协议的结果，不代表全部线上任务分布 |
| `online_feedback` | 按发布版本/任务/场景统计的任务结果、接管及异常 | 全部尝试摘要范围和去重名单、观察期间、结果确认覆盖率 | 不能只用完整回流的异常子集计算成功率 |

报告用途 `dataset_role` 为 `validation / diagnostic / independent_test`。
independent_test 可保存和审计，但其指标、案例不能用于常规薄弱项选择、排序或生成标注/复采计划。
已接受的离线 val 与真机验证可进入人工规划；独立测试不作为常规规划依据。
同一实验反馈含 val 和 test 时，适配器必须分离可规划部分，不能整份默认放行。
验证指标用于迭代后，保留其参与过数据选择的历史，不再宣称是未参与决策的独立测试；
最终测试继续按训练设计执行，反复使用过的 test 不能通过改名重新成为独立留出集。

已有原始反馈文件不必重写。可新增 evaluation-feedback.json 作为固定引用的摘要/索引，
指向 experiment_results、evaluation/by-task-scene、真机验证报告或线上摘要及其实际名单。
转换/适配只组织已存在的验证结果，不在平台运行模型或生成虚构指标。
独立摆渡时按原 manifest/checksums 规则校验，经公开 API 保存固定版本；已注册的训练/部署结果可再经血缘显式导入，反馈/计划人工工作流接口已实现（见[HTTP API](api.md#主动学习验证反馈与人工计划)），不同来源允许分批到达。

平台 evidence_ref 沿用[血缘设计](data-lineage-design.md)：package_id、version、manifest_digest、path、sha256、locator。
离线文件尚未入库时先用相对 path/size_bytes/sha256 定位，平台接收后补包引用；不能要求机器侧提前知道包 ID。
报告、验证名单、配置和案例文件均固定实际摘要，不能只写一个本地绝对路径或 latest。
接收记录固定 feedback_id/revision 与文件 sha256；同身份同 revision 异内容冲突，引用迟到保留 pending_reference，不覆盖首次记录。

### 2.2 最小字段

| 字段 | 类型/必填条件 | 含义、缺失处理 |
| --- | --- | --- |
| schema_version | integer，必填 | 反馈交换格式版本；新摘要为 1，未知格式只保存不猜测解析 |
| feedback_id / revision | string/integer，必填 | 反馈稳定身份和不可变修订号；同版本异内容登记冲突 |
| source_kind | enum，必填 | 上表三类来源之一；不能因都有 score 字段而混用 |
| produced_by / producer_version / produced_at | string/string/timestamp，必填 | 生产程序及记录时间；平台另记接收账号/时间 |
| evaluation_id | string，必填 | 原验证/统计批次身份，不与训练 run、部署操作或 transfer 混用 |
| model_ref | object，必填 | native_checkpoint 使用 run_id/attempt_id/step/checkpoint_inventory_sha256；release 使用 release_id/release_sha256/model_inventory_sha256 |
| model_evidence_refs | array，必填 | 原生检查点来源或实际服务会话/部署记录；未知身份不能从目标配置猜测 |
| dataset_role | enum，必填 | validation/diagnostic/independent_test；未知先待确认，不默认可规划 |
| data_ref / evaluation_config_ref | fixed refs，必填 | 数据/名单、划分或统计期间及计算协议的固定版本/摘要；缺失保留来源缺口 |
| context_mapping_ref | fixed ref，必填 | 源任务/场景字符串到项目内 task_id/scene_id 的人工确认映射；原记录已有一致 ID 时保留其字典版本引用 |
| groups[].task_id / scene_id | string/string，分组必填 | 仅这两个维度参与选择；未知不并入任意场景，不用文件路径猜测 |
| groups[].sample_counts | object，必填 | 来源适用的 episode/window/attempt、confirmed/unconfirmed/excluded 计数；未知为 null，不能默认 0 |
| groups[].metrics[] | array，允许为空 | 每项 name/value/unit/direction/counting_unit；比例还须 numerator/denominator，无法计算时 value=null |
| groups[].source_conclusion | string/null | 验证端原结论，不冒充平台已确认薄弱项；无结论仍可展示指标供人工判断 |
| groups[].case_refs / source_report_refs | arrays，必填，允许无案例时为空并说明 | 案例及原始分组结果的固定引用，不是把独立测试案例复制成训练样本 |
| gaps / exclusions | arrays，必填 | 缺失依据、未评估项及排除原因；没有时显式空数组 |

name、unit 和 direction（lower_is_better/higher_is_better）只描述指标，不触发统一阈值。
离线误差沿用训练设计的有效 16 维、50 帧窗口及 episode 等权聚合，不让重叠窗口冒充独立任务尝试。
任务成功率沿用线上策略：success/(success+partial_success+failure)，ambiguous 单列，分母为 0 时为空。
接管率须给出事件覆盖完整的尝试范围及分母，不能从没有事件文件推断零接管。

### 2.3 人工确认与比较约束

负责人对每个任务/场景确认以下类型之一，并记录人、时间、理由、所据反馈版本及优先序号：

- `weak`：已有证据表明值得优先改进，注明使用哪类指标。
- `regressed`：相对参考版本退化；须固定两份可比较报告及比较口径。
- `insufficient_evidence`：样本或记录不足，提出补验证建议；无通用最小样本量阈值。
- `not_evaluated`：没有验证覆盖，只能说未知。

总体报告无法定位任务/场景时进入待补报告流程。任务或场景缺失时保留原文，人工补充映射后新建报告修订，
不得把 task 自由文本、scene 名称的相似程度当成已确认相同情境。
已知目标业务的任务/场景可人工登记 not_evaluated 事项，但不得伪造低得分或自动派生大规模复采目标。

只有模型身份、数据范围、指标单位、归一化/聚合/采样协议和版本可比较时，才展示确定性的跨版本改善/退化。
任务成功率还须注明尝试构成、结果确认覆盖和实际模型身份。条件改变时并列展示各自事实，标为不可直接比较。
无模型/配置/数据依据的报告仍可保存并请求补证；不能自动把报告结论当作数据不足或补采必然有效的证明。
计划只消费负责人已核验且口径可比的证据版本；未核验、不可比或 independent_test 记录只保留展示/审计引用，不进入选择、排序或额度计算。

## 3. 库存、候选资格与确定性选择

### 3.1 固定时点库存

一次规划固定参考模型、报告修订、库存观察时间、实际名单和相关血缘登记水位。
按任务/场景展示以下数量及实际 episode 引用，计数状态不互相混淆：

| 库存类别 | 处理 |
| --- | --- |
| 合格已审核且可确认未被参考模型使用 | 可复用建议，交给后续新快照选择，不重复占标注额度 |
| 完整、可处理但待标注 | 自动名单候选池；仍需后续标注、有效 QC、人工审核和训练准入 |
| 实际训练已使用 | 单列，不为凑额度重复选作新数据；已使用仍表现差优先诊断 |
| 仅列入快照、实际使用未知 | 显示 unknown，不能计入已训练或确认未使用 |
| 元数据/来源缺失、冲突或隔离 | 待补证、待修复或隔离清单，不进入自动名单 |
| 成功线上摘要/未保存尝试 | 可作诊断与覆盖统计，不能当成完整示范库存 |

实际训练使用依据截止参考检查点的 data_usage_ref，包含可追溯的父运行/恢复来源。
仅 snapshot_contains 不足以证明已用；消费记录不完整时不能把未列出的 episode 当成未使用。
“未使用”声明仅限已提供完整使用证据的 DR02 训练来源范围；外部基座预训练数据未提供时注明范围边界，
不声称已知其全部历史数据。缺少当前 DR02 使用记录的项目列待核对，不生成“确定新增覆盖”的结论。

库存为平台已收到并核验的资料范围，不能据此断言机器人或训练侧没有其他数据。
同一采集尝试的多个原始包、派生版本和片段归入同源关系，不用包数充当独立示范数。

### 3.2 待标注候选资格

自动选择前须满足：

1. 正常保存完整 HDF5，文件校验通过，已转换为支持的可读派生 episode，源时间轴和动作语义明确。
2. task_id/scene_id 和真实任务指令来源可核对；操作员确认成功，有覆盖整个 episode 的可信纯遥操作控制证据。
3. 原始/派生固定版本、稳定 episode/采集批次/同源映射可用；声明不一致或不同内容冲突先待核对。
4. 无当前有效 REJECT/REJECT_DATA、已知损坏或尚未解除的源数据问题；已有问题走原修复/审核流程。
5. 不属于受保护 val/test、诊断评估保留数据及其同批次/同源版本和派生片段；其他已确认计划占用的相同工作项不重复选择。

缺关键依据进入待补证池，不以固定 result=success、control_mode 或采集者填写 teleop_only 单独证明成功/纯遥操作。
英语指令准备及最终标注/QC/审核按训练准入完成，不为了入候选池提前伪造全部完成状态。
待标注候选**不要求预先获得最终标注版本的 QC PASS**；如已有 QC/审核，显示其固定依据与是否过期。
主动学习名单不替代已有审核队列的强制处理要求，也不改变 QC 决策、抽检或盲审规则。

评估保留数据按已知固定名单、采集批次和同源关系排除，不能仅排除某个文件版本。
复采获得新的真实采集批次后，仍按原 80/10/10、批次/同源隔离要求重新冻结训练快照；不把新数据全部强制归 train。

### 3.3 名单算法与额度

算法标识为 `batch_round_robin_v1`，不运行模型、不计算 embedding，不随机抽样：

1. 负责人分别设置 annotation_quota、recollection_target，均为非负整数；每组独立，允许为 0。
2. 冻结候选池实际名单。每个 episode 固定一个明确选择的版本，多版本依据不清先待核对，不在执行时取 latest。
3. 采集批次按 collection_batch_id 的稳定字典序排列；批次内按 started_at 升序，再按 episode_id 字典序排列。
4. 每轮从每个非空批次取一条，跳过本计划已选的同源组，再循环，直到达到该组 annotation_quota 或候选耗尽。
5. 为每条保留固定版本、批次/同源组、顺序、选择理由；为每个跳过项保留排除原因。源时间缺失不以文件 mtime 替代。

批次轮转只保证所掌握元数据层面的分散，不保证动作/视觉语义不同。
跨任务/场景出现同源归属冲突时先待核对，不能重复计数。标注额度按唯一 episode 计数，派生片段不另占名额。

候选不足记 annotation_shortfall=annotation_quota-selected_count，不能自动放宽资格、借其他任务额度或转成复采数量。
已审核复用建议单列，不自动冲减任何额度；负责人可查看后调整草稿，再生成新名单。

复采目标是**新增、完整交付且通过相应准入的成功纯遥操作示范数**，不是尝试数或 HDF5 文件数。
尝试、成功保存、任务失败、缺证据、QC/审核拒绝、最终有效数量分别记录，未保存和不合格项不冲抵目标。
复采是新的人工示范采集交付，不把失败/自主/接管轨迹改标成正确动作，也不假设成功线上摘要背后文件已经入库。
不新增两阶段按需回流，不改变异常完整回流、成功摘要和机器侧 90 天保留策略。

### 3.4 决策输出

| 验证与库存情况 | 建议类型 | 人工决定 |
| --- | --- | --- |
| 薄弱项有合格未使用示范 | `reuse_approved` | 是否纳入后续新快照；不修改历史训练 |
| 薄弱项有合适待标注示范 | `annotate_existing` | 额度和固定名单；入选不保证最终合格 |
| 已知完整示范不足 | `recollect_demo` | 新成功示范目标数及交接要求，注明库存范围 |
| 合格示范已使用较多但仍弱 | `diagnose_first` | 核查质量/指令/训练/部署映射，补采不是默认原因结论 |
| 样本/依据不足或未覆盖 | `validate_more` | 由验证方补充验证计划，之后重新确认薄弱项 |

同一任务/场景可有多类建议，但标注和复采额度分别由负责人填写，系统不根据分数自动分配。
所有建议须保留验证证据与库存依据；“较多”“不足”的业务判断由负责人确认，不设置全平台统一数量门槛。

## 4. 计划版本、交接与执行反馈

### 4.1 计划最小字段

| 字段 | 要求 |
| --- | --- |
| plan_id / revision / schema_version | 计划稳定身份、版本和文件格式；同一确认版本不可改写 |
| reference_model_ref / feedback_refs | 参考模型、报告固定修订/摘要及原始证据；两种来源不默认对应同一模型 |
| inventory_ref / inventory_observed_at / lineage_watermark | 实际候选池、统计时点及已知使用/隔离依据的固定引用；不能只保存筛选表达式 |
| context_mapping_ref | 与报告一致的任务/场景映射版本；改变映射须新计划版本 |
| groups[].task_id / scene_id / assessment / priority_order | 人工确认项，assessment 含类型、确认人/时间/理由、报告分组引用；priority_order 为正整数，不是模型分数 |
| groups[].annotation_quota / recollection_target | 两类人工额度及数量口径；0 不自动替换为默认额度 |
| groups[].selected[] | episode_id、批次/同源组、采集时间、原始/派生固定引用、来源证据、selection_rank、理由与实际使用状态 |
| groups[].reuse_recommendations / suggestions | 合格复用、复采/诊断/补验建议及依据，分别保存，不冒充已执行 |
| groups[].selected_count / annotation_shortfall / exclusions | 实际名单数量、未满足额度及逐项原因；0 和空列表显式记录 |
| created_by/at、confirmation、supersedes_revision、change_reason | 草稿、人工确认及修订审计；批准后的组成改变生成新版本 |
| status | draft/confirmed/superseded/cancelled；计划状态不等于采集任务、QC 或训练状态 |
| result_refs / handover_refs | 追加交接和执行反馈的固定记录引用，不写入已冻结计划正文造成改写 |

草稿可编辑，每次重新生成保留版本/生成记录；确认时核对预期草稿版本、额度、名单、引用可读性及冲突。
数据状态变化或其他确认计划已占用同一标注工作项时，确认失败并列原因，不能静默换候选。
确认后的内容冻结，计划文件摘要保存在外部交付 manifest/记录中，不对含自身摘要的文件自引用哈希。
后续发现文件被删除、审核撤销或证据变化时追加失效/问题反馈，不改写当时确认依据，不继续声称当前有效。

交接、接收、提交结果、质量复核、实际训练使用和效果判断均为独立追加记录。
修改 confirmed 计划须建立新 revision 并由人重新确认；旧版保留并记录 superseded/取消生效事件。
修订未自动撤销执行方已有工作，必须人工交接变更，记录已做工作和归属，避免不同版本重复计数。

### 4.2 对外交接与结果核验

标注交接只提供 episode 固定引用和优先顺序，通过现有领取/提交/审核流程工作，不能绕过租约或强行覆盖现有审核优先级。
复采交接提供任务/场景、目标数量、成功纯遥操作与证据要求、交接负责人及计划版本。
确认计划后，平台将复采要求作为执行单交接给外部采集方，由外部负责执行；平台不自动派发、训练或部署。
成功示范复采由[采集任务管理设计](collection-task-management-design.md)承接：负责人引用已确认计划和具体分组，
人工创建任务、分配执行单，经离线文件交接，依据平台验收结果核算合格数并人工结项；这些人工能力已实现（cv=17/18/19），现场交接和真机批次仍待验收。
人员与机器人由人工安排，不增加自动排班；采集端自行负责现场检测，其检测结果不进入平台任务管理。
计划目标与采集任务分配额度分别保存，多个任务/执行单的同源交付不能重复冲抵分组目标。

| 结果记录 | 至少保留的实际事实 | 计数边界 |
| --- | --- | --- |
| 标注结果 | plan/revision/条目、提交和审核人/时间、标注版本、QC/审核引用、拒绝原因 | 完成工作量与最终合格示范数分别统计；拒绝项不冒充合格 |
| 复采交付 | plan/revision/分组、collection_task_ref、execution_order_refs、真实新 collection_batch_id、episode 名单、原始/派生摘要、任务/控制/结果来源 | 尝试、保存、任务失败、待补证、QC/审核拒绝和合格分别计数；历史缺任务绑定显示缺口 |
| 质量复核 | 与实际数据/标注对应的有效 QC/审核及当前可读性 | 复制到 USB、上传、转换成功都不等于合格 |
| 后续数据/训练 | 新 snapshot/splits、run/checkpoint 和实际消费证据 | 快照包含不等于实际训练；unknown 不计作已使用 |
| 后续验证 | 固定模型/数据/协议、分组指标、比较依据和人工判断 | 不兼容口径不宣称改善；指标改善不证明单条数据的因果贡献 |

复采目标完成数只统计计划生效后真实新采、完整入库并满足相应准入的唯一示范，按同源关系去重。
不能把已有数据改批次名冒充新采；后续审核失效须追加记录并重新核对当前有效数。
最终有效数量不足时展示差额，负责人决定补充计划或调整新版目标，不自动无限补采。
标注已完成但未通过审核时仍记录所花人工投入，不自动从历史工作量中抹去。

## 5. 目录与 JSON 示例

### 5.1 物理交付与文件校验

```text
transfer-al-20261015-001/
├── manifest.json                      # transfer_id、类型、计划/报告身份与实际文件清单
├── evaluation-feedback.json           # 可只交反馈；不同来源可独立摆渡
├── plan.json                          # 有确认计划时交付，不是训练 snapshot
├── inventory.json                     # 实际候选/库存、使用与隔离依据
├── selection-evidence.jsonl           # 逐 episode 来源/选择或排除依据
├── source/                            # 携带的原报告/名单/配置/任务场景映射
├── results/                           # 可独立后送的交接、标注、复采和验证反馈
├── checksums.sha256
└── README.txt                         # 未携带引用、缺口与人工交接说明
```

这不是要求每次同时携带报告、计划和结果。支持先反馈后规划，或结果独立交付后关联。
manifest.files 逐文件固定 path/size_bytes/sha256，不包含 manifest/checksums 自身；
checksums 覆盖 manifest 和实际文件清单，排除自身，未携带依赖明确列 external_refs 及摘要。
平台经现有公开 API 保存不可变包版本；独立报告 JSON 可作为该包 raw 原始业务证据，索引作为 auxiliary，
不把它当成机器人轨迹，也不以没有 raw 的空包绕过现有发布要求。

以下都是**未来交换文件示例，不是现有 API 请求或已执行结果**。
重复字符摘要和指标仅说明格式，真实交付必须逐文件计算并补齐证据闭包，不能照抄示例作为可运行包。

### 5.2 离线验证反馈示例

此例为独立的未来验证批次，含 8 个 100 帧 episode，共 408 个完整 50 帧窗口、392 个不完整尾部起点。
不改变训练设计中另一个示例快照的 8/1/1 实际名单，也不宣称下列指标代表真机成功率。

```json
{
  "schema_version": 1,
  "feedback_id": "feedback-eval-dr02-20261015-001",
  "revision": 1,
  "source_kind": "offline_validation",
  "produced_by": "offline-evaluator",
  "producer_version": "eval-dr02-reviewed-001",
  "produced_at": "2026-10-15T02:00:00Z",
  "evaluation_id": "eval-dr02-20261015-001",
  "model_ref": {
    "kind": "native_checkpoint",
    "run_id": "run-dr02-20261015-001",
    "attempt_id": "attempt-001",
    "step": 1000,
    "checkpoint_inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444"
  },
  "model_evidence_refs": [{"path": "source/run-record.json", "sha256": "6666666666666666666666666666666666666666666666666666666666666666"}],
  "dataset_role": "validation",
  "data_ref": {
    "snapshot_id": "snapshot-dr02-20261015-001",
    "snapshot_sha256": "1111111111111111111111111111111111111111111111111111111111111111",
    "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
    "split": "val",
    "members_ref": {"path": "source/val-window-list.json", "sha256": "9999999999999999999999999999999999999999999999999999999999999999"}
  },
  "evaluation_config_ref": {"path": "source/evaluation.json", "sha256": "5555555555555555555555555555555555555555555555555555555555555555"},
  "context_mapping_ref": {"path": "source/task-scene-map.json", "sha256": "8888888888888888888888888888888888888888888888888888888888888888"},
  "groups": [
    {
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "sample_counts": {"episodes": 8, "windows": 408, "excluded_window_starts": 392},
      "metrics": [
        {"name": "normalized_action_mae", "value": 0.12, "unit": "normalized_action", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"},
        {"name": "joint_mae", "value": 0.04, "unit": "rad", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"},
        {"name": "gripper_mae", "value": 0.03, "unit": "gripper_0_1", "direction": "lower_is_better", "counting_unit": "episode_equal_mean"}
      ],
      "source_conclusion": "供负责人结合历史对照判断，不自动设置薄弱阈值。",
      "case_refs": [],
      "case_gap_reason": "本例仅展示分组报告，逐例位置在验证名单与原报告中。",
      "source_report_refs": [{"path": "source/by-task-scene.json", "sha256": "7777777777777777777777777777777777777777777777777777777777777777", "locator": {"kind": "json_pointer", "value": "/groups/0"}}]
    }
  ],
  "gaps": [],
  "exclusions": [{"reason": "incomplete_tail", "window_starts": 392}]
}
```

### 5.3 真机/线上任务结果指标片段

以下为另一份报告的 model_ref、data_ref 和 groups 片段；完整交付仍须有 §2.2 的其余元信息/配置/映射/源证据。
不能假定该 release 和上一例 checkpoint 是相同有效模型；有关联也须沿部署适配来源核对，指标仍分别展示。

```json
{
  "source_kind": "robot_validation",
  "dataset_role": "validation",
  "model_ref": {
    "kind": "release",
    "release_id": "release-dr02-pick-cup-20261014-001",
    "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "model_inventory_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
  },
  "data_ref": {
    "evaluation_id": "robot-eval-20261015-001",
    "attempts_ref": {"path": "source/robot-attempts.jsonl", "sha256": "3333333333333333333333333333333333333333333333333333333333333333"},
    "session_evidence_ref": {"path": "source/actual-sessions.jsonl", "sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"}
  },
  "groups": [
    {
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "sample_counts": {"attempts": 30, "confirmed": 28, "unconfirmed": 2, "success": 18, "partial_success": 2, "failure": 8, "excluded": 0},
      "metrics": [
        {"name": "task_success_rate", "value": 0.6428571428571429, "numerator": 18, "denominator": 28, "unit": "ratio", "direction": "higher_is_better", "counting_unit": "confirmed_attempt"},
        {"name": "takeover_rate", "value": 0.2, "numerator": 6, "denominator": 30, "unit": "ratio", "direction": "lower_is_better", "counting_unit": "attempt_with_complete_event_coverage"}
      ]
    }
  ]
}
```

online_feedback 使用同样的任务计数语义，但源范围必须固定全部线上尝试摘要、时间段、去重结果和真实会话证据，
不能拿这份专项真机验证直接代表线上分布。任一比例分母为 0 时 value=null；未确认数量保留，不混成已确认失败。

### 5.4 已确认计划示例

此例只参考 §5.2 的离线报告，weak 是负责人结合所引用历史对照后的人工判断，不由 0.12 这个数值自动得出。
annotation_quota=2 和 recollection_target=3 是两项独立人工决定；待标注名单并不抵扣复采目标。
源数据/使用记录/对照报告的实际文件和完整证据须另行交付；本文只展示引用结构。

```json
{
  "schema_version": 1,
  "plan_id": "al-plan-dr02-20261015-001",
  "revision": 1,
  "status": "confirmed",
  "reference_model_ref": {
    "kind": "native_checkpoint",
    "run_id": "run-dr02-20261015-001",
    "attempt_id": "attempt-001",
    "step": 1000,
    "checkpoint_inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444"
  },
  "feedback_refs": [{"feedback_id": "feedback-eval-dr02-20261015-001", "revision": 1, "path": "evaluation-feedback.json", "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}],
  "context_mapping_ref": {"path": "source/task-scene-map.json", "sha256": "8888888888888888888888888888888888888888888888888888888888888888"},
  "inventory_ref": {"path": "inventory.json", "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
  "inventory_observed_at": "2026-10-15T03:00:00Z",
  "lineage_watermark": 1200,
  "selection_policy": "batch_round_robin_v1",
  "groups": [
    {
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "assessment": {
        "kind": "weak",
        "confirmed_by": "data_owner_001",
        "confirmed_at": "2026-10-15T03:10:00Z",
        "reason": "结合本轮离线结果及同协议历史对照，确认本轮优先投入；不据此声称真机失败率。",
        "evidence_refs": [{"path": "source/comparison.json", "sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"}]
      },
      "priority_order": 1,
      "annotation_quota": 2,
      "recollection_target": 3,
      "recollection_counting_unit": "new_qualified_success_teleop_episode",
      "selected": [
        {
          "episode_id": "robot_007/batch-cand-a/attempt-000001",
          "collection_batch_id": "batch-cand-a",
          "source_group_id": "candidate-source-a",
          "started_at": "2026-10-14T08:00:00Z",
          "lerobot_ref": {"package_id": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "version": 2, "manifest_digest": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc", "episode_index": 0},
          "episode_evidence_ref": {"path": "source/candidate-a.json", "sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},
          "selection_rank": 1,
          "reason": "batch_round_robin",
          "usage_status": "not_used",
          "usage_scope": "declared_dr02_training_lineage"
        },
        {
          "episode_id": "robot_007/batch-cand-b/attempt-000001",
          "collection_batch_id": "batch-cand-b",
          "source_group_id": "candidate-source-b",
          "started_at": "2026-10-14T09:00:00Z",
          "lerobot_ref": {"package_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "version": 2, "manifest_digest": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", "episode_index": 0},
          "episode_evidence_ref": {"path": "source/candidate-b.json", "sha256": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"},
          "selection_rank": 2,
          "reason": "batch_round_robin",
          "usage_status": "not_used",
          "usage_scope": "declared_dr02_training_lineage"
        }
      ],
      "selected_count": 2,
      "annotation_shortfall": 0,
      "reuse_recommendations": [],
      "exclusions": [],
      "suggestions": [{"kind": "recollect_demo", "target_count": 3, "reason": "负责人独立确认的新批次成功纯遥操作示范目标"}]
    }
  ],
  "created_by": "data_owner_001",
  "created_at": "2026-10-15T03:05:00Z",
  "confirmation": {"confirmed_by": "data_owner_001", "confirmed_at": "2026-10-15T03:20:00Z"},
  "supersedes_revision": null,
  "change_reason": null
}
```

episode_evidence_ref 固定原始文件/版本、派生映射、成功/控制来源、隔离检查和实际使用证据；
这里不能只引用一个无内容摘要的 episode_id 就宣称资格已齐全。完整交付需枚举所有文件和排除项。
交接和结果记录由外部日志关联 plan_id/revision，不因后来补入结果而改变这份已确认计划摘要。

### 5.5 实际复采反馈片段

以下是关联 §5.4 计划的独立结果记录示例，数据及摘要均为结构示意。
四次尝试中三次保存，两个任务成功中一个被 QC/审核拒绝；第四次未保存且结果未确认，
故合格数仅 1、距目标 3 尚差 2。与[采集任务验收示例](collection-task-management-design.md#64-平台验收与数量示例)使用同一组演示记录。
逐项原始/派生文件、控制来源、结果及 QC/审核证据均由 episode_evidence_ref 展开，不是仅靠自填计数验收。
实际文件及完整 manifest 另交付；相同 result_id/revision 重传不重复增加计数。

```json
{
  "schema_version": 1,
  "result_id": "al-result-recollect-20261016-001",
  "revision": 1,
  "plan_id": "al-plan-dr02-20261015-001",
  "plan_revision": 1,
  "collection_task_ref": {"collection_task_id": "collect-demo-20261015-001", "revision": 1, "sha256": "4444444444444444444444444444444444444444444444444444444444444444"},
  "execution_order_refs": [{"execution_order_id": "collect-order-20261015-a", "revision": 1, "sha256": "5555555555555555555555555555555555555555555555555555555555555555"}],
  "produced_by": "collection-delivery-recorder",
  "producer_version": "delivery-reviewed-001",
  "produced_at": "2026-10-17T06:00:00Z",
  "task_id": "pick_cup",
  "scene_id": "table_01",
  "collection_batch_id": "batch-recollect-20261016-001",
  "episodes": [
    {"episode_id": "robot_007/batch-recollect-20261016-001/attempt-000001", "recording_status": "saved", "operator_outcome": "success", "qualification": "qualified", "episode_evidence_ref": {"path": "source/recollect-a01.json", "sha256": "1111111111111111111111111111111111111111111111111111111111111111"}},
    {"episode_id": "robot_007/batch-recollect-20261016-001/attempt-000002", "recording_status": "saved", "operator_outcome": "success", "qualification": "rejected", "episode_evidence_ref": {"path": "source/recollect-a02.json", "sha256": "2222222222222222222222222222222222222222222222222222222222222222"}},
    {"episode_id": "robot_007/batch-recollect-20261016-001/attempt-000003", "recording_status": "saved", "operator_outcome": "failure", "qualification": "excluded_task_failure", "episode_evidence_ref": {"path": "source/recollect-a03.json", "sha256": "3333333333333333333333333333333333333333333333333333333333333333"}},
    {"episode_id": "robot_007/batch-recollect-20261016-001/attempt-000004", "recording_status": "not_saved", "operator_outcome": "ambiguous", "qualification": "excluded_not_saved", "episode_evidence_ref": {"path": "source/recollect-a04.json", "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}}
  ],
  "counts": {"attempts": 4, "saved": 3, "success": 2, "failure": 1, "unconfirmed": 1, "quality_rejected": 1, "pending_evidence": 0, "qualified": 1},
  "target": 3,
  "shortfall": 2,
  "target_met": false,
  "training_usage": {"status": "unknown", "snapshot_refs": [], "run_refs": [], "usage_refs": []},
  "subsequent_feedback_refs": []
}
```

平台从固定逐项证据复核 qualification 和实际新采/同源去重，不能因执行方声明 qualified 就直接认可。
未有新快照/训练消费记录时 training_usage=unknown；没有后续验证报告不代表已经改善。
这类执行事实可独立摆渡并追加关联，不回写 plan.json，不自动补采、不自动改目标。

## 6. 后续 API、Web 与存储边界

### 6.1 拟议接口能力

下表保留能力契约摘要；报告检查/登记、固定库存、计划草稿/确认/修订/取消/导出和类型化结果等人工工作流已在
[HTTP API](api.md#主动学习验证反馈与人工计划)实现，并受 `enabled`、权限、幂等和 CAS 约束。
未在 api.md 列明的自动调度、训练、部署或外部出件能力仍不视为已支持。
每个写操作携带幂等键及预期修订号，服务端记录认证用户、时间和原因，不信任客户端自填的批准身份。

| 能力 | 最小输入 | 最小输出与失败行为 |
| --- | --- | --- |
| 报告登记/修订 | 固定包版本、文件/清单摘要、feedback_id/revision、transfer_id、原报告引用 | 逐项接收/重复/冲突/缺失、可规划范围及缺口；独立测试标记禁止规划 |
| 库存查看 | 参考模型、task/scene、固定查询时点与隔离/使用证据范围 | inventory_id/摘要、水位、各类计数、实际 episode 固定版本与逐项未知/排除原因；不能只返回总数 |
| 新建/编辑规划 | 报告修订、人工分组判断/优先序号、两类额度、expected_revision | draft 版本、校验问题；负数/非整数额度拒绝，0 为有效值，空值须人工补齐 |
| 生成候选 | 草稿版本、固定库存引用、selection_policy | 新生成版本、实际名单、选择顺序、复用/复采/诊断/补验建议、排除项及未满足额度 |
| 确认/取消/修订 | 预期草稿/确认版本、人工意见及原因 | 冻结确认依据、状态事件/新版本；并发修改或已占用工作项返回冲突，不自动替换名单 |
| 交接登记 | plan_id/revision、接收方、工作类型、清单摘要、时间/回执 | 独立 handover_id 和证据引用；不创建外部采集调度任务 |
| 执行/后续验证登记 | plan_id/revision、结果身份及固定版本、实际 episode/QC/审核/训练/验证引用 | 逐项接收结果、与计划差异及资格/使用未知；不自动改为训练就绪 |
| 查询/导出 | 计划/报告身份、版本、查询水位、分页条件 | 冻结内容、追加事实、JSON 证据明细与 CSV 交接/差异表；附生成时间、范围及截断说明 |

单项损坏不抹去同批已收证据；同身份同修订同内容幂等接收，同身份同修订异内容登记冲突。
缺少外部引用可先登记为待补齐，后到证据经核对后关联，不能在解析失败时生成确定性结论。
正文、文件摘要和服务端审计必须同时可追溯；合法修订使用新版本及 supersedes 引用。
服务端确认时再次核对文件、审核有效性、验证隔离与工作占用，原子提交确认和占用记录，
防止两个并发计划重复领取同一标注工作；已完成工作不因原计划取消而重计为新工作。

访问遵守现有项目权限：读权限可看已确认计划和允许读取的证据，草稿与所有写操作需要 can_write。
报告或计划内的 project_id 不能绕过认证上下文；跨项目引用不泄露详情。
沿用 Cookie 写请求的 X-CSRF-Token、程序会话 Bearer、Idempotency-Key 和现有错误结构；
列表 limit 为 1–200、默认 50，cursor 不透明，返回 items/next_cursor。
错误区分格式错误、权限不足、不可读引用、证据待补、版本冲突，不通过 HTTP 成功就宣称证据完备。
完整库存生成须读完同一水位的分页范围；遍历被截断时不得确认“库存不足”或“无其他影响”。

### 6.2 Web 交互

未来页面提供：验证来源切换及原报告查看、任务×场景分组、样本/排除/未确认数量、证据缺口、
人工判断与排序、两类额度编辑、固定库存明细、候选顺序与未满足额度、确认预览、交接/结果和版本差异。
离线误差、真机成功率及线上指标分别展示，不用统一颜色阈值自动认定薄弱。
仅有总体指标、缺失身份/口径或 independent_test 时显示不可用于相应规划的原因；
样本少时保留数量和来源局限，由负责人决定补验证，不替人下结论。

确认预览应列出实际名单及其版本、额度与缺口、建议和证据，人工确认后才可导出交接。
计划建议、交付事实、质量结果、实际训练使用和后续验证分别显示，训练使用缺记录显示 unknown。
Web 以能力响应 enabled 为准；在能力关闭/未启用时不得展示可执行按钮。
不增加模型运行按钮、远程部署控制或设备排班入口。

### 6.3 实现边界

Web/工具仅通过公开 API；gateway 只做协议翻译并调用 StorageEngine。
报告/计划文件复用现有 Blob/包不可变版本；登记、计划审计和关系由后续 StorageEngine 扩展承接，
规范元数据提交经 Raft，索引可重建，不引入独立图数据库，也不让 API 直接访问 RocksDB 或拼接存储路径。
报告及任务/场景适配器必须有固定版本，未知格式保留原文件及解析缺口。
此处不新增任何当前服务配置、数据库键或 SDK 方法；具体持久化接口与公开路由须在实施时评审。
关联关系复用[血缘设计](data-lineage-design.md)，区分“报告指导计划、计划选择数据”和“训练实际消费数据”。

## 7. 人工操作 SOP 与效果观察

1. **接收反馈**：核对 USB 清单/摘要，经公开 API 保存原报告、名单和配置；登记反馈来源、用途及实际模型身份，独立测试隔离。
2. **确认任务/场景**：核对固定映射与指标口径。只有总体指标则先补报告；身份或比较依据缺失时记录缺口，不宣称跨版本退化。
3. **确认薄弱与投入**：负责人记录判断、理由、优先顺序，分别填写标注额度和新增合格示范复采目标；证据不足时可选择先补验证。
4. **核对库存**：固定时点/水位和所有实际候选，区分完整示范、待补证、摘要、使用未知及已隔离数据；已有大量实际使用数据时先核查数据/训练/部署问题。
5. **生成并审查**：按 batch_round_robin_v1 生成固定名单，核对同源去重、批次轮转、排除与额度缺口。不得自动调额度或用成功摘要补足名单。
6. **确认交接**：核对预期版本及数据当前状态，人工冻结计划，交接标注或复采要求；既有领取/审核流程不变，采集人员与设备安排由执行方负责。
7. **回收事实**：核对实际文件/版本及交接回执，登记尝试、失败、标注工作量和 QC/审核结果；不合格项不计入新增合格目标，重复交付不重复计数。
8. **下一轮准入**：有效数据按训练设计进入新快照及批次隔离划分，人工运行训练，等待检查点截止点实际消费证据；计划确认不触发训练。
9. **观察验证变化**：接收后续分组报告并核对模型、名单和协议可比性，人工记录改善/退化/无法比较。需要修改目标或名单时建立新计划版本并重新交接。

| 观察项 | 统计口径与限制 |
| --- | --- |
| 规划与交付 | 分组分别列标注额度/所选/已提交及复采目标/尝试/保存/合格/差额；两类数量不相抵 |
| 标注投入 | 唯一 episode 数、重复劳动及实际工时；审核拒绝仍保留已发生投入 |
| 新增合格示范 | 实际新采、同源去重、当前有效 QC/审核的成功纯遥操作 episode；撤销后另记当前有效数 |
| 训练使用 | 快照成员与截止检查点实际 train 消费分列；val/test 不算 train，缺记录为 unknown |
| 验证变化 | 同 task/scene 下分别比较各来源原始指标/样本数/协议；换口径或换名单时标为不可直接比较 |
| 覆盖情况 | 描述已知任务/场景、批次和可用资料分布，不以占比判定充足，不把未覆盖当失败率为零 |

不设固定“节省 30% 标注”或“缩短 40% 时间”等收益目标；以实际工作量和可比较验证结果观察投入效果。
报告改善只能说明本轮模型和协议下的观测变化，不证明本计划、某条样本或某次复采的独立因果贡献。
计划/反馈证据由人工管理保留，不套用机器人原始数据 90 天期限；源文件删除后保留身份、摘要和关系，显示不可读。

## 8. 后续验收与实施状态

### 8.1 后续实施验收场景

下表是后续能力的验收要求，**本阶段没有运行这些功能测试**。

| 场景 | 预期结果 |
| --- | --- |
| 同时收到离线动作误差与真机成功率 | 分源展示原口径、分母及身份，不生成统一总分；由人确认判断 |
| 仅有总体得分/任务或场景缺失 | 保存原报告，待补分组/映射；不能自动定位薄弱场景 |
| 样本少、未确认结果或无事件覆盖 | 数量/局限单列，不套统一样本量门槛、不推断零异常 |
| 模型身份/协议/数据版本缺失 | 可保存且提示证据缺口；禁止确定性跨版本比较 |
| 报告含独立测试 | 可审计但不参与规划；val/test 混合文件只放行已分离的 val 部分 |
| 已审核成功纯遥操作且确认未用 | 生成复用建议，等待新快照选择，不自动训练 |
| 完整待标注成功纯遥操作且尚无最终 QC PASS | 可入候选池；最终准入仍须有效 QC/审核 |
| 同源不同版本/派生片段、多个批次及同时间样本 | 同源只选一次；批次轮转、时间/稳定 ID 排序可复现 |
| 标注额度大于候选数 | 报短缺，不放宽条件、不自动增加复采目标 |
| 失败/接管/自主执行误入示范池 | 排除或待补真实来源证据，不因结果成功就认作纯遥操作 |
| 成功仅摘要、未保存失败 | 可用作验证/诊断依据，不能计作完整示范或补足候选 |
| 候选属于验证/测试保留批次或同源 | 排除，不通过重命名、裁片或新版本规避隔离 |
| 实际使用清单缺失或只含快照成员 | 标为 unknown，不当成未使用，不作确定性复用判断 |
| 候选不足且已有较多实际训练示范 | 同时展示库存/短缺及诊断建议，人工决定投入，不能自动承诺复采有效 |
| 确认前文件变化/已被占用、并发确认 | 返回冲突/失效明细，不静默换名单或重复占用工作 |
| 确认后标注修订、源版本删除或审核撤销 | 原计划保留，追加问题/失效反馈；重新选择须新 revision |
| 同身份同内容重复交付/异内容冲突/文件损坏 | 幂等接收不重计；冲突/损坏逐项登记，不覆盖历史证据 |
| 人工修订、计划与外部实际执行不一致 | 新版本与交接审计独立保存，实际名单照实记录，不回改旧计划 |
| 复采保存成功但任务失败、QC 拒绝或缺证据 | 尝试/工作量记录保留，不计为合格目标完成 |
| 后续只有快照引用、无训练消费证据 | 不宣称模型已用计划数据；补齐后再关联实际 checkpoint |
| 后续指标变化但口径/数据集改变 | 显示不可直接比较，不错误计作效果改善 |
| 跨项目、只读写入、库存/查询被截断 | 按权限拒绝；截断显式提示，不宣称库存完整或据此生成确定性不足结论 |

### 8.2 实施状态

| 能力 | 当前状态 | 后续责任 |
| --- | --- | --- |
| 固定包/版本、公开文件读写、转换、标注/QC/审核及项目权限 | 复用既有能力，按实际接口核对 | 平台现有组件 |
| 分任务/场景验证报告、模型/数据/协议与真实计数 | 由隔离训练/部署/验证方产出；平台已实现固定报告检查/登记及人工计划联动，真实外部证据和现场批次仍待验收 | 训练端、真机验证及线上反馈方 |
| 固定库存、使用/隔离核对、批次轮转选择与建议 | 已实现固定库存/计划/确认/导出 API/Web；真实批次和外部证据复核仍待验收 | 平台，通过 StorageEngine/公开 API 承接 |
| 规划编辑/确认、交接/结果、Web/API/导出 | 已实现（见 [HTTP API](api.md#主动学习验证反馈与人工计划)）；真实后端回归通过，现场交接仍由人工完成 | 平台及人工负责人 |
| 新成功示范采集与任务/人工分配 | [独立采集任务](collection-task-management-design.md#7-web公开-api-与实现边界)已支持人工需求、分配及 `cv=19` 计划来源/固定结项反馈；本环节不自动派发 | 平台、负责人及外部采集执行方 |
| 自动调度/训练/部署、逐样本模型评分与通用置信度 | 本次范围外 | 不作为本文首版验收要求 |

实现与回归覆盖反馈登记、固定库存、计划草稿/确认/导出和复采复核；真实外部报告、现场交接和
跨阶段对账仍待执行。文档校验只证明示例、链接和接口边界一致，不替代真实验收，也不表示平台自动训练或部署。
