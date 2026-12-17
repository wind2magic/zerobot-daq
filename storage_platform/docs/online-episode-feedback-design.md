# 线上异常 Episode 完整回流设计

**方案性质：架构设计与流程规范。**

**已提供离线事实适配、打包、接收与诊断报告。录制器与实际运行会话仍由机器人端提供事实。**

线上运行身份、反馈修订、主动学习交接和下一轮采集的跨阶段规则以[数据闭环联合验收规范](data-loop-joint-acceptance.md)为准；本文负责反馈文件和人工回流 SOP。

**设计日期：2026-10-14。**

**文档版本：v1.3。**

**主动学习关联更新日期：2026-10-15。**

**适用场景：物理隔离环境，通过 USB/移动硬盘人工摆渡。**

关联文档：[物理隔离闭环方案](isolated-data-loop-design.md)、
[训练流水线设计](training-pipeline-design.md)、
[Orin 本地模型部署设计](model-deployment-design.md)、
[数据血缘追溯设计](data-lineage-design.md)、
[主动学习设计](active-learning-design.md)、
[标注数据契约](annotation-data-contract.md)、
[LeRobot 标注设计](lerobot-annotation-design.md)、[HTTP API](api.md)。

## 1. 已确定的策略与边界

采用**异常样本完整回流、成功样本摘要回流**。异常 episode 直接进入摆渡批次，
不采用“先回流关键帧，再等平台生成完整数据请求”的两阶段流程。
这不是所有 episode 的原始数据全量回流：成功且无异常的原始数据暂留机器侧。

- 机器人侧正常保存的原始数据默认保留 **90 天**，从采集结束时间计算，可配置。
  平台入库确认不提前触发本地删除；不能以复制到 USB 代替平台入库确认。
- 任务结果由**操作员标记**，现有系统异常事件辅助；严重异常优先进入最近一次摆渡。
- 仅回流正常完成保存的完整 HDF5。未正常保存的尝试只回流摘要和异常日志，
  不回流、恢复或拼接临时文件，不承诺这些尝试具备完整轨迹。
