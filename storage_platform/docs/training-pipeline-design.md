# 训练流水线设计：数据交付、训练结果回流与外部交接契约

**方案性质：平台侧数据交付与训练结果回流契约；训练执行由外部物理隔离系统承担，不属于本平台待开发范围。**

> **范围修订（2026-11-24）**：训练执行、评估与模型候选（DR02/LeRobot 加载器、π0.5 LoRA、离线资产、训练运行/恢复、固定集合评估、人工候选确认）整体移出 storage_platform 待开发范围，由训练侧物理隔离系统负责。本平台只保留训练选数、冻结快照与导出（已实现），通用文件上传/读取（现有公开 API），血缘导入/查询（现有契约），以及面向训练结果的离线回流、主动学习与定向复采接口契约（按独立设计推进，不宣称已实现）。
>
> 本文保留的 openpi/DR02 技术参考、外部 SOP、交换示例与端侧验收场景，是**外部系统必须提交的交接证据要求**，不是本平台的实施 backlog。平台不执行训练、不产生模型候选，也不自动派单。

> **后续质检设计（2026-10-24，主体已实现）**：[三路相机、关节与夹爪质检](annotated-multimodal-qc-design.md)区分质量合格、已知数据限制与训练资格。正式三路训练要求三路齐全；历史未知证据不自动伪造或豁免，按训练所需事实逐项确认。该设计不新增综合分数或回放硬门槛，不改变固定清单规则。

训练阶段的跨阶段交接、快照准入和联合验收以[数据闭环联合验收规范](data-loop-joint-acceptance.md)为准；文件接收、重复/冲突与摘要口径以[数据闭环公共交换契约](data-loop-common-contract.md)为准。本文负责平台侧快照交付、训练结果回流字段与外部交接口径。

训练快照可消费 AI 产生的标注候选和 QC finding，但必须先经过人工采纳形成正式 annotation revision，
并具备有效 QC/review 记录；AI 建议包本身、未确认或已过期结果不能作为训练准入证据。模型调用和
Profile 版本规则见[AI 标注与 QC 模型接入设计](ai-annotation-qc-design.md)。

**设计日期：2026-10-14。**

**文档版本：v1.4。**

**范围修订日期：2026-11-24。**

**主动学习关联更新日期：2026-10-15。**

> **口径修订（2026-10-15）**：明确转换参数来源与真实任务人工核验的区别，不改变训练准入或回放验证策略。本次仅修改文档，未重新运行测试。

关联文档：[物理隔离闭环方案](isolated-data-loop-design.md)、
[线上 Episode 回流设计](online-episode-feedback-design.md)、
[Orin 部署验证结果回流设计](model-deployment-design.md)、
[数据血缘追溯设计](data-lineage-design.md)、
[主动学习设计](active-learning-design.md)、
[标注数据契约](annotation-data-contract.md)、
[LeRobot 标注设计](lerobot-annotation-design.md)、[HTTP API](api.md)、
客户端与转换架构。

## 1. 目标、范围与实施边界

平台侧闭环为：
**QC/审核 → 固定数据快照 → USB 交付 →［外部训练系统执行训练与评估］→ 训练/评估结果与候选记录 USB 回流 → 平台签收、校验登记与血缘/主动学习关联**。
外部训练系统默认采用 **openpi / JAX / π0.5 LoRA**，基座标识 `pi05_base`；π0 等后续适配由外部系统决定。
训练产物的“可交付”由其检查点可加载、资料齐全并经外部人工确认；平台不据此宣称已通过真机部署验收。
候选到目标 Orin 的适配与部署验证由[模型部署验证设计](model-deployment-design.md)规定的外部系统承接，
平台只接收其验证结果并做关联，不执行部署。

```mermaid
flowchart LR
    subgraph 平台侧
        A[成功的纯遥操作示范] --> B[转换、标注、有效 QC 与人工审核]
        B --> C[冻结 episode 快照和批次隔离划分]
        C --> D[完整数据与证据校验、USB 导出]
        J[结果签收、校验登记与关联]
        K[血缘、主动学习与定向复采接口]
        J --> K
    end
    subgraph 外部训练系统
        E[离线资产检查、DR02 适配、train 归一化] --> F[训练运行与恢复]
        F --> G[固定 val 评估与候选选择]
        G --> H[固定 test 最终评估]
        H --> I[加载验证、人工确认模型候选]
    end
    D --> E
    I -->|外部导出 → 物理介质 → 人工签收| J
```

平台范围外（由外部训练系统承担）：DR02/LeRobot v3 加载器、π0.5 LoRA 配置、离线资产准备、
训练运行/恢复、固定集合评估、模型候选确认，以及模型部署执行与机器人 A/B/回滚。
平台不为这些能力登记待办、开发专用工具或新增调度；**不自动训练、不自动部署、不自动派单**。
事件标注可用于诊断与证据，不因此增加高层预测训练目标；高层子任务预测属范围外评审事项。
实验跟踪由外部系统采用本地冻结配置、状态记录、指标文件及人工登记，平台不要求 MLflow/W&B 服务。
主动学习由[独立设计](active-learning-design.md)消费原有验证报告，人工规划标注和复采；
本文不新增逐样本评分或模型运行步骤，不改变训练算法、准入和固定划分。

现有公开 API 可复用包/版本/Blob 读取、转换、标注、QC、审核、通用上传和血缘导入/查询能力；
训练选数草稿、冻结快照与导出（在线 `GET /v1/training/snapshots/{id}/export`、停机 `sp-admin export-training`）已实现。
DR02 加载器、π0.5 LoRA 配置和外部反馈的专用导入工具不在平台待开发范围；
**平台当前没有专用训练反馈、运行管理或模型候选路由**，不得宣称已实现。
外部材料经人工签收的物理介质与现有通用上传进入平台，再按现有血缘契约显式导入；
工具经公开 API 操作平台，不直接访问引擎 RocksDB，不修改 `gateway.cpp` 的协议翻译边界。

## 2. 训练准入

### 2.1 样本与证据规则

首版模仿学习仅使用**人工审核确认成功的纯遥操作示范**。数据质量与任务结果是两个维度；
“录制保存成功”“QC PASS”“任务成功”互相不能替代。按 episode 审查，不以包级平均值代替。

| 条件/场景 | 首版模仿学习准入 |
| --- | --- |
| 有效 QC PASS，当前版本人工审核通过，且满足成功、纯遥操作、指令等条件 | 可以纳入 |
| 有效 QC REVIEW，对该 QC/标注版本的相关问题已明确人工 ACCEPT，无未解决项 | 可以纳入；保留 REVIEW 与 ACCEPT 证据，不伪造 PASS |
| QC 依据过期、缺 QC 或尚未解决的审核/仲裁问题 | 阻断；重跑或完成审核后重新判断 |
| QC REJECT 或人工 REJECT_DATA | 阻断；旧 ACCEPT 不覆盖当前拒绝结论 |
| failure、partial_success、ambiguous 或结果未确认 | 不作正确动作示范，可用于独立诊断、评估或补采依据 |
| 自主执行、混合控制、发生人工接管，即使最终成功 | 不纳入首版示范集；不自动截取“看似正确”的片段 |
| 缺真实任务指令、英文版本不符合既有规范或来源不可追溯 | 阻断；禁止以示例指令补位 |
| 只有采集器固定 `result="success"`、`control_mode=1` 或 `gate=0` | 不能证明任务成功或纯遥操作，阻断到证据补齐 |
| 缺原始/派生版本、摘要、标定/profile/转换来源或采集批次 | 阻断冻结正式快照 |

