# 标注数据契约：采集端 schema、JSONL v2、QC 派生产物与审核上下文

> **本文性质**：标注数据 / JSONL / 审核上下文的**契约整理**，不是验收报告。本文从已删除的旧方案
> （V2.1，2026-10-09 定稿）中抽取**仍然现行**的机器可读契约，
> 章节号与原文一致、正文尽量原文保真。**本文不表示相关功能已验收**；实现状态与验证证据见
> [标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)、
> [已提交标注的三路相机、关节与夹爪质检设计](annotated-multimodal-qc-design.md)、
> [LeRobot 事件标注设计](lerobot-annotation-design.md)与 [HTTP API](api.md)。
>
> **不在本文的内容**：旧方案的自动化评分（事件分、权重、阈值、综合分）、整集六阶段/固定顺序/
> 整集物体一致性等 QC 规则、质量度量与抽检口径、人工审核流程、实施路线、历史变更附录，
> **都不是现行规则**。评分与整集 QC 规则已由
> [已提交标注的三路相机、关节与夹爪质检设计](annotated-multimodal-qc-design.md)取代；
> 权限、提交入队、轮次、返工、隔离与训练交付由
> [标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)取代。
> **不得**把旧评分门槛或整集动作链要求继续叠加到现行设计上。
>
> **规则编号**：文中出现的 `R01`–`R24` 是旧模式（QC 报告 `schema_version=1`）的规则编号，仅用于
> 读取历史报告与旧 QC 任务；现行检查规则见
> [多模态质检设计](annotated-multimodal-qc-design.md) 的 `MM-*` 规则。

## 本文的组织与章节映射

本文沿用旧方案原节号（3.0、4.0–4.3、6.3、7.0、7.2、11.1–11.6、12），**不重排**：仓库中
`worker/qc/`、`docs/api.md`、`docs/lerobot-annotation-design.md` 等处的既有引用（如“§11.1”
“§11.5”“§4.2”“§7.2”）因此仍可解析。未迁入的节号见文末“未迁入章节与替代出处”。

| 原章节（旧方案 V2.1） | 新章节（本文） | 迁入理由 / 现行状态 |
| --- | --- | --- |
| §3.0 数据入口与内转换边界 | §3.0（同名） | 现行：HDF5 归档源 → LeRobot 派生包的入口与转换契约 |
| §4.0 采集端 schema 与时间戳语义 | §4.0（同名） | 现行：16 维顺序、CR1 夹爪映射、三种时刻、采集器版本注册表 |
| §4.1 七层数据结构 | §4.1（同名） | 现行：L0–L6 分层与存放位置（§4.0/§4.2 的内部依赖） |
| §4.2 时间基准 | §4.2（同名） | 现行：整数微秒、半开区间、禁止按 fps 重建时间轴 |
| §4.3 episode 级与事件级信息（JSONL v2） | §4.3（同名） | 现行：v2 字段语义与内转的 `outcome`/`instruction` 映射 |
| §6.3 结果与失败原因 | §6.3（同名） | 现行：`outcome` 四值与失败原因固定词表（§11.1 引用） |
| §7.0 QC 前置闸门 | §7.0（同名） | 现行：旧模式 QC 任务创建闸门（`api.md` 引用） |
| §7.2 输入、机器人 profile 与同步 | §7.2（同名，仅保留字段声明） | 现行：profile 必须声明的映射字段；阈值判定部分未迁入 |
| §11.1 标注 JSONL v2 | §11.1（同名） | 现行：JSONL v2 形状、字段约束、惰性迁移与 HTTP 兼容 |
| §11.2 QC 派生包 | §11.2（同名） | 数据格式现行（包布局、索引字段）；`score` 为旧评分口径，见节内说明 |
| §11.3 单 episode QC 报告 | §11.3（同名） | 旧模式 `schema_version=1` 报告格式，仍可读取；不是新模式的 `schema=2` 报告 |
| §11.4 绑定、可复现与过期判定 | §11.4（同名） | 现行：摘要绑定、内容寻址缓存键、R21 过期判定 |
| §11.5 审核记录与 `submit` 的 `review` 上下文 | §11.5（同名） | 现行：`review` 请求形状、服务端规则、持久化与记录示例 |
| §11.6 版本清单 | §11.6（同名） | 现行：QC 结果与训练快照必须记录的版本与摘要 |
| §12 与 VLA 训练的接口 | §12（同名） | 现行：事件叠加层、帧映射、快照与血缘引用（训练侧规则以训练设计为准） |

## 目录