- 第一版采用完整性校验与**人工接收登记**，不开发自动回执、自动重传或自动清理工具。
- 回流不自动触发训练；首版准入见[训练流水线设计 §2](training-pipeline-design.md#2-训练准入)。
  异常轨迹经转换、标注、QC 和人工审核后用于诊断/评估及补采依据，
  再补采新的成功纯遥操作示范并重新准入、冻结快照；失败、自主和接管轨迹不自动加入模仿学习。
  成功或高置信度也不能代替质量审核。

训练执行/评估/候选、Orin 本地部署及任务效果验证由其他物理隔离平台完成；本平台只在人工摆渡后接收、校验、登记并保留回流/血缘引用，不运行训练、不执行部署或验证。

服务器容量充足是当前前提，摆渡介质容量和复制耗时仍按实际数据量安排。
容量不足时分批交付并登记未交付项，不默默丢弃异常数据。
原始数据到期仍未交付的异常项由人工决定延期或清理，登记原因、经办人和时间。
异常日志与配套元数据至少覆盖对应数据的保留期；未保存尝试的保留起点是尝试结束时间。

## 2. 结果标记与回流规则

任务结果沿用现有词表 `success / partial_success / failure / ambiguous`。
操作员记录结果、失败原因、标记者和标记时间；未确认结果用 `ambiguous`，
不能将“没有报错”或“录制正常结束”解释为任务成功。

异常包括操作员标记的失败/部分成功，以及人工接管、急停、碰撞、超时、
传感器或同步异常等**已实际记录**的事件。事件记录来源和发生时间；
操作员标记严重程度，明确的碰撞/急停事件优先处理。
不从固定字段推断没有记录的事件，也不要求本阶段新增异常检测算法。

| 情况 | 回流内容 | 处理方式 |
| --- | --- | --- |
| 已正常保存，严重异常 | 完整 HDF5、配套元数据、相关异常日志 | 最近一次摆渡优先处理 |
| 已正常保存，普通异常 | 完整 HDF5、配套元数据、相关异常日志 | 常规批次直接回流 |
| 成功且无异常 | 轻量摘要 | 原始 HDF5 暂留机器侧 |
| 成功但发生人工接管等异常 | 完整 HDF5、配套元数据、相关异常日志 | 仍按异常处理，保留成功结果 |
| 未正常保存 | 轻量摘要、异常日志 | 原始数据标记为不可用，不送入转换或训练 |
| 结果未确认且无异常事件 | 轻量摘要 | 待操作员确认后决定完整回流 |
| 结果未确认但已有异常事件，且已保存 | 完整 HDF5、配套元数据、相关异常日志 | 不等待任务结果确认；保留 `ambiguous` |

严重程度只决定交付优先级，不改变任务结果、是否保存或数据质量。
模型置信度不是第一版必需字段，也不是单独筛选依据。
后续使用不确定性/OOD 指标时，须说明模型、计算方法和校准版本；不沿用通用的
`avg_confidence < 0.6` 等未经验证阈值，不用 episode 平均值掩盖短时异常。

## 3. 机器侧信息与稳定标识

### 3.1 事实来源

图像、状态、动作、源时间戳和采集配置沿用机器侧真实记录，不由平台重建或猜测。
当前采集器事实以 `~/yc/deep-robotics-teleoperate` 的
`src/dr02_pro/state_machine/src/recording_manager.cpp` 为依据，部署时还须核对实际版本：

- 正常保存的 `episode_N.hdf5` 写入 `result="success"`，只表示录制正常结束；
  保留为 `result_raw`，不能作为线上任务结果真值。
- 当前 `observations/control_mode` 固定写 1、`gate` 固定写 0，不能据此判断模型控制、
  接管或释放；线上控制来源应来自运行程序或操作员记录。
- 当前中止路径会删除临时文件；按本策略仅保留异常日志，不新增临时文件恢复流程。
- 机器人身份、模型版本、任务和操作员结果等缺失项在机器侧用配套元数据补齐。

原始 HDF5 不因补填任务结果而被改写。操作员结果与系统事件分别记录来源；
后续平台审核修正通过标注/审核版本留痕，不覆盖原始采集事实。

### 3.2 标识与最小元数据

`episode_id` 是一次录制尝试的稳定标识，正常保存与未保存尝试均有标识。
由机器人身份、稳定采集批次标识和该批次内**不复用的录制尝试编号**组成；
例如 `robot_007/batch-20261014-001/attempt-000003`。
批次标识在机器侧生成并保存，不因重新导出或更换摆渡批次而改变。
尝试编号与 HDF5 文件名中的本地编号分别记录，避免中止后文件编号复用造成身份冲突。
这些补充记录是后续实施要求，不能假定当前采集器已经具备。

| 字段 | 含义与来源 |
| --- | --- |
| `schema_version` | 本配套元数据格式版本，第一版为 1；不是 HDF5 schema 版本 |
| `episode_id`、`robot_id`、`collection_batch_id`、`attempt_index` | 机器侧稳定身份；`attempt_index` 批次内不复用 |
| `original_filename` | 原始 HDF5 文件名；未保存时可为空，不用它充当全局 ID |
| `started_at`、`ended_at` | 采集开始/结束时间，带时区；导出时间另记，不使用文件修改时间替代 |
| `recording_status` | `saved / not_saved`，与任务结果独立 |
| `task`、`scene` | 实际任务指令和场景；缺失用空值并注明待补齐，不填虚构默认值 |
| `model_version`、`model_sha256`、`model_digest_scope` | 实际使用的模型版本及摘要；声明是单权重还是模型文件清单等口径，未知摘要/口径为空并注明缺失 |
| `deployment_ref` | 后续部署集成提供的实际会话引用：release 及清单摘要、deployment、service_run、runtime 及摘要、绑定时间与来源；历史缺失或纯遥操作不使用模型时显式注明 |
| `recorder_version`、`profile_version`、`collection_mode` | 采集器/配置版本和真实控制方式；不得把固定 `control_mode=1` 当作真值 |
| `result_raw` | 原始录制器结果，不与人工确认结果混用 |
| `outcome`、`outcome_source`、`marked_by`、`marked_at` | 操作员结果及来源；第一版确认来源为 `operator`，未确认时来源为空 |
| `failure_reasons`、`events`、`priority` | 失败原因、事件来源及时间、`urgent / normal` 优先级 |
| `retention_expires_at` | 机器侧当前承诺的保留截止时间，人工延期后记录新期限及理由 |

示例为未来交换文件，不是现有 HTTP API 请求或已实现的采集器输出：

```json
{
  "schema_version": 1,
  "episode_id": "robot_007/batch-20261014-001/attempt-000003",
  "robot_id": "robot_007",
  "collection_batch_id": "batch-20261014-001",
  "attempt_index": 3,
  "original_filename": "episode_3.hdf5",
  "started_at": "2026-10-14T08:00:00Z",
  "ended_at": "2026-10-14T08:01:00Z",
  "recording_status": "saved",
  "task": "将杯子放到指定托盘",
  "scene": "tabletop_pick_place",
  "model_version": "robotic-policy-v2.3.0",
  "model_sha256": null,
  "model_digest_scope": null,
  "deployment_ref": {"identity_status": "missing", "missing_reason": "legacy_record_without_runtime_session"},
  "recorder_version": "recorder-v0",
  "profile_version": null,
  "collection_mode": "policy_eval",
  "result_raw": "success",
  "outcome": "failure",
  "outcome_source": "operator",
  "marked_by": "operator_001",
  "marked_at": "2026-10-14T08:02:00Z",
  "failure_reasons": ["物体未放入托盘"],
  "events": [
    {"type": "emergency_stop", "at": "2026-10-14T08:00:55Z", "source": "runtime_log"}
  ],
  "priority": "urgent",
  "retention_expires_at": "2027-01-12T08:01:00Z"
}
```

`failure_reasons` 在交换文件中保留操作员原始描述；进入平台受控词表时须显式映射，
保留原文和映射来源，不把自由文本当作既有 API 的合法枚举。
本例模型摘要/profile 版本为空表示尚缺记录，不能宣称血缘和配置已完整。
deployment_ref 也明确缺失，既有 model_version 字符串不能证明实际进程加载身份。
新增字段是配套元数据 schema_version=1 的可选补充，不要求历史文件伪造完整部署记录。

接入[本地部署服务](model-deployment-design.md#62-线上-episode-的实际模型身份)后的新线上记录，
须在 episode 开始时绑定实际被使用的运行时会话，记录 `identity_status=verified`、
release_id/release_sha256、deployment_id、service_run_id、runtime_id/runtime_manifest_sha256、
bound_at 和 identity_source；model_version 与该 release 一致。
此路径的 model_sha256 是模型文件清单摘要，model_digest_scope 为 `deployment_model_file_inventory`，
不能与单权重、训练检查点或整个部署清单摘要直接比较。
纯遥操作未使用模型时记录 `identity_status=not_applicable`，模型引用为空；
无法核验实际会话时保留 missing/原因，不能从目标版本或最后确认版本猜测回填。
服务重启/版本切换须结束当前 episode，以新会话开始；本地部署工具首版依赖人工控制交接，
不声称当前采集器已有自动会话绑定或切换锁。

采集端与控制桥的逐字段接口要求见[血缘设计 §4.2](data-lineage-design.md#42-采集端与控制桥)，
推理程序实际加载记录见[§4.6](data-lineage-design.md#46-部署的推理程序)。
任务指令来源、真实控制事件、采集/profile/标定版本和原始文件摘要均按实际来源保存；
平台包 ID/版本由入库后映射，不能要求机器侧提前提供。历史缺项保留原因，不阻止已有摘要或原始数据保存。
新增血缘记录不改变异常完整回流、成功摘要回流、未保存仅日志及机器侧 90 天保留策略。

## 4. 摆渡批次与文件约定

### 4.1 导出目录

```text
online_feedback_<transfer_id>/
├── manifest.json                    # 本次交付的文件清单
├── episode_summaries.jsonl          # 全部尝试的轻量摘要，含成功与未保存尝试
├── metadata/
│   └── attempt-000003.json          # 完整回流 episode 的配套元数据
├── raw/
│   └── episode_3.hdf5               # 仅正常保存的异常 episode
├── logs/
│   └── events.jsonl.gz             # 相关异常日志，含未保存尝试
├── checksums.sha256                # 清单、摘要、元数据、原始文件及日志的校验和
└── README.txt                      # 机器人、期间、交接人和未交付项说明
```

此例是单机器人、单采集批次；多机器人/多采集批次使用子目录隔离同名文件。
`transfer_id` 标识一次交付，与稳定的 `collection_batch_id`、`episode_id` 分开。
重新摆渡可分配新 `transfer_id`，但不得重编号已有 episode。
本批次不要求附带训练实验结果或模型文件，可独立于训练反馈摆渡。

### 4.2 清单与摘要

清单最小字段为 `schema_version`、`transfer_id`、`created_at`、`episodes`、`files`。
`episodes` 描述交付范围；`files` 为每个实际携带文件记录相对路径、字节数和 SHA-256。
不把机器人绝对路径当作平台可读路径。

```json
{
  "schema_version": 1,
  "transfer_id": "transfer-20261014-001",
  "created_at": "2026-10-14T09:00:00Z",
  "episodes": [
    {
      "episode_id": "robot_007/batch-20261014-001/attempt-000003",
      "delivery_mode": "full",
      "metadata_path": "metadata/attempt-000003.json",
      "raw_path": "raw/episode_3.hdf5",
      "priority": "urgent"
    },
    {
      "episode_id": "robot_007/batch-20261014-001/attempt-000004",
      "delivery_mode": "summary_only",
      "metadata_path": null,
      "raw_path": null,
      "priority": "normal"
    },
    {
      "episode_id": "robot_007/batch-20261014-001/attempt-000005",
      "delivery_mode": "logs_only",
      "metadata_path": null,
      "raw_path": null,
      "priority": "urgent"
    }
  ],
  "files": [
    {"path": "episode_summaries.jsonl", "size_bytes": 1800, "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
    {"path": "metadata/attempt-000003.json", "size_bytes": 1400, "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
    {"path": "raw/episode_3.hdf5", "size_bytes": 450000000, "sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"},
    {"path": "logs/events.jsonl.gz", "size_bytes": 2048, "sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"},
    {"path": "README.txt", "size_bytes": 512, "sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"}
  ]
}
```

示例大小与摘要仅用于说明格式，实际交付必须对真实文件计算，不得复制示例值。
`files` 不列自身 `manifest.json` 或 `checksums.sha256`，避免循环摘要；
`checksums.sha256` 覆盖 `manifest.json` 和 `files` 中全部文件，不包含自身。
目录不得包含清单未声明的原始文件，防止同名文件或旧批次文件混入交付。

摘要每行至少包含稳定身份、时间、模型版本、任务/场景、保存状态、人工任务结果及来源、
异常事件、优先级、保留期限和本次 `delivery_mode`。
接入部署服务后，摘要同样携带 §3.2 的实际 deployment_ref、模型摘要和摘要口径；
成功样本即使仅回流摘要，也保留这些身份，不能依赖未交付的完整 HDF5 才能追踪模型版本。
`summary_only` 表示摘要交付，不代表机器侧没有原始数据；
`logs_only` 同样包含摘要，但表示此次尝试没有正常保存的原始文件。
已保存但因容量暂未携带的异常项在摘要中用 `pending_full` 表示，并列入 README 未交付项，
不能记为成功交付或原始数据不存在。

以下三行展示尚未接入部署服务的原有摘要格式，其部署身份应按缺失处理，不代表已实现会话绑定。

```jsonl
{"episode_id":"robot_007/batch-20261014-001/attempt-000003","robot_id":"robot_007","collection_batch_id":"batch-20261014-001","attempt_index":3,"started_at":"2026-10-14T08:00:00Z","ended_at":"2026-10-14T08:01:00Z","model_version":"robotic-policy-v2.3.0","task":"将杯子放到指定托盘","scene":"tabletop_pick_place","recording_status":"saved","outcome":"failure","outcome_source":"operator","marked_by":"operator_001","marked_at":"2026-10-14T08:02:00Z","events":[{"type":"emergency_stop","at":"2026-10-14T08:00:55Z","source":"runtime_log"}],"priority":"urgent","retention_expires_at":"2027-01-12T08:01:00Z","delivery_mode":"full"}
{"episode_id":"robot_007/batch-20261014-001/attempt-000004","robot_id":"robot_007","collection_batch_id":"batch-20261014-001","attempt_index":4,"started_at":"2026-10-14T08:10:00Z","ended_at":"2026-10-14T08:11:00Z","model_version":"robotic-policy-v2.3.0","task":"将杯子放到指定托盘","scene":"tabletop_pick_place","recording_status":"saved","outcome":"success","outcome_source":"operator","marked_by":"operator_001","marked_at":"2026-10-14T08:12:00Z","events":[],"priority":"normal","retention_expires_at":"2027-01-12T08:11:00Z","delivery_mode":"summary_only"}
{"episode_id":"robot_007/batch-20261014-001/attempt-000005","robot_id":"robot_007","collection_batch_id":"batch-20261014-001","attempt_index":5,"started_at":"2026-10-14T08:20:00Z","ended_at":"2026-10-14T08:20:30Z","model_version":"robotic-policy-v2.3.0","task":"将杯子放到指定托盘","scene":"tabletop_pick_place","recording_status":"not_saved","outcome":"ambiguous","outcome_source":null,"marked_by":null,"marked_at":null,"events":[{"type":"recorder_error","at":"2026-10-14T08:20:30Z","source":"runtime_log"}],"priority":"urgent","retention_expires_at":"2027-01-12T08:20:30Z","delivery_mode":"logs_only"}
```

摘要统计按 `episode_id` 去重；人工修正摘要保留修订说明，不重复计为新任务。
每个模型/任务/期间分别统计：

- `success_rate = success 数量 / (success + partial_success + failure 数量)`；
  分子和分母均为操作员已确认结果，部分成功不计为完全成功。
- 总尝试数包含未保存尝试，`ambiguous` 数量及结果确认覆盖率单独报告。
  结果确认覆盖率为已确认结果数除以总尝试数；分母为 0 时指标为空。
- 是否保存、是否携带原始数据、是否发生接管分别统计；不能只用回流异常样本计算总体成功率，
  也不能把未保存尝试全部当作任务失败。

### 4.3 机器侧离线打包工具（已实现）

本仓库提供 `sp-admin feedback pack`，把机器侧**已经记录**的录制/操作员事实与操作员
显式选定的文件整理成 §4.1–§4.2 的 v1 交换批次。它只做文件复制、交付方式派生和
`feedback_bundle.verify_bundle` 核验：不联网、不控制机器人、不读 HDF5 内容、不生成
事实、不修改源目录，也不覆盖已有输出。

```bash
sp-admin feedback pack \
  --source ./capture-export \
  --entries ./pack-entries.json \
  --transfer-id transfer-20261014-001 \
  --created-at 2026-10-14T09:00:00Z \
  --output ./online_feedback_transfer-20261014-001 --json
```

支持的参数只有上例五项加可选 `--json`，不接受其他推断开关。
`--source` 必须是包含 `episode_summaries.jsonl` 的目录；entries 内所有相对路径都相对
它解析。`--entries` 是**显式交付清单**，不是事实来源：

```json
{
  "schema_version": 1,
  "episodes": [
    {
      "episode_id": "robot_007/batch-20261014-001/attempt-000003",
      "metadata_path": "metadata/attempt-000003.json",
      "raw_path": "raw/episode_3.hdf5",
      "log_paths": ["logs/events.jsonl.gz"],
      "pending_full": false
    }
  ]
}
```

条目字段只有 `episode_id`（必填）、`metadata_path`、`raw_path`、`log_paths`、
`pending_full`；未知字段拒绝。每个摘要 `episode_id` 必须恰好有一个条目，反之亦然；
不允许重复、遗漏或从文件名反推身份。

**事实只来自输入，不从 HDF5 或文件系统推断。** 打包器要求 `episode_summaries.jsonl`
逐行提供 §3.2 的稳定身份、`started_at`/`ended_at`/`retention_expires_at`、
`recording_status`、人工 `outcome`/`outcome_source`/`marked_by`/`marked_at`、`events`、
`priority` 等字段。缺失即拒绝，不用文件修改时间、`episode_N` 文件名或当前时钟补值。
`result_raw="success"` 只按原样保留为录制器结果，不当作任务成功；`control_mode=1`/
`gate=0` 也不作为控制来源或接管证据。未保存尝试若未出现在事实中，打包器无法从被删除的
临时文件恢复，也不会伪造 raw。

`delivery_mode` 由打包器按 §2 从上述可靠事实派生：

- `recording_status=not_saved` → `logs_only`（必须至少选一个日志文件）；
- 已保存且 `outcome` 为 `failure`/`partial_success` 或 `events` 非空 → `full`
  （必须同时提供 `metadata_path` 与 `raw_path`）；
- 其余已保存尝试 → `summary_only`（不得携带 raw）。

操作员可在摘要行写 `delivery_mode`，或在 entries 条目写 `"pending_full": true`，把本应
`full` 的已保存异常项因容量暂不携带原始文件标记为 `pending_full`；此时不得提供
`raw_path`，摘要与清单都保留 `pending_full`，不得记为成功交付。任何其他声明与派生
不一致时拒绝打包。

**缺失与已提供绑定必须分开记录。** 打包器不补 `deployment_ref`：`identity_status=
verified` 仅在输入已带完整实际会话绑定（release/deployment/service_run/runtime 及摘要、
`bound_at`、`identity_source=bound_runtime_session`）时保留；历史记录写
`missing`+`missing_reason`；纯遥操作写 `not_applicable` 且模型引用为空。`model_sha256`/
`model_digest_scope` 缺省保持空，不从目标版本或最后确认版本回填。配套元数据必须通过
§3.2 schema、episode 身份及与摘要的结果/模型/部署绑定核对；不一致即拒绝。

**文件与发布约束：**

- 只复制 entries 显式列出的文件；路径必须是安全相对路径、常规文件且不含符号链接。
  元数据/日志分别位于 `metadata/`、`logs/` 段（允许多机器人子目录）；raw 为
  `.h5`/`.hdf5`。元数据不得跨 episode 共用，日志可按批次共享。
- 原始 HDF5 与日志按字节流复制并计算 SHA-256，不解析 HDF5；源文件在复制期间变化即
  失败。`episode_summaries.jsonl` 只补本次 `delivery_mode`，其余 producer 字段原样保留。
- 输出目录须不存在。打包器在兄弟临时目录生成 `manifest.json`、`checksums.sha256` 与
  选定文件，先调用 §5.3 同一 `feedback_bundle.verify_bundle` 严格核验；只有批次无
  `batch_issues` 且逐项为 `ready`/期望的 `pending_full` 时才用内核
  `renameat2(RENAME_NOREPLACE)` 原子发布，提交瞬间并发新建的同名目录不会被覆盖；
  no-replace 原语不可用时安全失败，不退回可能覆盖的改名。失败时不留下输出目录或
  临时目录。
- 不生成采集器事实、操作员结果、README 或未交付项说明；这些仍由机器侧记录和人工补充。
  不实现自动回执、重传、清理或保留期管理，也不把成功摘要当作完整示范。

退出码：0=已生成且通过核验；1=事实/条目/文件/分类无效、输出已存在或写失败；
2=命令行参数或环境错误。0 只表示本批格式与完整性通过，不代表采集成功、任务验收合格
或已入库。

## 5. 人工接收登记与重传

### 5.1 接收顺序

1. 记录批次、机器人、交接人、接收人和时间，核对清单及 `checksums.sha256`。
2. 逐项核验所需文件存在、字节数及 SHA-256 一致，检查摘要和配套元数据的 episode 身份一致。
   校验失败项不进入原始包发布；其他完整项可独立处理，批次记为部分完成。
3. 完整项通过现有公开上传、Manifest 和版本发布 API 入库。
   配套元数据、日志和摘要单独保留来源引用，不把成功摘要包冒充可标注的原始数据包，
   也不在发布后追加/替换被冻结的 `raw` 映射。
4. 人工登记接收结果；原始数据已校验并发布才记为 `imported`。
   摘要/日志只有在回执证据包成功发布后才记为 `summary_received` / `logs_received`；
   证据发布失败显式记为 `publish_failed`，不得把失败项表示为已导入。
5. 对失败项登记重传事项，并在下一次交接时核对完成情况。无需平台先生成回流索取请求，
   不要求自动回执返回机器人；机器侧仍按 90 天保留规则管理。

### 5.2 登记表模板

用 CSV 或运维表格人工维护，每次尝试追加记录，不删除失败历史。

| 字段 | 填写要求 |
| --- | --- |
| `transfer_id`、`episode_id`、`delivery_mode` | 对应清单条目 |
| `received_at`、`operator` | 接收时间和经办人 |
| `raw_sha256`、`size_bytes` | 有完整原始数据时填写；摘要/日志交付留空 |
| `receipt_status` | `imported / already_received / summary_received / logs_received / pending_full / missing / checksum_failed / conflict / publish_failed` |
| `package_id`、`version`、`manifest_digest` | 原始包发布成功或已存在时填写；摘要/日志另记接收位置 |
| `received_location` | 摘要/日志的已校验保存位置或对象引用，不虚构原始包 ID |
| `failure_reason`、`retry_action` | 失败原因和重传/重试事项；正常项留空 |
| `conversion_status`、`annotation_status`、`qc_status`、`review_status` | 后续处理状态，原始数据刚入库时为待处理 |

同一项目内 `episode_id` 和原始内容摘要均一致，核对已有文件及配套元数据后记为
`already_received`，引用原包版本，不创建重复业务记录。
同一 `episode_id` 却出现不同原始内容，记为 `conflict` 并人工查明，不能覆盖旧原始数据。
配套元数据的合法修订另行登记，不把结果修正误判为 HDF5 内容冲突。
以上身份核对以服务端复制预留索引为权威（§5.4）：同一项目、规范 episode 身份
（robot/collection batch/数值 attempt）与相同 raw SHA-256/字节数，即使来自不同
`--state-dir`、不同摆渡路径/`transfer_id`，或跨重启与幂等 TTL 到期，仍返回同一包、
版本与固定 pin；不同 raw 字节返回 409，不创建第二个业务记录。state-dir 只保留操作员
回执历史与旧 pin 的接管线索，不再作为跨目录去重的唯一依据。

例：送出 10 个完整 episode，8 个校验并发布成功、1 个文件缺失、1 个摘要不符。
登记为 8 个 `imported`、1 个 `missing`、1 个 `checksum_failed`；后两项列入重传事项。
不是“批次全部入库”，也不是“收到 USB 即完成交付”。

### 5.3 已实现的接收工具与状态

本仓库提供 `sp-admin feedback receive` 和 `sp-admin feedback receipts`，分别用于离线核验与接收、
本地回执查询。接收使用公开上传、包/Manifest/发布、反馈预留（§5.4）与血缘导入 API，不读写引擎
RocksDB。旧目录固定引用通过 §5.5 的迁移命令接管，复用同一个预留接口。

```bash
sp-admin feedback receive \
  --input ./online_feedback_transfer-20261014-001 \
  --state-dir /var/lib/sp-operator/online-feedback \
  --endpoint https://storage.example --project <32hex> \
  --received-by operator_001 --handed-over-by robot_ops_007 \
  --token-file ~/.config/sp/feedback-session.token --json

sp-admin feedback receipts \
  --state-dir /var/lib/sp-operator/online-feedback --transfer-id transfer-20261014-001 --json
```

- **认证**：写操作要求绑定目标项目的**专用程序用户会话**（session token）。`receive` 在创建
  回执日志、上传或发布任何包之前调用 `GET /v1/auth/session`，要求
  `current_project_id == --project` 且 `projects[]` 中该项目的 `can_write` 不是 false；旧项目
  Token 不能调用该只读会话接口，因而不是可接受的凭据。工具不会自动 `POST /v1/auth/project`
  切换项目；不要与会切换当前项目的共享 CLI 复用会话。`StorageClient` 构造时可能先创建自己的
  上传恢复缓存目录，但认证预检失败时不会创建回执日志，也不会发生上传或包发布。
- **凭据文件**：`--token-file` 必须位于反馈输入目录之外，避免把会话凭据混入只读摆渡材料；
  也可用 `SP_TOKEN`/`SP_API_TOKEN`。工具不输出令牌明文或令牌摘要。
- **state-dir**：`--input` 只读，`--state-dir` 必须位于输入目录之外，是本地回执历史与
  已知旧 pin 接管线索的权威来源；raw 去重的权威是服务端预留索引（§5.4），不是本地目录。
  状态按 endpoint/project 目录隔离、按项目持有 `flock`、日志原子写入，并在
  `history.jsonl` 追加接收历史。不同 state-dir 并行接收同一项目时，服务端仍返回同一
  包/版本/pin；但回执历史不跨目录合并，操作员应指定一个主目录便于审计。旧 P1 pin 的
  adopt 只使用该目录已明确记录的 pin，不扫描或猜测其他目录/历史候选。
- **状态**：逐项 `receipt_status` 为
  `imported / already_received / summary_received / logs_received / pending_full / missing /
  checksum_failed / conflict / publish_failed`。`imported` 只表示原始 HDF5 已校验并发布；
  摘要/日志状态只有在证据包发布后才成立。当前批次 `batch_status` 只取
  `complete / partial`：`partial` 覆盖缺失、校验失败、冲突、`pending_full`、发布失败，
  以及同一 `transfer_id` 清单字节变化（逐项 `conflict` 并发布冲突回执）。`rejected`
  仅为保留词汇；当前根/清单根不可信直接以退出码 2 失败且不发布。
- **退出码**：0 只表示整批 `complete` 且没有请求步骤失败；1 表示 `partial`（以及保留的
  `rejected`）或仍需在线发布重试（仍会打印完整逐项状态与已发布 pin，便于人工核对，
  不代表回滚）；2 表示参数、输入根、认证或会话项目范围校验失败。脚本不得把 0 以外的
  退出码当作“没有任何已发布对象”，也不得把 1 当作完整签收。
- **血缘结果语义**：`202/QUEUED` 记为 `submitted`、`queued=true`、`terminal=false`，
  只表示导入任务被接受，不是逐项证据已接收或冲突已裁决。`submission_failed`、
  `capability_failed`，以及显式请求导入但功能 `disabled`，都不是终态成功；三者使
  `retry_required=true`、CLI 返回 1，下一次接收继续尝试（`disabled` 不会被永久复用）。
  只有后续查询/导入终态才谈 accepted。
- **完整项发布**：每个 `ready` 的 `full` episode 单独发布一个 raw 包，包内恰好一个
  role=raw 的 HDF5，路径使用本次摆渡清单中经核验的原始相对路径，tags 至少含
  `online_feedback_episode_id` 与 `online_feedback_raw_sha256`。有已核验配套元数据且
  未超过辅助证据大小上限时，首次发布另带唯一辅助路径
  `online-feedback/source.json`（role=auxiliary）；其内容只是
  producer 声明（`verification.status=producer_declared`、`platform_confirmed=false`），
  不提升为平台确认。侧车实际随包发布时，raw tags 另写
  `online_feedback_source_schema="1"`；仅带 P0 标签的历史包不补写。回执同时记录本次
  `transfer_path` 与包内实际 `package_path`、`{package_id,version,manifest_digest}`。
- **复用与冲突**：同一项目内稳定 episode 身份（含 robot/collection batch/attempt）与相同
  raw SHA-256 视为已接收：即使新摆渡使用不同相对路径，也复用既有 raw 包及包内路径，
  不重复上传；不同 raw 字节记为 `conflict`，不上传、不发布、不覆盖。同一 `transfer_id`
  的清单字节发生变化时，逐项登记 `conflict` 并发布只含冲突回执的证据包；原 transfer 的
  已发布 raw pin/证据版本保持不变，不覆盖历史。配套元数据/结果的合法修订另行保留，
  不误判为 raw 内容冲突。
- **证据包**：每批发布一个 tagged `kind=online_feedback_receipt` 的不可变证据包，内容含
  原清单、校验和、摘要 JSONL、已核验侧车/日志、规范化血缘源载荷与 `receipt.json`；
  **不携带 HDF5**。包内只有 `receipt.json` 以 `raw` 角色入包（仅为满足平台“至少一个 raw”
  规则），其余为 auxiliary；它不是可标注数据集，工具不会自动触发转换、训练或主动学习。
  证据内容不变时重放原版本；状态或证据发生实质变化时追加新版本，历史版本不重写。
- **台账查询**：Web 按 `GET /v1/packages` 的 `tags.kind=online_feedback_receipt` 游标发现已发布的不可变证据包，再读取固定版本的 `receipt.json`。这能跨操作员发现已发布回执；服务端目前没有独立 transfer/receipt 记录、按 `transfer_id` 的详情 API，也不包含证据发布前失败或只存在本地 `--state-dir` 的恢复日志。跨目录的未发布冲突与失败恢复仍未协调。
- **失败恢复**：raw 预留与发布 pin 由服务端复制索引固定（§5.4）；重试同一身份/字节直接
  返回同一包/版本/pin，不依赖本地 TTL，也不盲目新建第二个对象。证据包创建/发布的未知
  结果仍按恢复 TTL 检查（默认 86400 秒，可用 `SP_FEEDBACK_RECOVERY_TTL_SECONDS` 调小；
  **不得大于服务端 `IDEMPOTENCY_TTL_SECONDS`**），超时 fail closed。已 checkpoint 的
  manifest 摘要只有与服务端同一摘要且当前暂存条目/tags 完全一致时才续发；否则 fail
  closed，不把旧摘要发布成新回执。`--skip-lineage` 可先完成接收与证据发布，随后用同一
  固定证据版本重跑以提交血缘导入。

### 5.4 服务端复制预留与旧版本接管（已实现，cv=25）

接收工具通过公开路由 `POST /v1/feedback/episodes/reserve` 取得服务端固定的 raw 目标，
不再由本地 state-dir 分配包/版本：

- **认证**：只接受绑定目标项目的用户会话（`AuthMode::kSession`），显式要求
  `data.manage`；旧项目 Token / legacy bearer 在网关拒绝。命令只携带经适配层核验的
  project/user/session 摘要与权限（无裸令牌），apply 内以当前用户、会话、项目授权
  复核，即使 workflow/project_permissions 可选开关未启用也不放宽。
- **身份与去重**：键是 项目 + `robot_id` + `collection_batch_id` + **数值**
  `attempt_index`。`episode_id` 的 `attempt-3` / `attempt-000003` 视为同一物理尝试；
  字面 episode_id 必须与 robot/batch/attempt 字段自洽，否则拒绝。同身份同 raw
  SHA-256/字节数的请求返回首个包、草稿版本、规范原始路径与四个基础 tags；不同字节
  返回 `409 feedback_episode_conflict`。
- **原子性**：首次预留在一个 apply 内写包、草稿版本、episode 索引与反向索引；不存在
  “先分配后登记”的持久窗口。发布时普通 `publish_version_v3` 分支在状态机内复核预留
  的不可变意图（唯一 raw HDF5、路径、Blob 实际摘要/字节数、四个基础 tags），通过后
  在同一批推进 PUBLISHED、Blob 归属与已发布 pin。预留目标先写清单时，apply 用
  `put_package_version` 的 CAS 拒绝覆盖并发清单：只有摘要/正文/包/版本/状态完全一致
  的精确重放才成功且不回写。
- **响应**：`200`（既有预留、成功的旧包 adopt 或已发布重放；`claimed=true`）或
  `201`（本次首次分配；`claimed=false`）。固定字段
  `state`（`reserved` / `published`）、`package_id`、`version`、`raw_path`、
  `raw_sha256`、`size_bytes`、`transfer_id`、`tags`、`manifest_digest`、
  `manifest_set`、`version_state`、`claimed`、`created_at`、`published_at`。
  发布状态以固定版本读取为权威，不使用 `latest`。
- **可选来源侧车**：侧车不是不可变预留意图的一部分；首个合法清单可带唯一
  `online-feedback/source.json` 与 `online_feedback_source_schema="1"`，后续同 raw
  重放返回固定 pin，元数据修订只进回执证据包。这样首个接收者在上传前退出不会卡住
  其他同 raw 接收者。
- **旧版本接管（adopt）**：请求可带
  `adopt: {package_id, version, manifest_digest}`。服务端只接受已发布或已写固定清单的
  DRAFT，且必须同时具备 Manifest 与 64 位摘要、身份/字节/tags 与请求一致、反向索引
  未被其他 episode 占用；歧义或不可验证一律失败。真正的未绑定 P1 草稿（无
  Manifest/摘要）不接管，另建 cv25 预留，旧草稿保持未发布。
- **升级边界（操作员交接要求，不是服务端自动发现）**：adopt 只验证调用方明确给出的
  `package_id/version/manifest_digest` 是否真实、已发布/已写清单且唯一匹配；它**不会**
  扫描包历史去发现其他 P1 候选。全新 state-dir 在已升级项目上接收历史批次时，服务端
  不会自动识别“尚未 adopt 的旧 raw”，因此可能按新预留创建第二个 raw 包；这是升级
  交接必须避免的情况，不是服务端保证会拒绝的路径。更换目录前，操作员应使用原 state-dir
  迁移固定引用（§5.5），再让新目录接收已核对的历史批次。
- **状态码**：`400 invalid_request`、`403 forbidden`、`404 not_found`、
  `409 feedback_episode_conflict / invalid_state`、`422 invalid_manifest`；
  混跑门控与在途成员配置保留 `503 cluster_version_too_old` /
  `503 predecessor_conf_in_flight`，不折叠成通用数据库错误。接收工具在预留失败时
  fail closed，不回退到旧 `create_package` 路径。

### 5.5 旧目录固定引用迁移

`sp-admin feedback migrate-pins` 读取原 `--state-dir` 中指定 endpoint/project 的本地记录。
默认只盘点；确认盘点后增加 `--apply`，通过既有 `cv25` 接口接管已发布的固定原始包。
迁移不需要原始交接文件，不上传或重新发布数据，也不改写旧回执。

```bash
sp-admin feedback migrate-pins \
  --state-dir /var/lib/sp-operator/online-feedback \
  --endpoint https://storage.example --project <32hex> --json
# 核对报告后，绑定项目写会话并显式执行：
sp-admin feedback migrate-pins \
  --state-dir /var/lib/sp-operator/online-feedback \
  --endpoint https://storage.example --project <32hex> \
  --token-file ~/.config/sp/feedback-session.token --apply --json
```

迁移前暂停该项目的反馈接收，以免新目录先占用待接管身份。迁移按 robot/batch/数值 attempt 合并
episode 别名；cv25 的 attempt 后缀限 ASCII 数字、18 位。超出此范围或身份、固定引用不一致时，
将该项阻断，不从文件名或最新版本补齐。
未完成的原始包操作由原目录重跑对应交接批次处理；摘要、日志等没有原始包的条目无需接管。
服务端逐项复核并写入，之前成功的项不会因后续请求失败而回滚；中断后使用同一目录重跑。
仅在相关旧目录均已核对、待迁移引用均接管后，才启用新目录接收这些历史批次。盘点范围不包括其他
目录或服务端未关联历史，目录丢失时仍需按固定引用人工核对。

## 6. 转换、审核与血缘

复用现有 `hdf5-to-lerobot-v3` 转换器及其采集器 profile 注册表，
见 Worker 客户端设计。
帧时间轴取源时间戳，禁止按 fps 重建；episode 映射记录在转换报告，重跑相同输入不能重编号。

线上 schema、动作维度、单位、时间语义与已注册版本一致时复用现有转换规则。
重点核对 `actions` 是模型输出还是控制器处理后实际发布的目标，以及控制来源和标定配置。
变化时登记新的 schema/profile 映射并明确拒绝未支持输入，不按名称猜测或冒充现有格式。
接收端把通过哈希核验的配套元数据包装为 raw 包内唯一预留辅助路径
`online-feedback/source.json`（`kind=online_feedback_source`，`verification.status=
producer_declared`、`platform_confirmed=false`），内容保持 producer 声明。只有本次实际
随新 raw 包发布该侧车时，接收方才在同一 raw 包 Manifest tags 增加
`online_feedback_source_schema="1"`；`kind=online_feedback_raw`、
`online_feedback_episode_id`、`online_feedback_raw_sha256` 等 P0 标签保持不变，没有该
标签的历史包继续按旧 P0 格式转换。转换器只在已发布源 Manifest 同时带
`kind=online_feedback_raw` 与 `online_feedback_source_schema="1"` 时 opt-in：runner 先
删除任务请求中的 `online_feedback_source` 同名字段，只从 Manifest 标签重建内部标记，
因此客户端不能注入，也不能凭请求把 producer 声明提升为平台确认。转换器在具备该显式
标记且输入存在辅助条目时按 carry/auxiliary 原样携带，核对侧车 `raw.path`/`raw.sha256`/
`size_bytes` 与本次 HDF5 输入一致，并在转换报告 `source_metadata` 中登记固定路径、摘要
与 `producer_declared`；不据此生成任务文本、训练准入或服务状态，也不把侧车内容复制进
派生数据或标注初值。配套元数据到标注初值的传递仍不在本阶段。

端到端流程：

```text
机器侧正常保存 HDF5 + 操作员结果/系统事件
  → 直接打包异常原始数据；成功与未保存尝试保留摘要
  → USB 摆渡 → 完整性核验 → 人工接收登记
  → 原始包上传并发布 → HDF5→LeRobot 派生包 → 预览/标注
  → QC / 人工审核 → 诊断与补采新的成功纯遥操作示范
  → 新示范准入 → 固定快照/批次划分 → USB 离线训练/评估 → 模型候选/实验反馈
```

入库、转换、标注、QC、审核独立记录：转换失败不撤销已入库原始数据，
修复映射或转换环境后可对同一原始版本重试；转换/审核失败的数据不进入训练快照。
仅摘要/日志记录不进入 HDF5 转换队列。
训练准入、固定快照、USB 交付、openpi/π0.5 LoRA 的 DR02 适配、评估与人工模型候选确认，
统一按[训练流水线设计](training-pipeline-design.md)执行；相关新增能力待实施。
成功线上样本只有摘要时，不能假设平台已有完整示范；补采成功示范须按采集流程交付完整数据。
Orin 本地发布、停机切换、一次自动回退及部署记录按[模型部署设计](model-deployment-design.md)定义，
相关能力尚待实施；不能把候选确认或文件安装当成已部署运行。

保留的引用链为：

```text
episode_id → 原始包 ID/版本/Manifest 摘要及 HDF5 摘要
           → 转换器/profile/映射版本及派生包 episode_index
           → 标注版本/摘要 → QC 与审核依据
           → 固定训练快照 → 训练运行/候选 → 原生检查点及部署模型摘要
           → release/runtime → deployment/service_run → 实际使用该会话的 episode
```

平台包 ID、转换后的 `episode_index` 与机器侧 `episode_id` 不互相替代。
训练清单固定具体包版本、摘要、episode 映射和审核依据，不使用动态“最新版本”。
缺少模型摘要或部署引用时显式注明血缘缺口；引用关系不等同于已证明某训练样本导致线上失败。
部署首版的记录在 Orin 本地查询，可经 USB 导出为辅助文件；平台文件保存及人工登记仍为原有基线。
集中解析、查询 API 与证据缺口展示由[血缘设计](data-lineage-design.md)的已实现能力承接；血缘基础命令族固定为 CV11，维护、切代等操作使用各自命令版本，CV11 不代表当前全局命令版本。验收仍未闭环，支持类型以注册表为准。接收工具把通过哈希核验的配套元数据/摘要转换为规范化 `episode_summary` 源载荷，随固定证据版本调用现有 `POST /v1/lineage/imports`；`record_id` 由稳定 episode 身份生成，`attempt-N` 按数值 attempt 规范化（如 `attempt-3` 与 `attempt-000003` 共用 ID），`producer` 固定为 `online-feedback` / `1`，`occurred_at` 取稳定的 `ended_at`，载荷不含 transfer、保存位置或回执专用字段。
`used_by_episode` 只来自侧车中明确声明的实际 `bound_runtime_session`（`identity_status=verified` 且 `service_run_id`/`release` 字段齐全）；接收器不从任意日志、`model_version` 字符串或部署配置推断实际会话，也不声称服务已加载该模型。要确认加载，仍须按现有血缘 API 单独导入 `runtime_event`/相关证据。历史缺失绑定写成显式 `missing_reason`，不合成 session；纯遥操作保留 `not_applicable`。变更后的业务声明若与既有血缘记录冲突，接收器不静默覆盖，保留新侧车并提示走既有修正/冲突处理流程。
`202`/`QUEUED` 只表示导入任务已被接受，不表示逐项证据已成功登记；接收回执保留 `import_id`、任务状态与失败原因。功能未启用时回执显式记为 `disabled`；启用血缘后，既有 raw 包的原生图关系仍需按血缘设计启用功能并执行已有补登记流程，接收工具不承诺自动补齐。
不提供部署控制，也不将导出时的状态快照展示为实时运行事实。
原生图关系（`stored_as`、`converted_to`、`derived_from`，以及派生包的 `materialized_in`）只由
已登记/已发布的原始 pin（含核验后的原始标签与摘要）与既有**成功** HDF5 转换任务/报告的
匹配建立，不由接收清单或文件名推断；查询以固定的派生 episode（包/版本/`episode_index`/
摘要）为根。接收工具不把配套元数据复制进派生数据或标注初值，侧车仍保留在回执证据包；
首个 raw 包内的 `online-feedback/source.json` 只作为 producer 声明的辅助证据被转换器
carry，不是平台确认。既有 raw 补登记只补包级原生事实，不补历史转换关系；
没有成功转换任务/报告时显示缺口，不声称已转换或可反推转换链路。
成功仅摘要和未保存尝试也可凭实际会话引用追溯模型；缺少完整轨迹时仍须显示资料缺口。
导入/转换工具只能通过公开 API 操作平台；不得直接读取或写入引擎 RocksDB。

### 6.1 向主动学习交付验证反馈的边界

按[主动学习设计](active-learning-design.md)消费已有线上验证/反馈结果，按任务×场景分别组织，
固定实际 release/service 身份、报告及全部尝试名单/数据版本、统计期间和指标定义。
结果记录 success/partial_success/failure/ambiguous，成功率分母为前三类已确认结果之和，
ambiguous 及排除数单列；接管/异常率同时保留事件覆盖范围和分母，缺事件不解释为零。
线上统计不能只看完整回流的异常子集，不新增逐样本模型评分或要求通用置信度。
真实任务/场景缺失时先补固定映射，不从视频、文件名或总体得分推断场景弱项。

主动学习可以将成功摘要或未保存失败作为诊断/验证依据，但不能当作平台已有完整示范。
确认复采计划后按独立采集交接流程获取新的完整成功纯遥操作示范，经过 QC/审核和训练准入，
不据计划按需索取成功线上原始轨迹，不改变本设计的回流规则、90 天保留及人工到期处置。
计划关联属于诊断与选择依据，实际训练使用仍须新快照和消费证据，缺记录为未知。
反馈/计划登记、库存与计划交接由现有主动学习接口和人工工作流单独完成（具体能力以当前
路由与 capability 为准）；本接收工具不自动调用或登记，分组报告整合仍按主动学习设计实施。
已注册训练/部署结果可经血缘导入，不阻塞现有人工回流。

## 7. 验收场景与实施状态

### 离线事实适配和线上尝试聚合

`sp offline feedback recorder-facts` 接收明确的录制尝试、控制变化及覆盖区间、实际绑定的运行时会话、操作员结论，可核对原始文件摘要。输出稳定尝试 ID、摘要、侧车和可供现有打包器使用的描述。没有操作员结论时保持待确认；缺少实际会话或整集控制覆盖时保留缺口。原录制声称 `success`、没有发现接管事件或报告预期模型版本，均不能替代相应事实。可用 `--collection` 同时导出采集便携包的 `facts` 和描述文件。

`sp offline feedback aggregate --bundle <已核验批次> --window-start <含> --window-end <不含> --json` 用录制开始时间归入固定窗口，也可用 `--facts` 加入未随完整轨迹交付的尝试摘要。按机器人、采集批次和尝试编号去重；冲突单列；按实际 `service_run_id`、发布版本、任务和场景分组。成功率分母是已确认成功、部分成功与失败之和，接管统计单列覆盖与未知，缺轨迹不抹去已知结果。可用 `--expected-roster` 核对独立的期望名单；未提供时仅覆盖所提交的尝试。报告可复核输入摘要，定位问题后交由人工处理，不能作为冻结离线验证的自动复采输入。

线上反馈记录套用联合验收规范 §14.5；场景编号使用 `JA-FEEDBACK-001` 至 `JA-FEEDBACK-005`。
反馈到计划、交接和下一轮采集的引用必须满足联合验收规范 §7 与 §16 的固定 revision 要求。

本阶段检查文档、示例、链接及与现有接口的边界一致性；接收工具的接口/边界烟测不等同于
下列场景的平台验收结果。下表仍是**后续实施的验收要求**，不是已执行的功能测试结果。

| 场景 | 预期结果 |
| --- | --- |
| 已保存严重失败 | 完整 HDF5 优先摆渡，原始 `result_raw="success"` 不覆盖操作员 `failure` |
| 严重失败但未保存 | 摘要/日志记为原始不可用，不导入临时 HDF5，不宣称具备完整轨迹 |
| 成功且无异常 | 仅接收摘要，机器侧原始数据保留 90 天 |
| 成功但发生人工接管 | 保留成功结果，仍回流已保存完整数据，事件来源可查 |
| 结果待确认 | `ambiguous` 单独统计；无事件时仅摘要，有异常且已保存时完整回流 |
| 文件损坏或缺失 | 不发布失败项，人工逐项登记，完整项可入库，失败项安排重传 |
| 重复交付 | 同 episode/同内容引用既有入库记录；同 episode/不同内容登记冲突，不覆盖 |
| 转换失败 | 原始包仍可读取，转换状态失败，修复后重试，不进入训练快照 |
| 已接部署服务的实际身份 | 从被使用的运行时会话绑定 release/deployment/service_run/runtime 及摘要；不能读预期配置冒充 |
| 历史身份缺失或无模型遥操作 | 明确 missing/原因或 not_applicable，不猜测回填，不改变原回流规则 |
| 容量导致分批 | 未携带异常项标为 `pending_full`，保留并登记下批交付事项 |
| 保留到期仍未交付 | 人工决定延期或清理，记录原因与时间，不用 USB 复制状态提前删除 |

现有能力与后续工作必须区分：

- **可复用**：公开上传/发布/读取 API、HDF5→LeRobot 转换与来源报告、标注及 QC/审核链路。
- **接收工具（已实现）**：`sp-admin feedback receive/receipts` 负责批次核验、逐项状态、
  raw/证据包发布、跨摆渡复用/冲突登记、固定证据版本的血缘导入与本地回执历史；
  仍不提供自动回执、自动重传、自动清理或主动学习自动登记。
- **机器侧打包（已实现）**：`sp-admin feedback pack` 按 §4.3 从显式 facts 与选定文件
  生成并核验 v1 交换批次；不生成事实、不读 HDF5 内容、不联网、不修改源目录。
- **元数据侧车（已实现）**：首个 raw 包可带 `online-feedback/source.json`，转换器按
  carry/auxiliary 原样携带并在报告登记 `producer_declared`；不提升为平台确认，也不等于
  已把配套元数据传入标注初值。
- **离线事实适配（已实现）**：为明确记录的尝试生成稳定身份、控制覆盖和配套元数据，接受人工结果文件。机器人端录制器接入、现场人工结果采集界面及到期处置仍由机器侧执行。
- **部署关联待实施**：运行时会话绑定、部署身份写入配套元数据和本地记录导出，详见[模型部署设计](model-deployment-design.md)。
- **血缘查询（部分已实现）**：训练/部署等已注册记录的集中登记与查询按[血缘设计](data-lineage-design.md)承接；血缘基础命令族为 CV11，维护与投影操作有独立版本，验收未闭环。线上反馈的 `episode_summary` 声明可从固定证据版本导入，反馈/计划等未注册类型仍只保存原文件并人工登记，缺失/乱序/冲突分别显示，不猜测补齐。
- **主动学习与定向复采预览（已实现，合成证据验证）**：按[主动学习复采设计](active-learning-recollection-design.md)登记评估反馈并通过纯规则引擎生成复采建议；预览不创建计划或占用采集额度。真实端侧数据接入和生产集群验收仍待完成。
- **本阶段不开发**：自动回执/重传、临时文件恢复或训练调度。现有训练导出/反馈脚本的示例数据和 TODO 不代表这些闭环能力已完成。

数据量、复制耗时和后续工期以真实批次测量确定，本方案不声明固定的 70 MB 摘要大小、
回流节省比例或几周完成闭环的保证。