控制来源证据可来自可信运行记录及操作员确认，须能覆盖整个 episode，并记录来源、确认人和时间。
声明 `teleop_only` 本身不足以推翻相冲突的接管或自主运行记录。
线上异常完整回流是诊断通道；其审核通过不等于符合本表的训练用途。
独立失败诊断集不与下文成功示范 train/val/test 名单混用。

### 2.2 QC 有效性与回放范围选择

沿用[标注数据契约](annotation-data-contract.md) §11.4、§11.6 与 §12，以及[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md) 的质检轮次与训练资格口径：
QC 绑定原始/HDF5、LeRobot、标注摘要和本体、绑定、模板、规则、提取器、profile、标定等版本。
人工审核必须对应相同被检版本与 QC 引用；不把另一标注版本的 ACCEPT 直接移用。
标注经 ADJUST/RELABEL 修改后，对新版本重新取得有效 QC 与审核依据。
本方案**不新增独立 `qc_score >= 0.8` 准入门槛**，分数不能覆盖既有三态决策和人工审核。

**回放验证不是首版训练硬门槛，这是用户确认的范围选择。**
采集侧《数据闭环-数据契约.md》《数据闭环-文件规格.md》要求回放验证后进入 `train_ready`，
本方案与该契约存在明确差异，不能声称首版训练准入已满足该契约全部要求。
在快照中保留回放状态（未执行、通过或失败及证据），不伪造“通过”；
回放发现的数据损坏、错误动作或安全问题仍按现有 QC/审核规则处理，不能借范围选择绕过已知问题。

## 3. 不可变快照、划分与证据

### 3.1 三类身份与冻结规则

| 身份 | 含义 | 变化规则 |
| --- | --- | --- |
| `snapshot_id` | 实际选中 episode、具体版本、证据和划分的冻结集合 | 数据、标注、准入依据或划分改变，生成新快照 |
| `transfer_id` | 一次 USB 交付 | 相同快照重传可有新批次，不改变快照身份 |
| `run_id` | 一次冻结训练配置下的运行 | 不同训练配置或数据产生新运行；兼容恢复沿用运行并增加 attempt |

快照必须逐项列出实际 episode；仅保存查询条件或包列表不构成快照。
平台包 ID、机器侧 `episode_id` 和 LeRobot `episode_index` 分别记录，不能互相替代。
同一源 episode 在一个快照只选择一个训练版本，防止多版本重复加权。
冻结前验证所有历史版本仍可读；冻结后不随“最新版本”变化。
后来修订标注时另建快照；发现旧数据严重问题时登记旧快照禁用及受影响运行，不改写旧内容。

以下文件名和 JSON 字段是**拟议离线交换规范**，不是现有 HTTP 请求/响应。
示例为最小字段展示，并非完整可运行数据包；重复字符的 64 位十六进制摘要仅作格式示意，
交付时必须替换为对实际字节计算的摘要，包 ID 示例使用 32 位十六进制。

### 3.2 快照与划分示例

`snapshot.json` 保存身份、成员及证据文件引用，具体来源放在逐 episode 证据中。
所有引用文件均须实际交付并列入校验清单。示例包含三批共十个 episode：

```json
{
  "schema_version": 1,
  "snapshot_id": "snapshot-dr02-20261014-001",
  "created_at": "2026-10-14T02:00:00Z",
  "created_by": "data_admin_001",
  "admission_policy": "successful_pure_teleop_v1",
  "replay_required": false,
  "episodes": [
    {"episode_id": "robot_007/batch-a/attempt-000001", "collection_batch_id": "batch-a", "source_group_id": "source-a01", "evidence_file": "evidence/a01.json"},
    {"episode_id": "robot_007/batch-a/attempt-000002", "collection_batch_id": "batch-a", "source_group_id": "source-a02", "evidence_file": "evidence/a02.json"},
    {"episode_id": "robot_007/batch-a/attempt-000003", "collection_batch_id": "batch-a", "source_group_id": "source-a03", "evidence_file": "evidence/a03.json"},
    {"episode_id": "robot_007/batch-a/attempt-000004", "collection_batch_id": "batch-a", "source_group_id": "source-a04", "evidence_file": "evidence/a04.json"},
    {"episode_id": "robot_007/batch-a/attempt-000005", "collection_batch_id": "batch-a", "source_group_id": "source-a05", "evidence_file": "evidence/a05.json"},
    {"episode_id": "robot_007/batch-a/attempt-000006", "collection_batch_id": "batch-a", "source_group_id": "source-a06", "evidence_file": "evidence/a06.json"},
    {"episode_id": "robot_007/batch-a/attempt-000007", "collection_batch_id": "batch-a", "source_group_id": "source-a07", "evidence_file": "evidence/a07.json"},
    {"episode_id": "robot_007/batch-a/attempt-000008", "collection_batch_id": "batch-a", "source_group_id": "source-a08", "evidence_file": "evidence/a08.json"},
    {"episode_id": "robot_007/batch-b/attempt-000001", "collection_batch_id": "batch-b", "source_group_id": "source-b01", "evidence_file": "evidence/b01.json"},
    {"episode_id": "robot_007/batch-c/attempt-000001", "collection_batch_id": "batch-c", "source_group_id": "source-c01", "evidence_file": "evidence/c01.json"}
  ],
  "splits_file": "splits.json",
  "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
  "instruction_file": "instructions.jsonl",
  "instruction_sha256": "6666666666666666666666666666666666666666666666666666666666666666",
  "payload_index_file": "payload-index.json",
  "payload_index_sha256": "7777777777777777777777777777777777777777777777777777777777777777"
}
```

以采集批次为隔离单位，目标按 episode 数达到 **train/val/test = 80%/10%/10%**，种子固定 **42**。
先把有共同源数据的批次合并为不可分组，再按固定算法分配；
不同版本、派生片段、重复导入及相同 HDF5 的别名必须属于同一组、同一集合。
记录算法版本及随机数实现，稳定排序后再使用种子处理选择；不做帧级随机拆分。
跨轮比较沿用已有同源组归属，新增数据不得把已经用于训练的源数据移入 test。

批次粒度可能无法精确满足目标比例，应记录实际 episode/帧/窗口数、偏差和人工复核结果，不能拆批次凑比例。
批次身份缺失，或合并后不足以形成三个非空集合时，**阻断正式训练评估与候选确认**；
仅可创建明确标为 `adapter_smoke` 的适配冒烟运行，不输出正式评估结论。

```json
{
  "schema_version": 1,
  "snapshot_id": "snapshot-dr02-20261014-001",
  "seed": 42,
  "grouping_policy": "collection_batch_and_source_union_v1",
  "split_algorithm": "batch_grouped_v1",
  "random_implementation": "to_be_locked_with_split_implementation",
  "target_episode_ratios": {"train": 0.8, "val": 0.1, "test": 0.1},
  "batch_assignment": {"batch-a": "train", "batch-b": "val", "batch-c": "test"},
  "train": [
    "robot_007/batch-a/attempt-000001", "robot_007/batch-a/attempt-000002",
    "robot_007/batch-a/attempt-000003", "robot_007/batch-a/attempt-000004",
    "robot_007/batch-a/attempt-000005", "robot_007/batch-a/attempt-000006",
    "robot_007/batch-a/attempt-000007", "robot_007/batch-a/attempt-000008"
  ],
  "val": ["robot_007/batch-b/attempt-000001"],
  "test": ["robot_007/batch-c/attempt-000001"],
  "actual_episode_counts": {"train": 8, "val": 1, "test": 1},
  "actual_frame_counts": {"train": 800, "val": 100, "test": 100},
  "actual_window_counts": {"train": 408, "val": 51, "test": 51},
  "formal_evaluation_allowed": true
}
```