- [3.0 数据入口与内转换边界](#30-数据入口与内转换边界)
- [4.0 采集端 schema 与时间戳语义（与采集程序对齐）](#40-采集端-schema-与时间戳语义与采集程序对齐)
- [4.1 七层数据结构](#41-七层数据结构)
- [4.2 时间基准](#42-时间基准)
- [4.3 episode 级与事件级信息（JSONL v2）](#43-episode-级与事件级信息jsonl-v2)
- [6.3 结果与失败原因](#63-结果与失败原因)
- [7.0 QC 前置闸门](#70-qc-前置闸门)
- [7.2 输入、机器人 profile 与同步](#72-输入机器人-profile-与同步)
- [11.1 标注 JSONL v2](#111-标注-jsonl-v2)
- [11.2 QC 派生包](#112-qc-派生包)
- [11.3 单 episode QC 报告](#113-单-episode-qc-报告)
- [11.4 绑定、可复现与过期判定](#114-绑定可复现与过期判定)
- [11.5 审核记录与 submit 的 review 上下文](#115-审核记录与-submit-的-review-上下文)
- [11.6 版本清单](#116-版本清单)
- [12. 与 VLA 训练的接口](#12-与-vla-训练的接口)
- [未迁入章节与替代出处](#未迁入章节与替代出处)

---

## 3.0 数据入口与内转换边界

采集端提交的是**原始 HDF5 数据**，不是 LeRobot。平台先把 HDF5 作为不可变归档源包入库，再通过受版本化的 Worker 转换任务生成 LeRobot v3 派生包；标注、预览、QC 和训练只消费转换成功的 LeRobot 包。

本文后续所称“源包”特指供标注和 QC 使用的 LeRobot 派生包；HDF5 称为“归档源包”，避免把两种输入混为同一个版本。

- HDF5 源包保留原始文件、采集元数据、校验摘要和采集端版本信息，平台不改写其字节内容。
- HDF5 → LeRobot 是确定性的内部转换：输入 HDF5 版本、转换器版本、映射配置、标定/机器人 profile 都进入任务指纹和输出血缘。可复现性以规范化后的 LeRobot 内容摘要及 episode 映射为准；文件字节摘要仍用于完整性校验，不要求编码容器的非语义元数据也逐字节相同。
- 转换器必须完成数据集结构、episode 划分、时间戳单调性、跨流长度/时间覆盖、视频引用和必要字段检查；任一检查失败都不发布 LeRobot 正式版本。
- 转换必须固定 HDF5 episode 标识到 LeRobot `episode_index` 的映射，并把映射表写入转换报告；同一源版本和同一配置重跑不得重新编号。字段名、dtype、shape、单位、采样频率、坐标系、视频编码和相机/状态/动作引用都必须由 robot profile 显式声明，禁止按列名猜测。
- 阻断级问题（episode 无法解析、时间戳缺失/乱序、必需流长度不一致、单位或坐标系未知、视频引用失效）使整个转换任务失败；非阻断告警（可解释的缺帧、可选传感器缺失）写入报告并随 LeRobot 版本发布。告警不得被静默丢弃，后续 QC 按 profile 决定是否进入 REVIEW。
- 转换成功后发布一个新的 LeRobot 派生包/版本，并记录 `source` 指向 HDF5 源包版本；转换报告和警告作为派生元数据保存。HDF5 与 LeRobot 不能通过覆盖或重写相互替代。
- 转换失败属于“标准化失败”，不等同于事件 QC 的 `REJECT`：失败任务保留错误、日志和输入摘要，不能进入标注队列；修复映射或转换器后必须创建新的转换任务。
- 只有 LeRobot 派生包达到 `READY`，且其转换报告没有阻断级问题，才允许创建预览任务和进入后续生命周期。

---

## 4.0 采集端 schema 与时间戳语义（与采集程序对齐）

本节以采集程序为唯一真源：仓库 `~/yc/deep-robotics-teleoperate`，分支 `record`，提交 `02bae68`；
说明文档 `src/dr02_pro/docs/RECORDING_CN.md`；写入实现 `src/dr02_pro/state_machine/src/recording_manager.cpp`；
状态与夹爪映射 `src/dr02_pro/state_machine/state/teleoperation_state.hpp`；
URDF 与末端 frame `src/dr02_pro/manipulation/src/dr2_arm_ik.cpp`。
字段名、维度顺序、单位与时间语义**只能来自采集代码与其版本注册表，不得从数据里猜**。

**16 维状态/动作顺序（权威）**：`左臂 7、左夹爪 1、右臂 7、右夹爪 1`，即索引 `0–6` 左臂关节、`7` 左夹爪、
`8–14` 右臂关节、`15` 右夹爪；颈、腰、腿**不写入**本数据协议（采集端 `qpos[i] = joint_pos_(3+i)`、
`qpos[8+i] = joint_pos_(10+i)`）。双臂 `qpos` 是**关节实测位置**，双臂 `action` 是**实际发布的滤波后位置目标**。

**夹爪语义（CR1 约定，归一化 0–1，1 = 张开）**：

```text
qpos[7] / qpos[15]   = 1 - clamp(hand_feedback / 1000, 0, 1)   # 有夹爪反馈时取实测；尚未收到反馈时暂用最近的 action
action[7] / action[15] = 1 - clamp(grip, 0, 1)                 # Pico grip 指令
```

因此“空抓闭合值”接近 0，**闭合平台明显大于 0 即夹到了物体**——这是不需要视觉与标定的 GRASP 首选证据（证据与检查口径见[多模态质检设计](annotated-multimodal-qc-design.md) §4）。
真实数据侧验证：`data/episode_386.hdf5` 的 `qpos[7] ∈ [0.407, 1.000]`、`qpos[15] ∈ [0.377, 1.000]`，
全程未回到 0，说明两次闭合都夹到了物体；`action[7]/action[15]` 只有 0/1 两个取值，是 grip 指令的开关量。

**时间戳（权威）**：时钟源是**采集主机的 wall clock、毫秒**（`WallNowMs()` / `WallTimestampMs()`，
`std::chrono::system_clock`），不是传感器硬件时钟，也不是曝光中心。三种时刻必须分开：


| 字段                                 | 语义                                                                                    |
| ------------------------------------ | --------------------------------------------------------------------------------------- |
| `observations/timestamps`            | 本行的**对齐键**：三路图像同步后该行的帧时刻（当前实现取三路中最小的“到达/轮询”时刻） |
| `observations/state_timestamps`      | 与本行匹配的那帧机器人状态的时刻                                                        |
| `observations/state_time_offset_ms`  | `state − image`，单位 ms                                                               |
| attributes`state_image_match_policy` | 匹配策略声明（当前为`nearest_received_publish_timestamp`）                              |

同步窗：三路图像最大同步偏差 **20 ms**，超差时丢弃最早一路并重新同步；相机连续 2 s 无有效帧判定掉线
（采集端常量 `kSyncToleranceMs = 20 ms`、`kCameraStallMs = 2000 ms`、`kCameraRetryMs = 2000 ms`）。
`fps = state_fps = 30`，相机 640×480 RGB8 30 FPS。
`observations/control_mode` 与 `observations/gate` 也是采集端字段（见 §4.1 L4）；`control_mode` 的
`meaning` 属性由采集端写入（`0=policy, 1=teleop_intervention, 2=policy_release`），
**但当前实现恒写 1**，`gate` 恒写 0，因此不得据单帧值推断控制模式。

**采集器版本注册表（必填）**：字段集随版本变化，内转必须按版本分支，并在转换报告中记录版本号与内容摘要。


| 版本                          | 来源                                                                                       | 关键差异                                                                                                                                                                                                                                                        |
| ----------------------------- | ------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `recorder-v0`（record 分支）  | `recording_manager.cpp`（`02bae68`）                                                       | 有`timestamps` / `state_timestamps` / `state_time_offset_ms` / `gate` / `depth_enabled`（恒 0）；**无**力传感器，**无**深度数据集                                                                                                                           |
| `recorder-v0-force`（本样本） | `data/episode_386.hdf5`（与 `~/yc/audit_tools/data/episode_386.hdf5` 同 md5 `a72f03d5…`） | **有** `force_sensor_100hz/{raw,data,bias,time_ms,bias_valid}`（100 Hz 六维力/力矩）与逐帧匹配值 `observations/force_sensor*`、`depths/cam_d435`（uint16，`depth_scale_m = 0.001`）；**缺** `timestamps` / `state_timestamps` / `state_time_offset_ms` / `gate` |
| 数据契约 v1（目标）           | `~/yc/docs/数据闭环-数据契约.md`、`数据闭环-文件规格.md`                                   | 显式声明`timestamps` 是 `t_capture` 还是 `t_host_arrival`、episode sidecar 必填字段、`calib/current.json` 标定指纹、`collection_mode ∈ {teleop_only, hil_intervention, policy_eval}`                                                                           |

**不可采信的东西**：某版本若缺少 `observations/timestamps`，就**没有**采集端声明的对齐键（如 `recorder-v0-force`）。
此时只能按版本注册表声明的替代时间源重建，并在转换报告中按“非规范时间轴”标记（§4.2）；
不得先按 fps 生成时间轴、再声称它是源时间戳。

---

## 4.1 七层数据结构


| 层 | 内容                                                                                   | 来源                                                                                                                                                                                                                                                                                        | 存放位置                                                     | 状态                                                                                                                                      |
| -- | -------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------- |
| L0 | Episode 元数据：时长、相机身份、采集器版本、场景（机器人/环境/任务**当前不在文件内**） | 采集程序实际写入：attributes`fps`/`state_fps`/`episode_len`/`result`/`sim`/`depth_enabled`/`state_image_match_policy`；相机名与序列号在采集代码内硬编码；机器人型号／工位／任务／标定按数据契约用 sidecar 与 `calib/current.json` 补（§4.0）                                               | HDF5 归档源 + LeRobot 派生包的`raw` 条目 + sidecar           | 部分可用；缺失项**不得**用“未知”冒充正常值                                                                                              |
| L1 | 任务指令（task instruction） | 采集器 `recorder-v0` 不写任务文本。真实任务以采集流程/工位记录为依据；当前转换器可接收 task 参数，但参数不能独立替代真实任务证据，须人工核对并保存来源与依据。sidecar 自动传递待实施 | LeRobot task 元数据、转换报告来源与 `instruction.source`（v2，§4.3，三者不混同） | 缺指令可继续标注/QC，R23 只提示；训练须补齐真实指令与核验依据，否则阻断 |
| L2 | 语义事件：SUBTASK 与阶段事件                                                           | 人工                                                                                                                                                                                                                                                                                        | `annotations/lerobot_events/`（v1 已实现，v2 已实现）        | v1/v2**已实现**                                                                                                                           |
| L3 | 证据/状态：夹爪、接触、物体跟随等                                                      | 自动（Worker）                                                                                                                                                                                                                                                                              | QC 派生包                                                    | 已实现                                                                                                                                    |
| L4 | 连续低层动作与观测 +**控制来源**（`control_mode` / `gate`）                            | HDF5 原始数据按 §4.0 的 16 维顺序与 CR1 夹爪映射转换；`control_mode`/`gate` 随行保留，并在 episode 级升格为 `collection_mode`（数据契约 C2.6）                                                                                                                                             | LeRobot 派生包`data/*.parquet`、`videos/`；HDF5 仍作为归档源 | 内转换后可用；单帧`control_mode` 在当前采集器恒为 1，**只有 `collection_mode` 可信**                                                      |
| L5 | 结果与失败原因                                                                         | **内转映射 + 人工复核**：采集程序写入 attributes `result`（当前恒为 `"success"`，只表示“正常结束并保存”，不是任务成功判定）与 `sim`；内转把它映射为 `outcome` 初值并保留 `result_raw`，`sim = true` 直接进仿真隔离池；人工只复核并补 `failures[]`                                         | v2 的 episode 记录（§4.3）                                  | **v2**                                                                                                                                    |
| L6 | QC 结果与审核记录                                                                      | 自动 + 人工                                                                                                                                                                                                                                                                                 | QC 结果：QC 派生包；审核记录：引擎状态（权威）+ QC 包快照    | 已实现                                                                                                                                    |

---

## 4.2 时间基准

- 全部标注、证据与 QC 时间使用**整数微秒、自 episode 起点计**，与标注设计一致。**不使用浮点秒**。注意**表示精度 ≠ 测量精度**：采集端时钟是主机 wall clock、毫秒（§4.0），真实测量分辨率是 1 ms，且同步不确定度由采集器声明（匹配窗 20 ms；数据契约 C1.3 要求 `state_time_offset_ms ≤ 0` 且 `|offset| ≤ 20 ms`）。任何容差都不得小于这个不确定度。
- 事件区间为半开区间 `[start_us, end_us)`：相邻事件“前一个的 end = 后一个的 start”是合法的紧邻，不是重叠。
- **帧时间轴必须来自原始数据的时间戳**：内转读取 `observations/timestamps`（该行的对齐键）建立 LeRobot 帧时间轴，读取 `observations/state_timestamps` 与 `observations/state_time_offset_ms` 作为同步证据；**禁止按 fps 重建时间轴**，也禁止把主机到达时刻（`t_host_arrival`）当作曝光中心（`t_capture`）——数据契约 C1.1/C1.2 要求二者分开声明。自动证据时刻同样落在该时间基准上。跨流（相机/状态/动作）同步偏移由机器人 profile（§7.2）记录并在特征提取时修正，不回写标注。
- 只有当该采集器版本**没有**对齐键时（§4.0 的 `recorder-v0-force`），才允许按版本注册表声明的替代时间源重建；此时转换报告必须标记“非规范时间轴”，并把替代来源与误差上界写入 `provenance`，QC 对该版本按 R21 视为“时间基准待人工确认”。
  **实测（本样本）**：`recorder-v0-force` 的替代来源是 `observations/force_sensor_time_ms + force_sensor_age_ms`（重建后逐帧墙钟单调递增、跨度 15.949 s、等效 29.908 Hz、与理想 33.333 ms 网格最大偏差 25.7 ms），**不是** fps 网格；`age_ms ∈ [−21, +20] ms` 即该重建的误差上界。
- 训练侧按帧使用时，把 `[start_us, end_us)` 映射为帧区间 `[i_s, i_e)`（`i_s` 为首个时间戳 ≥ `start_us` 的帧，`i_e` 同理），见 §12。
- episode 被重新裁剪时，事件时间须按偏移整体迁移并重跑 QC；本契约不支持“静默沿用旧时间”。

---

## 4.3 episode 级与事件级信息（JSONL v2）

v1 只有事件，没有 episode 级字段，也没有 `arm`/`object_id`。v2 把这些信息放进**强类型字段**，不再借用标签或点事件表达（字段定义见 §11.1）：


| 信息           | v2 位置                                                                               | 校验                                          |
| -------------- | ------------------------------------------------------------------------------------- | --------------------------------------------- |
| 任务指令修正   | episode 记录`instruction`（`text`、`lang`、`source`）；为空表示沿用 LeRobot task 文本 | 仅在指令与实际行为不符时填写                  |
| 任务结果       | episode 记录`outcome ∈ {success, partial_success, failure, ambiguous}`               | 必填，缺失为 R18                              |
| 失败原因       | episode 记录`failures[]`，每项 `reason`（受控词表）与可选 `at_us`                     | 结果为失败/部分成功时至少 1 项（R18）         |
| 子任务（语言） | `interval` 事件，标签 `子任务`，`note` 写自然语言子指令；可与阶段事件重叠             | 阶段事件应落在某个子任务内（R19，可选）       |
| 机械臂归属     | 事件`attrs.arm ∈ {left, right, both}`；缺省为单臂/未区分                             | 互斥性按臂判定（R04）                         |
| 关键物体       | 事件`attrs.object_id`                                                                 | 同一抓放链上的`object_id` 应一致（R22，可选） |
| 事件置信度     | **不记录**。V1.0 的 `label_confidence` 无定义且无下游使用，取消                       | —                                            |

- 结果与失败原因由**服务端固定词表**校验，不占用 64 个标签预设名额；标签预设只剩阶段事件与 `子任务` 等，约 8 个（臂归属不再翻倍标签）。
- v1 历史标注没有 episode 记录：读取时上转换为 `outcome=null`、`attrs` 缺省，QC 按 R18 要求补齐；不回写历史版本。
- **内转对结果字段的映射（已决，2026-10-09）**：采集端 attributes `result` → `outcome` **初值**，同时保留 `result_raw` 与 `outcome_source = recorder`；由于当前采集器只会写 `"success"`，该初值只等价于“正常结束”，**必须由人工复核确认任务结果**；`sim = true` → 直接标记 `sim` 隔离池，不得进入训练池；`failures[]` 只能由人工填写。
- **任务指令来源（已决，2026-10-09；现行解释补充于下段）**：`instruction.source` 取值为 `{annotator, dataset, station_sidecar}`；`dataset` 仅当派生包内确实存在任务文本时可用。采集器 `recorder-v0` 不写任务文本（§4.0），不能将该文本声明为采集器直接提供；人工核验来源与转换报告来源分别保留。**采集端补齐前允许占位（已决，2026-10-09）**：`instruction` 为空时不阻断标注与 QC（R23 只提示），但不满足训练准入；补齐后生成新版本。

**现行补充（2026-10-15）**：当前转换器接收转换参数中的 task 文本，在转换报告 provenance 中
记录 `instruction_source="task_parameters"`（见 [HDF5 转换器](../worker/sp_worker/hdf5_lerobot.py)）。
它只描述转换输入来源，不独立证明任务真实。标注 API 的 `instruction.source` 仍仅为
`annotator`、`dataset`、`station_sidecar`，不新增 `task_parameters` 枚举；派生包存在 task 文本
可以解释 `dataset` 来源，但不能单凭字符串存在满足训练准入。
过渡阶段须人工核对真实任务记录、原文及英文版本，保存任务来源、核验人员、时间和依据；
缺指令可继续标注/QC，训练仍阻断。sidecar 自动传递尚未接入，详见[训练设计](training-pipeline-design.md)。

---

## 6.3 结果与失败原因

写入 v2 episode 记录的 `outcome` 与 `failures[]`（§4.3）。结果四值：`success`、`partial_success`、`failure`、`ambiguous`。失败原因使用受控词表：

```text
missed_grasp  slip  wrong_object  wrong_place  collision  occlusion
out_of_reach  planning_error  operator_error  hardware_error  unknown
```

---

## 7.0 QC 前置闸门

> **通道说明**：旧模式 QC 作为 **Worker 转换任务**运行（转换器 `lerobot-event-qc`）：经公开 API 读取已发布的
> LeRobot 派生包 `raw` 与 JSONL，产出 QC 派生包；不直接读取 HDF5，也不访问数据库或 ChunkStore。
> 本节闸门只约束该通道的任务创建；新模式的质检流转（提交即建立轮次）由
> [多模态质检设计](annotated-multimodal-qc-design.md) §7 与
> [标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)承接，两者不互相替代。

QC 任务创建时必须验证输入版本是由 HDF5 内转换产生的 READY LeRobot 版本，并读取其转换报告。QC 包的 `source.package_id/version` 指向被检的 LeRobot 版本，LeRobot 版本自身的 `source` 再指向 HDF5 归档源；必须同时存在 `hdf5_digest` 与 `lerobot_digest`，并记录转换器和映射配置版本，且 episode 数量与索引一致、时间戳检查通过。缺任一项时在任务创建前拒绝请求并返回“未标准化”原因；它不是 QC 的第四种判定，也不进入 PASS/REVIEW/REJECT 聚合。

---

## 7.2 输入、机器人 profile 与同步

LeRobot 的列语义因机器人而异，QC 不能猜。每份 profile 必须**从采集代码派生**（§4.0），**不得从列名推断**：每个（采集器版本 × 机器人型号 × 采集配置）维护一份 **robot profile**，随 `robot_profile_version` 版本化：


| 内容     | 说明                                                                | 采集侧依据（必须对齐，§4.0）                                                                                                                                                                                                                                           |
| -------- | ------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 信号映射 | 哪些列是关节、夹爪开度/指令、末端位姿；单位与零点                   | 16 维顺序＝左臂 7 + 左夹爪 1 + 右臂 7 + 右夹爪 1，腰部不写；`qpos` = 关节实测、`action` = 发布目标（§4.0）                                                                                                                                                             |
| 夹爪语义 | 开度范围、闭合方向、“空抓闭合值”（用于判别是否夹到物体）          | CR1 映射`1 - clamp(x/1000, 0, 1)`，**1 = 张开、0 = 闭合**；未收到夹爪反馈时 `qpos` 暂用最近 `action`                                                                                                                                                                    |
| 力/力矩  | 传感器类型、采样率、零点与零偏有效性                                | `recorder-v0-force`：`force_sensor_100hz/{raw,data,bias,bias_valid,time_ms}`，100 Hz 六维 F/T，逐帧匹配值在 `observations/force_sensor*`；`recorder-v0` 无此传感器                                                                                                      |
| 末端位姿 | 用哪套 URDF、锁了哪些关节、末端 frame 与工具偏置                    | 采集程序用 pinocchio +`deep_robotics_model/DR02/urdf/pro/DR02-pro.urdf`（可用 `DR02_PRO_TELEOP_URDF` 覆盖），锁 17 个关节（颈/腰/双腿），末端 frame `L_ee`/`R_ee` = `left/right_wrist_x_joint` + Z 轴 0.15 m 工具偏置；**QC 必须用同一 URDF 版本与同一 frame 定义复算** |
| 同步偏移 | 相机相对状态/动作的时延，及其不确定度上界                           | 采集器匹配窗**20 ms**，`state_time_offset_ms = state − image`（数据契约要求 ≤ 0 且 `abs(offset) ≤ 20 ms`）；`state_image_match_policy` 由采集端声明                                                                                                                  |
| 采样周期 | 各流`Δt`，决定测量精度与匹配粒度                                    | `fps = state_fps = 30`；相机 640×480 RGB8 30 FPS                                                                                                                                                                                                                       |
| 相机身份 | 相机名 ↔ 序列号 ↔ 安装位置                                        | 采集代码内硬编码（左腕 D405 / 右腕 D405 / 头部 D435）；标定必须按序列号绑定（`calib/current.json`）                                                                                                                                                                     |
| 标定     | 相机–机器人外参（做末端–物体距离所必需），记`calibration_version` | **不在采集数据内**；缺失时 V 类证据判为**不可用**，不得降级猜测                                                                                                                                                                                                         |

profile 变更必须版本化并触发受影响的 episode 重跑（§11.4）；profile 与采集器版本不匹配时，内转**直接拒绝**，不做“尽力解释”。

> **口径说明（2026-11-24 整理）**：本节只保留 robot profile 必须声明的字段。旧方案随后给出的
> 同步质量硬拒绝口径（`|state_time_offset_ms| > 20 ms`、实际采样周期相对偏差 25%、掉帧率
> 3%/10% 分别判 REVIEW/REJECT）属旧模式阈值与整集硬拒绝规则，已由
> [多模态质检设计](annotated-multimodal-qc-design.md) §4、§8 改为按版本化配置测量与人工复核；
> 本文不再复述这些阈值。采集器声明的 20 ms 匹配窗仍是事实（§4.0），但不等于已测得的误差上界。

---

## 11.1 标注 JSONL v2


| 项         | v1（已实现）                                                                                  | v2（已实现，向后兼容）                                        |
| ---------- | --------------------------------------------------------------------------------------------- | ------------------------------------------------------------- |
| 路径       | `annotations/lerobot_events/v1/episode-NNNNNN.jsonl`                                          | `annotations/lerobot_events/v2/episode-NNNNNN.jsonl`          |
| 首行       | 无（每行一个事件）                                                                            | **一条 episode 记录**，总是存在（即使事件为空）               |
| 事件字段   | `schema_version, episode_index, event_id, kind, label_id, label_name, start_us, end_us, note` | 同左，增加`record:"event"` 与可选 `attrs`                     |
| 已提交空集 | 零字节 Blob                                                                                   | 仅含 episode 记录一行；“已提交”仍由 Manifest 条目存在性表达 |
| 排序       | `(start_us, end_us, event_id)`                                                                | episode 记录在首行，其后事件按同一键排序                      |

episode 记录：

```json
{"schema_version":2,"record":"episode","episode_index":7,
 "ontology_version":"event_v2.0",
 "instruction":{"text":"把红色杯子放到盒子里。","lang":"zh","source":"annotator"},
 "outcome":"failure",
 "failures":[{"reason":"missed_grasp","at_us":5200000}]}
```


| 字段               | 约束                                                                                                                                                                                                                                                                                                                  |
| ------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ontology_version` | 可选，≤64 字符；记录标注时依据的本体/规范版本                                                                                                                                                                                                                                                                        |
| `instruction`      | 可选；`null` 表示沿用 LeRobot task 文本（派生包内也无 task 文本时即“待补齐占位”，不阻断标注与 QC）。`text` ≤1 KiB（UTF-8），`lang` ≤16 字符，`source ∈ {annotator, dataset, station_sidecar}`（§4.3：采集器 `recorder-v0` 暂不写任务文本，故 `dataset` 仅当派生包内确有该文本时可用；采集端补齐后沿用同一路径） |
| `outcome`          | `success / partial_success / failure / ambiguous / null`。服务端接受 `null`（旧客户端兼容），QC 按 R18 要求补齐；工作台界面将其设为必填                                                                                                                                                                               |
| `failures[]`       | ≤16 项；`reason` 取 §6.3 固定词表；`at_us` 可选，须在 `[0, duration_us]`                                                                                                                                                                                                                                            |

事件 `attrs`（可选）：`arm ∈ {left, right, both}`；`object_id` 为 ≤64 字符的 `[A-Za-z0-9_.:-]` 串。**未知键或非法值返回 422 `invalid_annotation`**，新增键须升 `schema_version`，避免自由字段退化成垃圾桶。

事件 `label_id` / `label_name`（v2，2026-12-09）：草稿里 `label_id` 可省略，缺省表示该事件的片段标签尚未提升为
项目标签，标签文本由 `note` 承载；正式提交要求每个事件都已提升（未提升返回 409 `label_not_promoted`），
因此**已发布 JSONL 的 `label_id` 与 `label_name` 始终非空**。不新增键，`schema_version` 保持 2。

单个 episode 的上限沿用现状：≤500 事件、正文 ≤1 MiB、备注 ≤512 字节；episode 记录不计入事件数。

**实现约束（原「与现有实现的衔接」；三项均已落地，仍是契约）**：

- JSONL 解析/序列化必须在草稿校验与提交序列化两端同时覆盖字段白名单：**事件上的未知键（如 `attrs`）不得只在提交时被静默丢弃而草稿原样保留**（会出现“草稿里有、发布后没有”）；未知键在草稿阶段即返回 422。
- 草稿记录必须能承载 episode 对象：claim、草稿 PUT、`GET …/annotation/episodes/{e}` 响应与标注设计 §4.4 的持久化行都要有 `episode` 对象。
- v1“已提交空集 = 零字节 Blob”与 v2“首行总是 episode 记录”不兼容：读取、容量公式（“未出现过的 episode 数”）与 `ANNOTATION_PATH_PREFIX` 单前缀配置都要支持 v1/v2 双路径。

**HTTP 面的向后兼容扩展**（已并入[标注设计](lerobot-annotation-design.md) §5 与 [HTTP API](api.md)）：

- `GET .../annotation/episodes/{e}`、`claim` 响应增加 `episode` 对象；由 v1 文件读出时各字段为 `null`（上转换，不写回）。
- `PUT .../draft` 请求增加可选 `episode` 对象；缺省表示保持现有草稿的 episode 记录（新草稿由最新已发布内容初始化）。旧客户端不受影响。
- 服务端提交**一律写 v2**。

**迁移策略（惰性）**：已存在的 v1 文件不批量改写。某 episode 下一次被提交时，新 Manifest 写入该 episode 的 v2 条目，**同时从新 Manifest 移除其 v1 条目**——条目数不增加，旧版本仍可读（版本不可变）。读取优先 v2 条目，缺失时回退 v1 并上转换。`v2` 命名空间若已被非本功能内容占用，沿用 v1 的“能力检查报冲突、不覆盖用户文件”规则。

---

## 11.2 QC 派生包（已实现）

> **节内引用说明（2026-11-24 整理）**：本节固定 QC 派生产物的**文件布局与索引字段**。文中出现的
> §8.3（三态判定流程）、§9.5（审核优先级）、§10.2（抽检与置信区间口径）与 `§683`/`§728`/`§730`/`§742`
> 等行号引用属旧方案已删除章节，现行口径见
> [多模态质检设计](annotated-multimodal-qc-design.md)与
> [标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)。`episodes[].score` 沿用旧评分口径
> （核心事件最差 `S_event` × 100），只是历史报告的展示字段，**不是现行判定门槛**。

QC 结果不写进源包，而是与预览包同样的做法——**独立派生包**，其 `source` 指向被检的源包版本。理由：避免 QC 重跑推进源包版本；避免给源包 Manifest 增加每 episode 一条目而逼近 `MAX_MANIFEST_ENTRIES`；QC 重跑属于派生数据，生命周期不同于标注本身。
**审核记录的权威存储在引擎状态**（§11.5），因为它必须与源包新版本原子提交，而派生包是另一个包；`qc/reviews/` 只是 QC Worker 经 API 读取审核记录后导出的快照，用于让 QC 包自包含、可复现，也方便离线分析。

```text
meta/info.json                       raw   （引用源 Blob，仅作锚点，不复制字节）
meta/storage-platform/provenance.json auxiliary （HDF5 来源、转换器/映射版本、摘要、校验报告）
qc/index.json                        auxiliary
qc/episodes/000007.json              auxiliary   （每 episode 一份 QC 报告）
qc/reviews/000007.jsonl              auxiliary   （审核记录快照，非权威；阶段 C）
qc/sampling.json                     auxiliary   （抽检与置信区间报表；阶段 C）
qc/features/000007.json              auxiliary   （降采样特征序列；阶段 D）
```

QC 包沿用预览包模式，因此预览包校验的已知缺口会原样复制，QC 包创建时必须补齐：READY 前比对索引 `source.package_id/version/raw_digest` 与被检版本，核对派生包版本的 `source`，路径与 Manifest 条目一一对应；孤儿派生包（任务失败后已发布的包）要有回收或复用规则。

条目数上限约 `2 + episode_count × (1~3)`，创建前按 `MAX_MANIFEST_ENTRIES` 检查，容量不足按现有 413 语义拒绝。

`qc/index.json`（`schema_version=1`）：

```json
{"schema_version":1,
 "source":{"package_id":"<32hex>","version":6,"manifest_digest":"<64hex>","raw_digest":"<64hex>","hdf5_source":{"package_id":"<32hex>","version":3,"hdf5_digest":"<64hex>"},"lerobot_digest":"<64hex>"},
 "ontology_version":"event_v2.0","binding_digest":"<64hex>",
 "template_versions":{"pick_place_single_arm":"tpl_v1"},
 "qc_rule_version":"qc_v2.0","extractor_version":"fx_v1.3",
 "robot_profile_version":"robot02_v3","calibration_version":"cal_2026-09",
 "worker":{"lerobot_lib":"<ver>","ffmpeg":"<ver>"},
 "episodes":[{"episode_index":7,"decision":"REVIEW","score":87,
              "annotation_digest":"<64hex>","outcome":"success","priority":"P0"}]}
```

`episodes[]` 字段语义：

- `score`：该 episode 的 **QC 分**，`round(核心事件最差 S_event × 100)`（0–100）；`null` 表示没有可用的核心事件分。
  **越低越不确定**，审核队列在同一优先级内按它升序（§9.5「最不确定的先审」）。
- `priority`：`P0`（物理冲突）/ `P1`（边界严重）/ `P2`（其余）。`REJECT` 走隔离池分支（§8.3 流程图），
  **不属于**这三档分级，队列中按 `P2` 参与同级排序。
- `decision`：`PASS` / `REVIEW` / `REJECT`（三态判定见 §8.3）。

`qc/sampling.json`（`schema_version=1`，阶段 C）是抽检与置信区间报表，由 QC Worker 用索引行 +
审核记录快照生成（§10.2）：

- `stage` 与 `ratios`：抽检档位与比例。`auto`=稳定期 5%/20%，冷启动按（机器人 × 任务）分组的
  **前 100 条全量**；`new_robot_high_risk`=20%/30%；`rule_change`=20%/20%。任务参数可覆盖
  （`pass_ratio`/`reject_ratio`/`new_robot`/`high_risk`/`rule_change`）。
- `pools`/`selected`/`blind`：`PASS`/`REJECT`/`REVIEW` 池大小、按分层与贴阈值过采样抽中的
  episode（§10.2），以及盲审标记（人工审核面上按 10% 隐藏自动证据，§9.5）。名单缺失
  （无 QC 包、旧 QC 包没有 `qc/sampling.json`、报表没有 `blind` 字段）时按 10% 回退口径处理，
  审核队列页与标注工作台共用同一份纯逻辑（`web/src/annotation/model.ts::resolveBlindSet`）；
  名单**读取失败**（网络/503/版本或 Blob 读不到）不是"非盲审"，工作台按"未确定"隐藏全部
  自动证据并给出重试，绝不据失败结论展示证据。
- `blind_seed`/`arms`：盲审**随机分派**的种子与两臂偏差比较。种子默认由本批标注摘要派生
  （同一输入可复现对账，但对审核员不可预测；固定步长会把"谁被盲审"变成可绕过的规律），
  可用任务参数 `blind_seed` 覆盖；`arms = {blind, open}` 给出隐藏证据臂与开放臂各自的
  已审/误差计数，用于检验"自动证据是否影响了评审结论"（§9.5）。
- `audited`/`errors`：来自**人工审核记录**（权威在引擎状态）——PASS 池的误差=最新决策 ∈
  `{ADJUST, RELABEL, REJECT_DATA}`（漏检）；REJECT 池的误差=最新决策为 `ACCEPT`（误杀）。
  只有**本轮有效**的审核才计入：① 绑定本轮——最新记录的 `qc_ref.annotation_digest` 等于该
  episode 当前标注摘要（§728；换规则/改标注后旧结论不计）；② 独立——`reviewer_id` 与
  `annotator_id` 非空且不同（§730 默认自审不计）；③ 已终结——`ACCEPT/ADJUST/RELABEL/REJECT_DATA`。
- `pending`：未计入统计的审核按原因单列 `{escalate, unbound, self_review}`——`escalate` 是
  未决（§742）。**零有效样本时 `miss_rate_upper_95` 为 `null`、验收判"样本不足"**，不能把
  "全 ESCALATE / 全未绑定"算成 0 错达标。
- `miss_rate_upper_95`/`false_kill_rate_upper_95`：漏检率与误杀率的 Wilson 95% 置信上界；
  `acceptance.target_upper` 给出验收标准（默认 2%）与是否达标（`miss_rate_ok`/`false_kill_rate_ok`）。
  样本量不足时上界偏高——按 §10.2 的"先定标准再反推样本量"处置。
- `layers`：按（任务 × 机器人 × 操作员）分层的池/抽中/已审计数；`adjust_basis`：按修正依据
  统计（训练边界模型只用 `visual`，§9.5）。操作员取该 episode 最近一次提交者（`annotator_id`）。

---

## 11.3 单 episode QC 报告

> **适用范围（2026-11-24 整理）**：本节是旧模式 `schema_version=1` 的单集 QC 报告格式，仍用于读取
> 历史报告与旧 QC 任务产物；新模式的 `schema=2` 报告字段见
> [多模态质检设计](annotated-multimodal-qc-design.md) §7.2。报告中的 `scores`、`s_event`、`_s_event`
> 是旧评分口径的展示量，旧评分规则已被取代，不得作为现行判定依据；文中 `§683` 为旧稿行号，已失效。

```json
{
  "schema_version": 1,
  "episode_index": 7,
  "annotation_digest": "<64hex>",
  "decision": "REVIEW",
  "priority": "P0",
  "scores": {"structure": 100, "temporal": 91, "physical": 82, "logic": 100, "completeness": 100},
  "events": [
    {"event_id": "<uuid>", "event_type": "GRASP", "arm": "left",
     "s_event": 0.91, "classes_available": ["G", "P"],
     "start_error_ms": 40, "end_error_ms": -20, "temporal_iou": 0.93,
     "evidence": {"start_us": 3340000, "end_us": 3820000, "markers": {"contact_candidate_us": 3550000}}}
  ],
  "issues": [
    {"rule": "R12", "event_id": "<uuid>", "event_type": "PLACE", "severity": "P0",
     "s_event": 0.58, "reason": "目标距离未下降",
     "jump_to_us": 7400000, "window_us": [7000000, 8200000]}
  ]
}
```

报告内另有下划线前缀的**内部键**：它们不属于上面的文档化 schema，客户端不得依赖——
`_reasons`（判定原因列表）、`_hints`（**提示级**问题文案，如 R23 的 `instruction_pending`——
它们**不**参与判定，只在报告里可见，见 §683）与 `_s_event`（episode 级 QC 分＝核心事件最差 `S_event`，0–1；
`qc/index.json` 中该 episode 的 `score` 即由它取整得到，见 §11.2）。

---

## 11.4 绑定、可复现与过期判定

每条 QC 结果的**缓存键**（内容寻址）：

```text
(hdf5_digest, lerobot_digest, raw_digest, episode_index, annotation_digest,
 ontology_version, binding_digest, template_version,
 qc_rule_version, extractor_version, robot_profile_version, calibration_version)
```

- `annotation_digest` 为该 episode 在源包 Manifest 中 JSONL 条目的内容摘要（“已提交空集”与“未提交”是不同取值）。
- 任一部分与当前不符 → 该 episode 的 QC 结论**过期**，判 R21，须重跑；未过期的 episode 直接复用，**重跑只针对变化的 episode**。
- QC 任务幂等键由（项目、源包、源版本、`qc_rule_version`、`ontology_version`、`robot_profile_version`、episode 集合）派生，沿用转换任务“同键返回同一任务”的语义。
- 规则或标定升级后，先在抽检样本上评估影响（有多少 PASS 变 REVIEW），再决定是否全量重跑。

---

## 11.5 审核记录与 `submit` 的 `review` 上下文

**1. submit 增加可选 `review` 上下文**（缺省时行为与现状完全一致）：

```http
POST /v1/packages/{p}/annotation/episodes/{e}/submit
Idempotency-Key: <key>

{"lease_token":"<opaque>","draft_revision":4,"base_episode_published_version":3,
 "review":{
   "decision":"ADJUST","rule_ids":["R06"],"adjust_basis":"visual",
   "reason":"抓取证据在 3.58 s 之后才开始",
   "qc_ref":{"package_id":"<32hex>","version":2,
             "annotation_digest":"<64hex>","qc_rule_version":"qc_v2.0"}}}
```

服务端规则：


| 项             | 规则                                                                                                                                                                           |
| -------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| 决策取值       | `decision ∈ {ADJUST, RELABEL}`；其余决策不得走 submit                                                                                                                         |
| 必须有变更     | 提交内容的摘要必须不同于基准已发布内容，否则 422`invalid_review`                                                                                                               |
| `adjust_basis` | `ADJUST` 必填，`∈ {visual, evidence, other}`                                                                                                                                  |
| 长度           | `reason` ≤512 字节，`rule_ids` ≤16 项                                                                                                                                        |
| QC 新鲜度      | 在 Raft apply 内比较`qc_ref.annotation_digest` 与该 episode **当前**已发布 JSONL 摘要，不符返回 409 `qc_stale`，草稿保留                                                       |
| 服务端填写     | `reviewer_id`（会话）、`annotator_id`（该 episode 上一次提交者）、`old/new_annotation_digest`、`submission_id`、时间；**不接受客户端提供**                                     |
| 幂等           | `review` 计入请求指纹：同键同指纹重放返回原结果，同键不同内容 409 `idempotency_conflict`；幂等键按接口隔离，不得与其它端点共享命名空间（见 [HTTP API](api.md) 幂等约定）                                  |
| 原子性         | 沿用标注设计 §6 的提交顺序：第 4 步“发布新版本、推进包发布头、更新 episode 状态、记录幂等结果”同一次 apply 内**再写入审核记录**；任一失败整体不生效                         |
| 权限           | 与标注相同（项目写权限 + 有效领取令牌）                                                                                                                                        |

**2. 不修改事件的决策用专用记录接口**：

```http
POST /v1/packages/{p}/annotation/episodes/{e}/reviews
Idempotency-Key: <key>

{"lease_token":"<opaque>","decision":"ACCEPT","rule_ids":["R06"],
 "reason":"证据窗口被遮挡，标注无误","qc_ref":{ ...同上... }}
```

`decision ∈ {ACCEPT, REJECT_DATA, ESCALATE}`；响应 201 `{review_id, review_seq, recorded_at}`；错误码 `lease_conflict`、`qc_stale`、`invalid_review`、`idempotency_conflict`。
`GET .../annotation/episodes/{e}/reviews` 按 `review_seq` 升序返回该 episode 的审核记录（分页沿用现有列表约定），供审核界面与 QC Worker 读取。

**3. 持久化**：审核记录是引擎状态中的一类记录，由单条 Raft apply 命令写入并纳入状态快照（与标注设计 §4.4 的其他记录同构）：


| 逻辑记录 | 唯一键                                                | 必要字段                                                                                                                                                                   |
| -------- | ----------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 审核记录 | `(project_id, package_id, episode_index, review_seq)` | `review_id`、`reviewer_id`、`annotator_id`、`decision`、`rule_ids`、`adjust_basis`、`reason`、`qc_ref`、`old/new_annotation_digest`、`submission_id`（可空）、`created_at` |

审核记录**追加不可改**；`review_seq` 按 episode 单调递增。事件级的前后差异不冗余存储，按需用 `old/new_annotation_digest` 读取两个不可变 Blob 计算。

**4. 记录示例**（API 输出与 QC 包快照共用）：

```json
{"schema_version":1,"review_id":"<32hex>","review_seq":3,"episode_index":7,
 "reviewer_id":"<user>","annotator_id":"<user>","created_at":"2026-10-08T10:21:00Z",
 "decision":"ADJUST","rule_ids":["R06"],"adjust_basis":"visual",
 "reason":"抓取证据在 3.58 s 之后才开始",
 "qc_ref":{"package_id":"<32hex>","version":2,
           "annotation_digest":"<64hex>","qc_rule_version":"qc_v2.0"},
 "old_annotation_digest":"<64hex>","new_annotation_digest":"<64hex>",
 "submission_id":"<32hex>"}
```

---

## 11.6 版本清单

每条 QC 结果与每次训练快照都必须记录：

```text
ontology_version        binding_digest         template_version
annotation_tool_version qc_rule_version        extractor_version
robot_profile_version   calibration_version    hdf5_digest
lerobot_digest          raw_digest             annotation_digest
hdf5_to_lerobot_converter_version  mapping_config_digest
lerobot 解析库/FFmpeg 版本（预览已记录）
```

否则半年后无法解释“同一类 episode 为什么在不同批次 QC 结果不同”。

---

## 12. 与 VLA 训练的接口

> **范围说明**：训练准入、快照冻结、划分与停用规则以[训练流水线设计](training-pipeline-design.md)为准；
> 本节只固定标注侧导出必须携带的映射、叠加层语义与血缘引用。

最终训练数据看作：

```text
Episode
├── language instruction            （L1）
├── image observations              （L4）
├── proprioception                  （L4）
├── dense low-level action          （L4）
├── semantic events                 （L2，可选训练信号）
└── outcome / metadata              （L5 / L0）
```

- **事件是叠加层，不绑定任何模型结构。** 标注 JSONL 不改写 LeRobot 原始文件，导出时才按帧展开。
- **帧映射**：导出把 `[start_us, end_us)` 转换为帧区间（§4.2），并同时导出 `ontology_version` 与 `episode` 的 QC 摘要。
- **π0 风格低层 BC/VLA 微调**：事件主要作为 metadata、过滤条件与分析标签；不必成为模型输出。
- **π0.5 风格高层语义 / 分层 VLA**：以 `SUBTASK` 的自然语言 `note` 作为显式的高层训练信号；阶段事件用于过滤与分析。
- **训练快照**：由（包, 版本）+ QC 包版本 + 选择条件（池、判定、结果、`training_value` 阈值）固定。快照只存引用与选择条件，不复制数据；同一快照在版本不可变前提下可重放。
- **训练血缘**：快照还必须引用 HDF5 源包版本、`hdf5_digest`、HDF5→LeRobot 转换器/映射版本和 `lerobot_digest`。训练导出只从 READY 的 LeRobot 派生包读取，不能绕过内转直接读取 HDF5。

---

## 未迁入章节与替代出处

旧方案其余章节**不是现行契约**，不迁入本文。仓库注释中残留的 `方案 §x` 引用按上表映射：
本文已迁入的节号见开头映射表，其余节号一律指旧方案已删除章节，现行依据见下表；不得把旧节号
当作仍存在的文档链接。逐项替代关系如下：

| 旧方案章节 | 处理 | 现行依据 |
| --- | --- | --- |
| §1 方案摘要、§2 设计依据与硬约束 | 丢弃：方案叙事、PI 公开资料转述与契约摘要表 | 契约本体见本文各节；PI 背景不作为平台契约 |
| §3.1 端到端数据流、§3.2 Episode 生命周期 | 丢弃：流程图包含旧 QC 三态判定、审核队列与数据池分支 | 流转与状态以[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)的状态表为准 |
| §5 事件本体（阶段事件、标签预设、任务模板） | 丢弃：六阶段本体、固定转移模板与“整集必需”口径已停用 | [多模态质检设计](annotated-multimodal-qc-design.md) §4、§8；标签与事件字段本身见本文 §4.3、§11.1 |
| §6.1 任务指令写法、§6.2 事件标注步骤、§6.4 标注 SOP | 丢弃：SOP 与写作规范，非数据结构 | 任务指令字段契约见本文 §4.3、§11.1；写法规范如需保留应由标注作业文档承接 |
| §7.1 QC 流水线、§7.3 证据类别、§7.4 证据时间、§7.5–§7.9 五类检查 | 丢弃：事件分、`S_event` 权重、≥2 类证据自动通过、τ 容差与 FSM/完整性判定均已被取代 | [多模态质检设计](annotated-multimodal-qc-design.md) §3–§5、§8（`MM-*` 规则与人工确认口径） |
| §7.2 的 R15 阈值段（25% 采样周期偏差、3%/10% 掉帧率、`abs(offset) > 20 ms` 硬拒绝） | 丢弃阈值与硬拒绝口径；profile 字段声明已迁入本文 §7.2 | [多模态质检设计](annotated-multimodal-qc-design.md) §4、§8（改为按版本化配置测量与复核） |
| §8 评分、判定与数据池 | 丢弃：事件分/门槛、三态聚合流程、数据池矩阵与 R01–R24 规则字典的判定部分 | 判定与去向以[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)与[多模态质检设计](annotated-multimodal-qc-design.md)为准；`R*` 编号仅用于读旧报告（见文首说明） |
| §9 人工审核（流程、决策、界面、质量保障、SOP） | 丢弃：审核流程与界面已重写 | [标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)；审核**记录字段与提交上下文**仍在本文 §11.5 |
| §10 质量度量与抽检（一致性、Wilson 上界、冷启动、训练价值） | 丢弃：指标口径与分层抽检比例不属于标注数据契约 | 抽检与交付门槛见[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)；`qc/sampling.json` 的**字段形状**见本文 §11.2 |
| §11 章首说明、§11.7 QC 任务与 API、§11.8 契约修订清单与前置项 | 丢弃：任务创建/审核写入端点已在 `api.md` 与标注设计成文；§11.8 为已完成的历史清单 | [HTTP API](api.md)、[LeRobot 事件标注设计](lerobot-annotation-design.md)、客户端与转换架构 |
| §13 数据生产闭环、§14 实施路线与实施状态、§15 已决/待决与风险、§16 参考资料、附录 A/B | 丢弃：路线图、状态回填与历史变更记录 | 当前实施状态见[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)、[多模态质检设计](annotated-multimodal-qc-design.md) §11 与[训练流水线设计](training-pipeline-design.md) |

> 迁移只做“抽取 + 改引用”，未重新运行任何测试；本文各节的实现状态以被引用文档与实际代码为准。