算法标识与随机数实现须在快照封口前冻结并写入交付证据；占位值不能作为已完成划分的依据。
示例名单表达 8/1/1 的分组结果，假定每个 episode 100 帧，不代表已执行划分工具。
接收端以冻结名单为准，必须检查三集合互斥、并集等于快照成员、组不跨集合；种子不能替代实际名单。
正式候选报告还须说明任务/场景覆盖与样本规模局限；三集合非空不代表统计充分。

### 3.3 逐 episode 最小证据

每个 `evidence_file` 必须包含下表信息，所引用的原始记录或导出证据一并交付。

| 字段组 | 必需信息 |
| --- | --- |
| 身份与范围 | episode、机器人、采集批次、同源组、任务/场景、源帧数与时间轴摘要 |
| 原始来源 | 原始包 ID/版本/Manifest 摘要、HDF5 条目路径及内容摘要 |
| LeRobot 来源 | 派生包 ID/版本/Manifest 与数据摘要、episode_index、完整负载位置 |
| 标注 | 所选版本、annotation_digest、实际标注文件及其摘要 |
| QC | QC 包/版本/报告引用、被检摘要、规则/本体/绑定/模板/提取器/profile/标定版本及结论 |
| 审核 | review_id/seq、决策、审核人/时间、对应 QC/标注版本、问题是否全部终结 |
| 转换与采集 | 采集器版本、转换器版本、mapping 摘要、profile/标定版本、LeRobot/FFmpeg 版本 |
| 指令与控制 | 原文/英文版本及来源；任务结果、确认人/时间；控制来源与全程证据 |
| 范围选择 | 回放状态和引用；不以缺省值表示已验证 |

以下为 `evidence/a01.json` 的结构示例；其他九条也必须逐条具备同样信息，不能共享一条 ACCEPT 冒充逐样本审核。
`source_record_files` 指向未改写的 API 导出/QC 报告；摘要及版本闭包按该记录核验。

```json
{
  "schema_version": 1,
  "episode_id": "robot_007/batch-a/attempt-000001",
  "robot_id": "robot_007",
  "collection_batch_id": "batch-a",
  "source_group_id": "source-a01",
  "task_id": "pick_cup",
  "scene_id": "table_01",
  "raw": {
    "package_id": "11111111111111111111111111111111", "version": 3,
    "manifest_digest": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "hdf5_path": "episode_1.hdf5",
    "hdf5_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
  },
  "lerobot": {
    "package_id": "22222222222222222222222222222222", "version": 6,
    "manifest_digest": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
    "data_digest": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
    "episode_index": 0, "payload_root": "packages/a01-v6/",
    "frame_count": 100, "source_timestamps_file": "evidence/a01-timestamps.json"
  },
  "annotation": {
    "package_version": 6, "file": "evidence/a01-annotation.jsonl",
    "digest": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
  },
  "qc": {
    "package_id": "33333333333333333333333333333333", "version": 2,
    "report_file": "evidence/a01-qc.json", "decision": "REVIEW",
    "annotation_digest": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
  },
  "review": {
    "review_id": "44444444444444444444444444444444", "review_seq": 1,
    "decision": "ACCEPT", "reviewer_id": "reviewer_001",
    "recorded_at": "2026-10-14T01:00:00Z",
    "qc_package_id": "33333333333333333333333333333333", "qc_version": 2,
    "annotation_digest": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "unresolved_issues": []
  },
  "versions": {
    "collector": "collector-dr02-reviewed-001", "converter": "hdf5-to-lerobot-v3-reviewed-001",
    "mapping_config_digest": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
    "ontology": "event_v2.0", "binding_digest": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "template": "pick_cup_v1", "annotation_tool": "annotation-reviewed-001",
    "qc_rule": "qc_v2.0", "extractor": "fx_v1.3",
    "robot_profile": "dr02-profile-reviewed-001", "calibration": "cal-reviewed-001",
    "library_lock_file": "evidence/conversion-environment.lock"
  },
  "instruction_id": "instruction-pick-cup-001",
  "outcome": {"value": "success", "source": "operator_record", "operator_id": "operator_001", "recorded_at": "2026-10-14T00:30:00Z"},
  "control": {"mode": "teleop_only", "evidence_file": "evidence/a01-control.json", "confirmed_by": "reviewer_001", "confirmed_at": "2026-10-14T01:00:00Z"},
  "replay": {"status": "not_performed", "evidence_file": null},
  "source_record_files": ["evidence/a01-provenance.json", "evidence/a01-reviews.jsonl"]
}
```

`instructions.jsonl` 最小一行示例：

```jsonl
{"instruction_id":"instruction-pick-cup-001","task_id":"pick_cup","original":"把杯子放到托盘上。","english":"Place the cup on the tray.","source":"operator_task_record","source_record_file":"evidence/task-pick-cup.json","verified_by":"reviewer_001","verified_at":"2026-10-14T01:00:00Z"}
```

当前转换器的 task 来自转换参数，转换报告来源 `instruction_source` 标为 `task_parameters`，
并未自动核验机器侧任务记录。首版须人工核对该参数与真实任务、原文及英文版本一致，保存
任务来源、核验人员、时间和核验依据。缺少真实指令或核验依据可继续标注/QC，但阻断训练准入。
转换报告来源与标注 API 的 `instruction.source` 不同；后者仍仅接受 `annotator`、`dataset`、
`station_sidecar`，不新增 `task_parameters` 枚举。示例 `instructions.jsonl` 的 `source` 是训练
交付证据字段，不是标注 API 枚举。配套元数据/sidecar 自动传递尚未接入，
不能仅从路径名或 LeRobot 内存在 task 字符串推断指令可信。
当前 HDF5 转换每个任务处理一个 HDF5；快照可引用多个这样的派生包，
不假定存在自动合并多 HDF5 的新接口。

## 4. 数据物理交付与接收

### 4.1 导出目录与最小交付清单

```text
transfer-train-20261014-001/
├── manifest.json
├── snapshot.json
├── splits.json
├── instructions.jsonl
├── payload-index.json
├── packages/                       # 所选数据依赖的完整 LeRobot 文件
│   └── a01-v6/                     # 其余所选包依同一规则交付
│       ├── meta/
│       ├── data/
│       └── videos/
├── evidence/                       # 每个 episode 的来源、标注、QC、审核及版本证据
├── checksums.sha256
└── README.txt                      # 导出人、介质、排除项及交接说明
```

目录仅示层级，实际清单必须展开十个成员的所有依赖。
按固定包版本的 Manifest 交付所选数据需要的完整 LeRobot 元数据、表文件及三路视频，
不得只复制单独 parquet 而遗漏共享元数据或跨 episode 视频分片。
包内可因共享文件携带未选中 episode 的字节，但加载器只能读取快照允许的 episode，不能自动扩展训练名单。
不重新编号或现场重导出为“近似等价版本”；需要重打包时产生新派生版本并重新冻结。

原始 HDF5 只作为血缘锚点，**不作为训练输入，也不强制复制进训练交付介质**。
平台侧冻结/导出时确认原始版本可读，训练侧保留原始引用和证据即可；
LeRobot 及实际引用的标注/QC/审核证据在离线侧必须完整可读。

转换器可能在 LeRobot 派生包中保留 `role=raw` 的 HDF5 血缘条目。离线导出在
`raw_hdf5_included=false` 时排除这些 `.hdf5` / `.h5` 文件（大小写不敏感），
但仍检查原始引用和本地块可读；不得因此重写来源 Manifest、其摘要或冻结的证据文件。
复制文件、`payload-index.json` 与包内 `file_count` 必须使用同一选择规则，
完整保留所需的 LeRobot 元数据、数据、视频及证据。显式声明包含原始 HDF5 的
既有暂存输入仍按声明复制并校验派生包中的对应条目；该开关不自动复制整个原始包。

```json
{
  "schema_version": 1,
  "transfer_id": "transfer-train-20261014-001",
  "snapshot_id": "snapshot-dr02-20261014-001",
  "snapshot_file": "snapshot.json",
  "snapshot_sha256": "1111111111111111111111111111111111111111111111111111111111111111",
  "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
  "payload_index_file": "payload-index.json",
  "checksums_file": "checksums.sha256",
  "created_by": "data_admin_001",
  "created_at": "2026-10-14T03:00:00Z",
  "episode_count": 10,
  "raw_hdf5_included": false
}
```

`payload-index.json` 最小字段：每个数据与证据文件的相对路径、字节数、SHA-256、
所属包 ID/版本/Manifest 条目及依赖它的 episode；一个共享文件可关联多个 episode。
标注/QC/审核、源时间轴、转换锁文件、指令及控制记录等引用证据也逐项覆盖；
人工生成的证据没有平台包时，其包引用为空并登记生成来源，不伪造 Manifest 条目。
快照自身固定 splits、instructions 和 payload-index 的摘要，payload-index 再固定全部数据与证据文件摘要，
从而不允许在不变更快照的情况下替换证据。
payload-index 不包含自身、snapshot、splits、manifest、checksums 或签名，避免自引用/循环哈希。
Manifest 摘要、文件摘要和集合摘要的算法/范围分别注明，不能混用。
`checksums.sha256` 覆盖所有交付文件（含 manifest、快照及负载索引），仅排除其自身及可选签名；
根目录不能有未登记的训练输入。快照身份由 ID 与文件摘要共同校验，不能只比较名字。

### 4.2 人工接收登记

先核对介质/批次和清单，再检查实际文件集合、大小、摘要、历史版本与快照引用，
最后核对 episode 映射、划分和证据闭包。禁止用“最新版本”替换读不到的历史版本，
禁止联网补下载，禁止悄悄剔除损坏数据后继续使用原快照。
依赖缺失或不符时将该交付记为失败/待重传；若确需减少成员，平台重新生成快照与划分。
本节为**平台导出 → 物理介质/人工签收 → 外部训练系统接收校验并回执**的交接要求；
平台登记导出事实与 `transfer_id`，外部回执缺失或冲突时保留缺项，不做推测补齐。

| transfer_id | snapshot_id/摘要 | 介质编号 | 实际文件核验 | 版本/证据核验 | 划分核验 | 接收人/时间 | 结果及待重传项 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| transfer-train-20261014-001 | snapshot-dr02-20261014-001 / 实际摘要 | USB-001 | 待填 | 待填 | 待填 | 待填 | 待填 |

同快照同摘要重传登记为已有内容，关联新 transfer_id；同 ID 不同摘要登记冲突，不覆盖。
训练快照、数据副本、基座及产物由双方**人工保留管理**，记录责任人、保留位置和依赖运行。
不套用机器侧原始数据 90 天期限；清理前人工确认不破坏仍需复现的快照与模型依赖。

## 5. openpi 与 DR02 适配

### 5.1 固定依赖与当前兼容性边界

参考已核对的 [openpi 提交 215abfb217dbac7d5f1273282331b9b1866c0479](https://github.com/Physical-Intelligence/openpi/tree/215abfb217dbac7d5f1273282331b9b1866c0479)。
外部运行不得以随动 `main` 为依据；若后续升级，重新记录精确提交并完成适配检查。
还须锁定依赖/构建环境、JAX/CUDA、LeRobot/FFmpeg、tokenizer、基座文件及其摘要、
DR02 加载器、变换、LoRA 配置和训练配置版本。
该提交的依赖声明固定 LeRobot 提交 `0cf864870cf29f4738d3ade893e6fd13fbd7cdb5`，
这不构成对本平台 LeRobot v3 产物的兼容保证。

上游 ALOHA 适配是 14 维；默认加载路径按 repo 取数据，并用 fps 推导动作时间偏移。
外部训练系统须提供 DR02 快照加载适配器，接入 openpi 数据变换接口，
同时落实允许名单、源时间轴、v3 文件解码与归一化接口。
**π0.5 LoRA 的 DR02 配置和加载器由外部训练系统实现并作为交接证据提交；平台不实现、也不将其列为平台待办**；
上游其他机器人配置不能当成现成 DR02 训练配方。
上游 `scripts/train.py`、`scripts/compute_norm_stats.py` 可作为接入位置参考，
平台不提供冒充现成可运行工具的 `dr02` 命令。
本节技术参考只用于判断外部交付证据是否可比，不构成平台开发任务。

### 5.2 输入输出与动作语义

| 平台 LeRobot 输入 | DR02 适配语义 |
| --- | --- |
| `observation.images.base_0_rgb` | 主视角 RGB，映射到锁定配置的基础相机槽 |
| `observation.images.left_wrist_0_rgb` | 左腕 RGB，保留左右顺序 |
| `observation.images.right_wrist_0_rgb` | 右腕 RGB，保留左右顺序 |
| `observation.state`，16 维 | 当前关节/夹爪状态 |
| `action`，16 维 | 控制链实际发布的目标动作；须由采集器/profile 证实其含义 |
| 已核验任务指令 | 按既有原文/英文规范取冻结版本，选用字段写入配置 |

state/action 均保持 **左臂 7 + 左夹爪 1 + 右臂 7 + 右夹爪 1**：
索引 0–6、7、8–14、15；关节单位 rad，夹爪范围 0–1。
不能直接套用 ALOHA 的 14 维映射、符号翻转、夹爪转换或默认 delta-action 处理。
动作是绝对目标、增量还是其他控制语义必须在 profile/适配映射中明示；
模型输出、控制器处理前命令不能冒充实际发布动作。
不确定时阻断，不能靠数值形状相同认定兼容。

模型内部如需填充到更高维度，记录有效维索引和填充值；输出逆变换只取这 16 维，
填充维不参与实际机器人误差。冻结三路图像槽、RGB 通道、解码/缩放/裁剪、图像掩码、
状态/动作变换、有效维及逆变换配置；任何与物理语义有关的变换改变都创建新配置版本。

### 5.3 源时间轴、窗口与归一化

以下加载、窗口与归一化要求由外部训练系统的加载器和适配器执行；
平台只按冻结快照与证据格式提供输入，并核对回传声明，不实现加载器。
加载器按固定包与 `episode_index` 读取允许名单，校验帧数、维度、单位、有限值、图像匹配和源时间戳。
构造窗口依据**源帧顺序及对应时间戳**，禁止按 fps 重建时间轴，禁止跨 episode 拼接。
观测第 i 帧对应动作窗口 `action[i:i+50]`，默认 horizon 为 **50 个源帧**；
采集 profile 必须确认该对齐语义，不通过默认一帧偏移“修正”。
不规则采样保留真实时间间隔并在报告列出，不声称 50 帧恒等于固定秒数。

N 帧 episode 的完整窗口数为 `max(N - 50 + 1, 0)`；不足完整窗口的尾部全部排除并计数，
不重复最后动作、不以零动作补足。100 帧示例产生 51 个窗口、排除 49 个尾部起点；
不足 50 帧的 episode 不产生训练窗口，登记原因。
短 episode 保留在原快照并报告有效窗口为零，不偷偷补入新成员；
若任一集合没有有效窗口，阻断正式评估，需补采/调整后创建新快照。
事件区间映射使用真实源时间戳与既有边界规范，不能改变时间轴或跨分组派生。

只用 **train 名单内**的有效 16 维状态和动作计算归一化统计量，
统计采样范围、窗口重复计数策略、quantile/标准化方式等均写入算法配置。
同一算法/掩码/变换用于 train、val、test 和后续推理；val/test 不能参与拟合。
统计文件绑定 snapshot/splits、实际训练名单、adapter/transform 摘要、算法版本及自身摘要，
并作为训练运行和候选交付的必需资产；不默认调用会扫描整个 repo 的统计脚本。

## 6. 外部离线准备与运行管理要求

### 6.1 离线前置检查与配置示例

以下为**外部训练系统**的离线准备要求，平台不执行、也不为其开发准备工具。
外部系统在隔离训练侧核对本地源代码、依赖、基座、tokenizer、数据、归一化与映射配置，
记录可加载性及硬件清单。**禁用在线实验跟踪及自动下载**，不依赖在线 W&B、远端权重 URI 或远端数据集。
缺离线资产直接记为准备失败并安排独立 USB 交付，不回退下载。
日志/指标/检查点输出到本地固定运行目录。

以下 `run-config.json` 是**外部准备阶段草稿**，空值须由外部操作员核验填写后才能冻结启动；
不是当前可运行的 openpi 原生配置，也不承诺显存、GPU 型号、batch size 或训练时长。
外部适配器须把它与完整解析后的 openpi/LoRA/优化器配置关联并一并冻结，不能只锁包装层字段。

```json
{
  "schema_version": 1,
  "run_id": "run-dr02-20261014-001",
  "purpose": "formal_training",
  "parent_run_id": null,
  "snapshot_id": "snapshot-dr02-20261014-001",
  "snapshot_sha256": "1111111111111111111111111111111111111111111111111111111111111111",
  "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
  "openpi_commit": "215abfb217dbac7d5f1273282331b9b1866c0479",
  "framework": "jax",
  "model_family": "pi0.5",
  "finetune_method": "lora",
  "base_model": {"id": "pi05_base", "local_root": "assets/pi05_base/", "inventory_file": "assets/base-files.json"},
  "environment_lock_file": "assets/environment.lock",
  "tokenizer_inventory_file": "assets/tokenizer-files.json",
  "adapter": {"id": "dr02_snapshot_v1", "source_commit": null, "mapping_file": "config/dr02-mapping.json", "resolved_openpi_config_file": "config/openpi-resolved.json"},
  "normalization_file": "assets/norm_stats.json",
  "action_horizon": 50,
  "effective_action_indices": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15],
  "instruction_field": "english",
  "seed": 42,
  "resources": {"hardware_inventory_file": "assets/hardware.json", "gpu_devices": null, "batch_size": null, "train_steps": null},
  "offline": {"online_tracking": false, "auto_download": false},
  "evaluation_config_file": "config/evaluation.json",
  "freeze": {"status": "draft", "frozen_by": null, "frozen_at": null}
}
```

冻结时须填齐 source commit、资源参数和 freeze 信息，配置摘要在独立运行记录保存，
不对包含自身摘要的文件进行自引用哈希；`run-record.json` 保存完整冻结配置的摘要，
后续状态事件不改写已冻结配置。
完整配置还包含 LoRA rank/target/freeze filter、优化器与学习率计划、batch/步数、
检查点间隔、随机性、数据顺序、图像处理和评估参数，不能依赖未记录的运行时默认值。
启动前做加载/映射/单窗口及本地检查点读写冒烟验证，通过后才允许正式运行；
冒烟结果不是模型性能结论，适配代码由外部训练系统负责，平台不跟踪其开发状态。

### 6.2 状态、恢复与运行目录

以下运行记录与目录是**外部训练系统须回传的交接证据格式**；平台只做文件接收、摘要核对和关联，不管理运行。
运行记录采用追加事件和单独状态汇总，至少包括 `preparing / running / succeeded / failed / cancelled`。
评估另记 `pending / running / completed / failed`，交付确认另记 `pending / approved / rejected`。
训练 succeeded 不自动推进评估或批准交付；失败/取消也必须生成反馈，平台不据此自动重试或派单。

```text
runs/run-dr02-20261014-001/
├── run-config.json                 # 冻结配置
├── run-record.json                 # 外部配置摘要、运行/评估/确认状态
├── config/                         # 解析后 openpi、LoRA、DR02、评估配置
├── assets/                         # norm_stats、离线依赖/基座/tokenizer 清单
├── events.jsonl                    # 准备、启动、中断、恢复和人工决策
├── data-usage.json                 # 实际 episode/窗口与排除原因
├── attempts/attempt-001/           # 日志与原生 JAX/openpi 检查点目录
├── evaluation/                     # val 选择记录、最终 test 和基座对照
└── experiment_results.json
```

恢复必须引用同一 snapshot/splits、完整训练配置、适配器、基座、统计量及兼容的原生检查点。
校验参数树/LoRA、优化器状态、随机状态和训练步数能否恢复，记录恢复点和 attempt。
不把只有推理参数的检查点宣称为可精确续训；不满足恢复条件时另建运行并记录初始化来源。
改变数据、配置或环境产生新 `run_id` 和 `parent_run_id`，不能覆盖旧日志、检查点或评估结果。
磁盘不足、损坏检查点及中断记为失败/取消原因，由人工决定重试，不自动放宽数据条件。

## 7. 固定数据集评估与候选确认（外部系统责任）

### 7.1 评估协议与选择

评估由外部训练系统执行；平台不重算指标，只核对回传报告的身份、名单、摘要和缺口。
外部系统在训练前冻结 evaluation 配置：snapshot/splits、全部 val/test 有效窗口名单、评估种子（默认 42）、
模型采样设置、动作 horizon、解码/变换及统计量摘要、指标算法与聚合口径。
为随机动作采样固定同一 seed/采样次数，跨模型使用相同输入与配置。
逐窗口只评价实际 16 维输出；所有误差先按相同逆变换还原到 DR02 语义。

| 指标 | 定义与汇总 |
| --- | --- |
| 归一化动作 MAE | 预测与目标经同一 train 统计量归一化后，在有效 16 维、50 帧内取绝对误差均值；不含填充维 |
| 关节 MAE（rad） | 还原后在索引 0–6、8–14 的平均绝对误差，另列左右臂/各关节 |
| 夹爪 MAE（0–1） | 还原后索引 7、15 的平均绝对误差，另列左右夹爪 |

先每窗口平均，再在 episode 内平均，最后按 episode 等权汇总；
报告任务/场景分层、episode/有效窗口数及排除数，防止长 episode 仅因窗口更多主导结论。
重叠窗口不是独立任务尝试，不能用窗口数作为真机成功率分母。
检查点按 **val 归一化动作 MAE 最小**选择，数值相同选择训练步数较早者；
非有限值、缺窗口或不可加载的检查点不参与选择并报告。

候选选择后才对固定 test 做最终评估，**test 不用于调参或选检查点**。
同时评估 `pi05_base` 加相同 DR02 映射、相同统计量/采样协议，记录基础模型与微调模型差异。
基座也必须通过相同接口加载检查；适配失败不能省略对照并宣称评估完整。
反复参考 test 调整方案后必须标明评估集已被使用，另建独立留出集才能声称新的未见测试结果。

不设未经实测的通用误差阈值；人工记录改善/退化、数据覆盖限制及是否需要补采。
离线动作误差**不是机器人任务成功率**，也不是碰撞、安全或部署可靠性验收。
如观察线上成功率，使用线上全部尝试摘要、单列未确认结果，另行说明分母，不能混入本评估指标。
分任务×场景报告固定 task_id/scene_id 及其字典/人工映射版本、被评模型/检查点、
配置/名单/数据摘要、原始指标定义和 episode/窗口/排除数；不自动从视频推断情境。
val 与独立 test 分别标明用途。主动学习只消费可规划的 validation/diagnostic 报告，
独立 test 不参与常规薄弱项选择、标注或复采规划；val 用于迭代后须保留其参与过决策的事实。

### 7.2 模型候选与产物交付

训练成功、评估完成、人工确认交付由外部系统分别留痕。外部人工确认需记录负责人、时间、理由、
已知局限及候选标识；未获确认的检查点不能标记为可交付候选。
人工批准不受“指标看起来更低”自动替代；交付后部署执行由外部 Orin 系统承接，真机验收另行设计。
本地发布与服务生命周期按[Orin 部署验证设计](model-deployment-design.md)定义的外部要求；
真机任务/运动验收仍由外部控制与评测项目负责。

训练产物接收链固定为：**外部导出 → 物理介质/人工签收 → 平台校验登记与结果关联**。
平台不生成候选、不批准候选、不部署；签收缺失、摘要不符或引用冲突时保留失败/缺项，不自动补齐。

| 必需产物 | 检查内容 |
| --- | --- |
| 锁定 openpi 可加载的原生检查点 | 保持 JAX/openpi 原生目录及参数结构；在锁定环境中实际恢复加载验证，不用通用 `.pth` 占位 |
| 基座与 LoRA | pi05_base 精确清单/摘要、LoRA 配置/目标层/冻结规则；明确检查点含完整参数还是需额外基座 |
| 归一化与输入输出映射 | train 统计量、三相机/16 维/单位/有效维、正逆变换、指令选用字段 |
| 环境与配置 | openpi/adapter 提交、依赖锁、tokenizer、解析后的训练与评估配置 |
| 数据与报告 | snapshot/splits 摘要、实际使用/排除项、val 选择、最终 test、基座对照与分任务/场景报告 |
| 交付与完整性 | candidate_id、人工确认记录、文件清单/大小/SHA-256、独立加载验证记录 |

LoRA 交付须声明恢复方式；若原生检查点依赖基座、tokenizer 或外部配置，必须交付这些资产，
或核验接收侧已有相同摘要并在交付清单登记依赖位置。
不能仅交付 LoRA 权重、遗漏统计量后声称可复现推理。
检查点目录名与内部布局以锁定 openpi 实际保存结果为准，示例不承诺固定后缀或合并格式。
以上均为外部系统交付证据要求，不是平台开发任务。

### 7.3 模型候选到 Orin 部署版本的交付边界

外部训练系统交付的是人工已批准的 candidate_id 及 JAX/openpi 原生检查点、统计量、映射和来源。
这些产物不能仅凭在训练服务器加载成功就认定能在 Jetson AGX Orin 运行；
推理后端适配、检查点格式转换和性能优化由外部项目负责，不能由部署工具临时猜测转换。

外部项目须提供目标 ARM64/JetPack/L4T/CUDA/Python 组合下可加载的实际模型、完整离线依赖、
推理启动/无动作自检/就绪探测接口及目标机验证记录，再按[部署发布单元](model-deployment-design.md#2-不可变发布版本与身份)
绑定为不可变 release/runtime。归一化、三路 RGB 和 DR02 16 维正逆映射保持训练时的精确版本；
改变物理语义时不能继续沿用原验证结论。

部署版本保留 candidate_id → run_id → snapshot_id → 原生检查点索引摘要，
另记转换后的模型文件索引摘要、运行环境和配置；二者不能使用同一个“模型摘要”字段混淆。
原始训练检查点继续按训练产物保留，不因生成部署版本被覆盖或删除。
只有实际已批准的候选可进入外部发布流程，§8 中 delivery_status=pending 的示例不满足此条件。

发布/安装/切换/回滚和历史查询由外部 Orin 系统在本地执行，使用原生版本化环境与 systemd；
平台不实现这些操作。平台只保存外部导出的部署验证记录和文件，不新增模型注册、发布页面或远程部署接口。
平台侧集中血缘登记和查询按[血缘设计](data-lineage-design.md)的现有契约承接，不表示新增部署控制能力。

## 8. 实验反馈与下一轮闭环

### 8.1 反馈目录与最小字段

以下目录与字段是**外部训练系统回传实验反馈的交接证据格式**，不是平台已有工具或路由。
回传责任链固定为：**外部导出 → 物理介质/人工签收 → 平台校验登记（现有通用上传保存文件，
再按现有血缘契约显式导入并关联结果）**。平台不做专用反馈解析，也不自动把结果转为候选或训练任务。

```text
feedback-train-20261014-001/
├── manifest.json                   # 独立反馈 transfer_id、run_id、文件清单引用
├── experiment_results.json
├── run-config.json
├── run-record.json
├── data-usage.json                 # 实际名单、集合、窗口数、排除项及原因
├── evaluation/                     # 固定配置、名单、指标与基座对照
├── candidate/                      # 批准后可选携带；含完整产物/依赖清单
├── checksums.sha256
└── README.txt
```

候选较大时可独立摆渡，反馈注明产物批次/摘要与保留位置；
不能因尚未摆渡检查点而阻塞失败日志或实验反馈。
反馈必须关联快照、运行、冻结配置、检查点及评估集合，不能只写一个模型昵称。
以下为**训练成功但尚未批准交付**的结构示例；指标仅演示口径，非实测性能。
这里的配置摘要表示草稿补齐并冻结后的文件，不是上文草稿文件的真实摘要。

```json
{
  "schema_version": 1,
  "transfer_id": "feedback-train-20261014-001",
  "run_id": "run-dr02-20261014-001",
  "snapshot_id": "snapshot-dr02-20261014-001",
  "snapshot_sha256": "1111111111111111111111111111111111111111111111111111111111111111",
  "splits_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
  "frozen_config_sha256": "3333333333333333333333333333333333333333333333333333333333333333",
  "training_status": "succeeded",
  "evaluation_status": "completed",
  "delivery_status": "pending",
  "data_usage_file": "data-usage.json",
  "exclusions_file": "evaluation/exclusions.json",
  "selected_checkpoint": {"step": 1000, "inventory_file": "evaluation/checkpoint-files.json", "inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444"},
  "evaluation_config_sha256": "5555555555555555555555555555555555555555555555555555555555555555",
  "evaluation_lists_file": "evaluation/window-lists.json",
  "selection": {"dataset": "val", "metric": "normalized_action_mae", "tie_breaker": "earlier_step", "history_file": "evaluation/val-checkpoints.json"},
  "metrics": {
    "aggregation": "window_mean_then_episode_mean_then_equal_episode_mean",
    "val": {"episodes": 1, "windows": 51, "normalized_action_mae": 0.12, "joint_mae_rad": 0.04, "gripper_mae": 0.03},
    "test": {"episodes": 1, "windows": 51, "normalized_action_mae": 0.13, "joint_mae_rad": 0.05, "gripper_mae": 0.04}
  },
  "base_comparison_file": "evaluation/pi05-base-comparison.json",
  "metrics_by_task_scene_file": "evaluation/by-task-scene.json",
  "checkpoint_load_check_file": "evaluation/checkpoint-load.json",
  "failure_reason": null,
  "candidate_id": null,
  "human_approval": null
}
```

示例假定十个 episode 均为 100 帧：train 8×51=408 个不同窗口，val/test 各 51，
每个 episode 排除 49 个不完整尾部起点。`data-usage.json` 逐项枚举十个实际 episode、
集合、有效窗口起点/数量、尾部排除数和原因；还要记录训练抽样次数与实际消费的 batch/步数。
“不同窗口数”与多轮抽样暴露次数分别统计，训练步骤不能被当成不同数据数量。
所有被排除的成员/帧/窗口均有原因，即使为空也显式记录空列表。
数据/窗口不符合快照时运行失败，不通过反馈悄悄承认额外数据为训练成员。

训练端记录字段、生产时机和缺失处理见[血缘字段契约](data-lineage-design.md#44-训练端)。
快照成员、实际 train 消费、val/test 使用和排除项分别登记；仅预取/扫描不能作为完成训练的依据。
检查点精确追溯还需固定 attempt、through_step 及截止该点的累计 data_usage_ref，恢复时串联继承来源。
运行结束的使用清单不能直接倒推给早期检查点；记录不足时只显示运行级关联及覆盖缺口。
这些是外部训练系统的补充交付要求，不声称平台已有消费跟踪，也不改变本文准入、划分和评估策略。

血缘首版按[实施规格 §9.2](data-lineage-design.md#92-隔离侧的最低记录)允许先回传
run-record、checkpoint及release记录和固定文件清单，不要求同时改造训练框架消费跟踪，也不要求返回全部权重。
此时只能追到声明的交付数据，实际消费为unknown；后补80条使用记录只能确认列出的80条，不能断言其它成员未用。
这是血缘来源登记的最低门槛；本训练方案对完整实验验收、准入、划分、评估和依赖交付的要求继续独立执行。

### 8.2 回流登记与改进路径

反馈经 USB 校验后由人工登记，关联 snapshot/run/config/checkpoint/评估与交付确认，
同运行同内容重复交付引用既有记录，不覆盖旧评估；冲突逐项处理。
平台通过现有公开 API（通用上传）保存可存文件，并按现有血缘导入/查询契约登记引用；
平台不建设专用实验跟踪、模型注册或反馈路由，也不宣称这些能力已实现。
按[血缘设计](data-lineage-design.md)现有能力登记固定反馈证据，提供反向来源和正向影响查询；
外部反馈只是生产端声明，平台另列文件校验与关联一致性结果。未批准记录不自动形成候选，影响清单由人工处置。
训练失败、加载失败、数据排除和评估退化都保留原因，形成修标或补采事项；失败与缺失不因回流被清洗。

分组反馈由训练/验证端产生，主动学习负责消费与规划，字段及摘要索引见
[验证反馈契约](active-learning-design.md#2-验证反馈契约)。可提供独立 evaluation-feedback.json 引用
metrics_by_task_scene_file、固定名单/配置及模型证据，不复制成另一套实验事实。
混合 val/test 文件须先区分用途，仅 val/允许的诊断结果用于规划；总体分数不能替代场景级依据。
不必产生置信度、逐条数据价值或模型新评分，不用场景占比判定数据充足。

主动学习计划关联 plan_id/revision、报告及选择理由，解释下一轮数据选择意图；
确认计划不创建快照、不自动加入训练、不自动派单或改变采样权重。新数据仍逐项准入、按批次/同源隔离后冻结。
实际消费缺失为 unknown，不能当成未用；仅快照包含不表示本模型或检查点已训练。
反馈批准状态独立保留，报告或计划被确认不把尚未批准的检查点变成模型候选。

线上异常回流 → 转换/标注/QC/审核 → 诊断任务或场景缺口 → **补采新的成功纯遥操作示范**
→ 重新准入与冻结快照 → 下一运行。异常自主/接管轨迹不会因已经审核就自动成为 BC 目标。
新的成功人工示范是采集任务交付，不属于“成功线上 episode 仅回流摘要”策略下自动提取的原始数据；
需要完整示范时按采集流程明确交付，不假设服务器已有这些原始文件。

### 8.3 回流接收的最小身份与分组校验

平台只做接收映射、摘要核对与关联，不重算训练或评估。回传批次至少固定以下身份/版本/摘要，并按组做一致性校验；
缺失或冲突逐项保留为缺口或 `CONFLICT`，不推断补齐，也不自动触发下一轮训练。

| 组 | 必需固定项 | 组内校验 |
| --- | --- | --- |
| 回传批次组 | `transfer_id`、创建人/时间、文件清单（path/size/sha256）、manifest/checksums | 实际文件集合、大小与摘要一致；根目录无未登记文件 |
| 数据组 | `snapshot_id`、snapshot_sha256、splits_sha256、evidence/payload-index 摘要、准入策略版本 | 快照 ID 与摘要共同校验；三集合互斥且并集等于快照成员 |
| 运行组 | `run_id`、`parent_run_id`、`attempt_id`、frozen_config_sha256、openpi/adapter 提交、environment lock、base/tokenizer/normalization 摘要 | 恢复 attempt 必须引用同快照/配置/适配器；数据、配置或环境变化产生新 `run_id` |
| 评估组 | evaluation_config_sha256、evaluation_lists_file 摘要、被评检查点引用、val 选择记录、最终 test 与基座对照报告摘要 | val 与 test 用途分离；指标口径/聚合一致；test 未被用于选择 |
| 候选组 | `candidate_id`、checkpoint inventory_sha256、文件清单摘要、人工确认记录（负责人/时间/理由/局限） | 只有已人工确认的候选可关联；未确认保持 pending，不自动成为候选 |
| 数据使用组 | data_usage_file、exclusions_file、through_step/attempt 引用 | 枚举成员与排除数可与快照/评估名单对账；缺失标 unknown，不当作未用 |

同一身份同内容重复交付幂等；同身份异内容登记冲突。失败、取消、缺文件、缺摘要、未知实际消费均保留，
不能通过重新打包或覆盖旧记录消除。接收责任与重复/冲突规则沿用[公共交换契约 §4](data-loop-common-contract.md#4-接收重复冲突与修订)。

## 9. 人工执行 SOP

以下是外部训练与平台交付的人工流程规范，作为**交接证据要求**；平台不执行步骤 5–9，
不将其列为平台开发待办。步骤 1–4 与 10–11 的平台侧动作使用现有公开 API 和人工签收。

| 步骤 | 责任方 | 操作与产出 | 阻断条件 |
| --- | --- | --- | --- |
| 1. 准入 | 平台数据审核人员 | 核对成功/纯遥操作/指令、有效 QC 与对应人工审核，登记排除项 | 缺证据、过期或未解决审核 |
| 2. 冻结 | 平台数据管理员 | 经公开 API 获取固定版本及证据，枚举 episode，分批次划分并复核，生成快照 | 历史版本不可读、组冲突、三个集合不足 |
| 3. 导出 | 平台数据管理员 | 复制所选数据依赖的完整 LeRobot 文件及证据，生成真实文件清单和摘要 | 缺文件或摘要不符 |
| 4. 摆渡接收 | 平台交接人/外部训练接收人 | 记录介质/transfer/snapshot，外部逐项校验并回执；平台登记导出事实 | 冲突/损坏/依赖不全，不联网补齐 |
| 5. 适配准备 | 外部训练操作员 | 锁定本地资产，核对 DR02/时间轴/名单，完成加载与窗口冒烟，只用 train 计算统计 | 适配失败、维度/格式/时间语义不符 |
| 6. 配置冻结 | 外部训练操作员 | 填实际 GPU、batch、步数及完整 openpi/LoRA/评估配置，外部登记摘要 | 草稿空值、资产未核验 |
| 7. 执行 | 外部训练操作员 | 人工启动，记录状态/attempt、实际消费数据、日志和原生检查点 | 中断/资源失败按状态处理，不覆盖结果 |
| 8. 评估 | 外部训练评估人员 | 固定 val 选择候选，test 最终评估，完成基座对照和检查点加载验证 | 空有效集合、指标缺失、检查点无法加载 |
| 9. 确认 | 外部模型负责人 | 审阅报告及局限，确认/拒绝交付，生成候选清单与依赖摘要 | 无人工记录不交付，不执行部署 |
| 10. 结果回流 | 外部导出人/平台交接人 | 成功/失败结果均经外部导出、物理介质和人工签收返回；注明关联来源与保留位置 | 血缘缺失、反馈冲突待处理 |
| 11. 平台签收登记 | 平台数据管理员 | 核对介质/摘要/引用闭包，经现有通用上传保存，按血缘契约导入并关联；缺项登记 | 摘要不符、同身份异内容、依赖缺失 |

平台不对失败结果自动重试、不自动训练、不自动部署、不自动派单；人工决定修标、补采或下一轮。

## 10. 后续验收与实施状态

训练快照交付套用联合验收规范 §14.3；训练运行和候选绑定使用 §14.4 模板，但由外部训练系统执行并作为交接证据，
平台只做接收校验与关联。快照场景使用 `JA-SNAPSHOT-001` 至 `JA-SNAPSHOT-004`；
训练运行未形成真实证据时，外部记录保持 `MANUAL_OFFLINE`，平台不代填。

### 10.1 后续实施验收场景

下表区分平台接收/快照校验与外部系统端侧验收；外部场景是**交接证据要求**，不是本平台待办。
本阶段不运行训练或相关工具测试。

| 场景 | 执行/证据方 | 预期结果 |
| --- | --- | --- |
| QC 依据过期 | 平台准入 | 阻断；不移用旧 ACCEPT，重跑后再冻结 |
| 有效 REVIEW 已对应 ACCEPT | 平台准入 | 满足其他准入条件时可入选，保留原始 REVIEW 和审核引用 |
| REJECT/REJECT_DATA 或审核未终结 | 平台准入 | 阻断，分数和历史通过不能覆盖 |
| 缺指令或用示例指令填充 | 平台准入 | 阻断并登记真实指令待核验 |
| 固定 control_mode、正常保存的 result | 平台准入 | 不作为全程纯遥操作/任务成功证据 |
| 同批次、同源不同版本或派生片段跨集合 | 平台快照 | 拒绝划分，不做帧随机拆分 |
| 批次缺失/分组不足/某集合无有效窗口 | 平台快照/外部训练 | 阻断正式评估，只可独立适配冒烟 |
| 共享 LeRobot 文件携带未选中 episode | 外部训练加载器 | 允许携带依赖字节，加载器禁止读取未选中数据 |
| 归一化扫描 val/test 或整个 repo | 外部训练 | 校验失败，废弃统计量，用 train 重算并另行记录 |
| 基座/tokenizer/依赖缺失 | 外部训练 | 准备失败，禁用自动联网下载 |
| LeRobot v3 不兼容、动作维度/单位/相机错误 | 外部训练 | 阻断适配，不套用 ALOHA 配方 |
| 源时间轴改变、按 fps 重建或动作跨 episode | 外部训练 | 验收失败；100 帧只能产生 51 个完整 50 帧窗口 |
| 文件损坏、缺失或历史版本不可读 | 双方交接 | 交付失败/重传，不替换成最新版本 |
| 训练中断或恢复配置不一致 | 外部训练 | 同条件兼容检查点增加 attempt；配置变化建新运行 |
| 冻结后标注变化 | 平台快照 | 历史快照不变，新版本重新准入并创建新快照 |
| 候选检查点不可加载或缺统计量/映射/基座依赖 | 外部训练/平台接收 | 不能交付模型候选；回传记录保留缺项 |
| 使用 test 调参/选检查点 | 外部训练 | 不认可为独立测试结果，需新留出集 |
| 无法追溯实际消费数据或实验来源 | 外部训练/平台接收 | 完整训练运行/反馈不通过验收，保留问题记录；血缘仍可登记已知来源并显示消费 unknown |
| 训练成功、评估完成但未人工确认 | 外部训练/平台接收 | delivery 保持 pending，不自动部署 |

### 10.2 实施状态

| 项目 | 当前状态 | 后续工作 |
| --- | --- | --- |
| 包不可变版本、公开读取/上传、HDF5→LeRobot、标注/QC/审核 | 可复用现有能力 | 按实际版本核对能力与来源 |
| 在线准入、选数草稿、固定快照、分组划分、证据包与停机导出衔接 | 已实现（本轮） | 真实数据准确性、跨机部署和训练侧消费另行验收 |
| 训练快照在线导出与 `sp-admin export-training` | 已实现 | 与实际签收批次核对文件清单和摘要 |
| 通用上传/读取、血缘导入/查询 | 可复用现有公开 API 与 cv=11 契约 | 按血缘实施状态核对验收边界，不宣称新增专用路由 |
| 训练执行、DR02/LeRobot 加载器、π0.5 LoRA、离线资产、运行/恢复、评估、人工候选确认 | **平台范围外，由外部训练系统承担**；平台不登记待办 | 平台只接收其结果记录、摘要与缺项，并做关联 |
| 训练结果回流登记 | 通过现有通用上传 + 现有血缘导入/查询人工完成；**无专用反馈/候选路由** | 接收校验、缺口/冲突展示；不自动训练或派单 |
| 主动学习数据规划 | 独立设计已定义、未实现（平台接口） | 消费现有验证报告，按[主动学习设计](active-learning-design.md)实施 |
| 模型部署执行、自动调度、高层子任务预测 | 平台范围外 | 部署由外部 Orin 系统承接；自动调度/高层预测另行评审 |

本轮已在平台实现在线准入、选数、固定清单、快照导出衔接、通用上传与血缘导入/查询；
训练执行、候选确认和模型部署由外部物理隔离系统承担，平台未启动训练、模型发布或部署。
真实数据规则准确性、跨机交付和外部消费仍需现场验收。
