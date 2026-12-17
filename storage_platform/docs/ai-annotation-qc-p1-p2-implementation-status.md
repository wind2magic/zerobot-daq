# AI 辅助标注与 QC：P1–P2 实施状态（2026-11-24 回填）

对应方案：[ai-annotation-qc-p1-p2-implementation-plan.md](ai-annotation-qc-p1-p2-implementation-plan.md)。
本文只记录**已实现**、**已有测试**和**因契约未定而暂不实现**的部分；不改变方案本身。

> **2026-11-24 文档回填**：包级索引已改为 `issue_summaries[]` 逐集摘要；前端曲线首版仅供审核、
> 验收未闭环，Worker 注册表仍待实现。本文范围是基础多模态 QC + 人工审核，**不包含 AI 模型接入**（Profile、
> Prompt、AI task、采纳/ack 与 cv=12 仍是冻结契约，见 [api.md](api.md) 的 AI 辅助标注与 QC 节）。

## 已实现

| 方案条目 | 实现位置 | 回归 |
|---|---|---|
| B1 拒绝原因入问题（QC-03） | `worker/qc/pipeline.py::integrity_issues`、`src/engine/engine_workflow.cpp`（schema≥2 REJECT 必须有 issues）、`web/src/annotation/QcPanel.tsx` | `worker/tests/test_qc.py`、`web/test_batch5_annotation_behavior.mjs` |
| §4.1 不可变项目配置与激活 | 命令 `create_quality_project_config`/`set_quality_project_activation`（cv=10）、`src/api/{gateway,handlers}.cpp`、`src/engine/engine_workflow.cpp` | `tests/engine_admin_unit.cpp`、`tests/engine_workflow_unit.cpp` |
| §4.2 提交冻结与任务身份 | `src/engine/engine_annotation_api.cpp`、`src/engine/workflow.cpp`（mode/config/generation/attempt/required_capabilities）、`submit_annotation_episode_v3` | `tests/engine_annotation_unit.cpp`、`tests/engine_workflow_unit.cpp` |
| §4.3 cv=10 | `include/engine/command.h`（配置/提交/领取/复检/限制审核写入），旧 op 最低版本不变 | `tests/engine_command_version_unit.cpp` |
| §5.1 能力领取 | `claim_conversion_v2`、`include/engine/engine_internal.h::conversionCapabilitiesMatch`、`worker/sp_worker/capabilities.py` | `tests/engine_conversion_unit.cpp`、`tests/api_gateway_unit.cpp`、`worker/tests/test_worker_capabilities.py` |
| §5.3 retry / recheck | `engine_workflow.cpp`（generation+1、attempt=1、旧审核归档、不动冻结清单） | `tests/engine_workflow_unit.cpp` |
| §6.1 时间轴 MM-T01/T02 | `worker/qc/mm/time_axis.py` | `worker/tests/test_mm_time_axis.py` |
| §6.3 关节/夹爪基础检查 MM-J01/MM-G01 | `worker/qc/mm/joint_gripper.py`（维度、NaN/Inf、缺值、CR1 范围、来源；不评分、不平均） | `worker/tests/test_mm_joint_gripper.py` |
| §6.4 事件基础合法性 MM-E01 | `worker/qc/mm/event.py`（时间越界、负时长、重复 ID、字段类型；空集/瞬时合法；不做六阶段/顺序/重叠/物体一致性） | `worker/tests/test_mm_event.py` |
| §7.1/§7.2 schema=2 报告与问题模型 | `worker/qc/report/mm_report.py`、`worker/qc/event_qc/issue.py`（category/hard_reject/acceptable_limitation/training_impact 等） | `worker/tests/test_mm_report.py`、`worker/tests/test_qc_package_schema2.py` |
| §7.3 拒绝原因传播 | 同 B1；历史 schema=1 只读展示 `_reasons`，不回写 | 同上 |
| §7.4 4MiB 上限与证据引用核验 | `engine_workflow.cpp::validateMmReportEvidence`（首版 evidence_index 允许为空） | `tests/engine_workflow_unit.cpp` |
| §8.1 审核 generation 与限制审核 | `engine_workflow.cpp`（accepted_limitation 字段/证据/禁止范围）、`workflow.cpp` limitations | `tests/engine_workflow_unit.cpp` |
| §8.2 训练独立判定 | `workflow.cpp::admission`（blockers 透传、limitations blocks、前端布尔无效）、冻结整次核验 | `tests/engine_workflow_unit.cpp` |
| §9 问题分页 | `GET /v1/quality/packages/{id}/episodes/{episode}/issues`（qc_ref 完整对象或 64 位摘要、cursor 绑定报告） | `tests/engine_workflow_unit.cpp`、`tests/api_gateway_unit.cpp` |
| §9 能力增量 | `GET /v1/quality/capability` 增 mode/schema/activation/paused | 临时服务端端到端 |
| §9 前端覆盖与阻断展示 | `QcPanel.tsx`（覆盖表、训练阻断、已知限制、generation/config） | `web/test_batch5_annotation_behavior.mjs` |

[标注数据契约](annotation-data-contract.md) §11.1 中可由现有实现覆盖的 T01/T02/T08/T09/T11 见
`worker/tests/test_plan_matrix_b.py`。

## 交接契约（已定并实现）

- **配置交接（A）**：提交时把有效配置正文冻结进 `parameters.quality_config`，任务同时保留
  `quality_config_id/digest` 与 `required_capabilities.config_contract_versions`；正文规范化
  JSON ≤128 KiB。契约见 [ai-annotation-qc-config-contract.md](ai-annotation-qc-config-contract.md)。
  Worker 在执行前重算摘要，不符即 `QC_FAILED`；存量配置按契约 0 执行，不静默升级。
- **输入交接（V2）**：两阶段输入规划见
  [ai-annotation-qc-input-plan.md](ai-annotation-qc-input-plan.md)：父进程先下 meta/标注/转换报告，
  无网络规划子进程解析目标集 data/视频段，父进程校验后按 Manifest 精确下载，再在无网络
  沙箱执行；计划不得引用 Manifest 外路径，超预算直接失败，不降级抽样。
- **跨语言规范化**：C++ 与 Python 对同一夹具计算摘要一致（
  `worker/tests/fixtures/config_contract_cases.json`），覆盖浮点、大整数、Unicode。

以下按阶段记录已实现内容与仍未实现部分；P3/P4 已实现，剩余待实现项见文末“待实现”。

## P3 已实现（相机/关节/夹爪规则）

- **MM-C01..C04**（`worker/qc/mm/camera.py`）：消费两阶段 `input_plan` 与输入目录，
  cv2 从前置关键帧解码、按真实 PTS 过滤目标段；检查打开/解码/尺寸/提前结束/坏帧、
  连续相同 RGB≥0.5s、Y 灰度 >90% 像素 <5/>250 持续≥0.5s；模糊仅在确认参考存在时检查，
  当前契约无该字段 → MM-C04 记 `not_applicable/unknown`；共享 MP4 只解码一次；
  单路帧数预算 `SP_QC_MAX_CAMERA_FRAMES`（默认 200000），超限失败不抽样。
- **MM-J02..J04**（`worker/qc/mm/joint_rules.py`）：按配置的列映射/单位/限位/环绕与
  已确认阈值做范围、速度/加速度、目标-记录跟随；未确认 → `insufficient/unknown`。
- **MM-G02..G04**（`worker/qc/mm/gripper_rules.py`）：来源只认 provenance；归一化
  0 闭合/1 张开；滞回/保持/反复变化候选；跟随偏差；不输出抓取成功分、不做左右平均。
- 以上规则已接入 `run_episode_qc_v2`：覆盖进入报告、问题带语义标记、覆盖不足写入
  `training_blockers`；旧 schema=1 输出不变。

## P4 已实现（证据、候选与人工语义确认）

- **证据附件**（`worker/qc/evidence.py`）：事件窗口 `[start−padding, end+padding]`（默认
  0.5s，裁剪到集边界），左右臂/夹爪分别取真实帧样本，保留缺口；`qc/evidence/<集号>/e-*.json`，
  `evidence_index` 固定字段与摘要；单文件 4MiB、单集合计 16MiB，超限 `QC_FAILED`。
- **候选附件**：`qc/candidates/<集号>/index.json` + `part-*.json`，保留全部候选，0 条也写索引；
  报告 `candidates_ref` 指向索引。
- **包级写出**：converter 原样写出附件并校验报告引用（缺失/摘要不符直接失败，不发布半包）。
- **服务端核验**：evidence path 必须在 Manifest、sha/size 一致、正文按 4MiB 复核；必需字段、
  事件 ID、config/extractor 一致；candidates index/parts 路径、摘要、计数链条核验。
- **人工语义确认**：审核请求 `event_confirmations[]` + `empty_event_basis`；新版 ACCEPT
  逐条覆盖事件、证据 ID 必须在当前报告；审核记录绑定 annotation digest/qc_ref/generation
  与服务端时间；证据 ID 在 Leader 侧预检并冻结进命令，apply 确定性复核。
- legacy 任务（无冻结正文/时间基准）不生成证据，`evidence_index` 为空并写 limitation，
  不伪造时间基准。

## P4 现有证据与下一步提案

### 现有 P4 证据（与本提案分开，本轮未重跑）

下表只并列交接中已有的 P4 定向证据；它们不验证下一节的登记/心跳设计，也不把
`worker_readiness` 从未知升级为已知。三节点 presence 与真实曲线在本文件前文已有记录，
此处不改写原条目。

| 证据 | 结果 | 边界 |
|---|---|---|
| 三节点 `worker_presence` | 1/1 | `python/tests/test_quality_worker_presence.py`（既有日志 `qc-presence.tdMiXo.log`）：项目内去重、暂停时兼容数为 `null`、恢复后恢复计数、声明截断、Follower 不可见、换主重置。它仍是 Leader 本地 300s claim poll 观察，不是注册表。 |
| 真实整集曲线 | 1/1 | 可选 `SP_REAL_CURVES_HDF5` 用例：真实 Worker 转换、三路预览、新版 QC 报告与曲线；478 帧，机器结论 `REVIEW`，未提交人工批准。不验证本提案。 |
| Python 质量故障注入 | 12/12（基线套件） | 沿用既有基线记录；本轮未重跑，不作为发布验收。 |

### CV48：受控 QC Worker 就绪

> **状态**：当前工作树已接入 **CV48**（`set_qc_worker_readiness_v1` /
> `qc_worker_heartbeat_v1` 精确 cv48，管理员 GET/PUT
> `/v1/admin/projects/{id}/qc-worker-readiness` 与
> `POST /v1/quality/worker-heartbeat`）。统一原生和本地三节点门禁仍待验证。
> `worker_presence` 与新计数独立；未启用登记的项目仍返回 `worker_readiness.known=false`。

#### 目标与不变量

- **范围**：为项目提供可选的、管理员登记的“最近上报的兼容 Worker 账户数”，只用于运维
  观测；不改变领取、调度、激活、审核或训练判定。
- **身份**：仅接受既有的、项目绑定的 `session_kind=program` Bearer；账户必须是已存在的
  非管理员且仍有该项目 `data.convert`。不新增第七项项目权限，不创建新的凭据种类。
- **不写 claim 路径**：领取轮询（含 204）不写入本登记/心跳；`worker_presence` 的语义、
  300s 窗口、Leader 本地内存与去重逻辑全部不变。`worker_presence` 和
  `worker_readiness` 是两个不同字段，不能互相推导。
- **不信任客户端身份/时间**：心跳正文只允许 `capabilities`；不接受 `project_id`、
  `user_id`、`account_id`、`worker_id`、`session_digest`、`now_ms`、`term`、
  `observed_at` 或凭据到期。项目/账户来自服务端会话，时刻/任期/凭据到期来自服务端。
- **失败关闭**：任何无法可靠解释的状态返回 unknown，绝不把读不到、暂停、换主或损坏当作 0。

#### 管理员登记

- `GET /v1/admin/projects/{id}/qc-worker-readiness`：管理员会话读取当前登记
  `{project_id, enabled, generation, account_ids}`；不返回 Bearer、会话摘要或心跳正文。
- `PUT /v1/admin/projects/{id}/qc-worker-readiness`：管理员会话；Cookie 写请求仍过 CSRF；
  请求 `{expected_generation, enabled, account_ids}`，沿用现有管理写入口的幂等键与
  `expected_*` CAS 风格。服务端把新代次固定为 `expected_generation + 1`，不接受客户端
  自报新代次。
- **账户集合**：最多 16 个唯一账户；每个账户必须已存在、非管理员、未禁用，并在 apply
  时仍有该项目 `data.convert`。整个更新原子校验，任一账户不合格则整体拒绝，不做部分登记。
- **opt-in 与空集**：`enabled=false` 必须带空 `account_ids`，表示未 opt-in/已停用；
  `enabled=true` 且空列表表示“已启用、当前没有在册账户”，读数为已知 0，两者不可混同。
  每次启用/停用/账户集合变化都前进 generation 并删除该项目全部旧心跳行；相同目标的
  幂等重放不二次前进，也不产生新写。
- **权限**：平台管理员；不要求当前项目，也不使用项目 `data.manage` 作为替代。
- **apply**：再次核对管理员身份、期望代次、账户存在/非管理员/未禁用/项目授权，冻结
  目标代次与账户集合；不读客户端时钟。

#### Worker 侧 opt-in

- `SP_QC_READINESS_HEARTBEAT=1` 才启用，默认关闭；必须同时具备用户名/密码
  `client=program` 登录与现有的会话续期回调。没有 program 登录、用旧项目 Token、
  专用 AI 凭据或静态令牌时不启用。
- 不提供项目/用户覆盖参数；项目来自程序会话当前绑定项目。首次立即发送，之后每 31s
  （默认；下限 30s）发送一次；正文只含 `capabilities`，来自本进程可信的能力构建，
  不夹带项目/用户/worker ID/时间。
- 服务端返回 404/405 视为旧服务端没有该端点，本进程停用就绪心跳，不影响任务处理；
  其它失败只做有界原因日志，不阻塞转换。Worker 侧改动尚未提交、尚无本提案的验收证据。

#### 心跳入口与写入顺序

`POST /v1/quality/worker-heartbeat`

- **认证**：恰好一个 `Authorization: Bearer`；会话必须是 `session_kind=program` 且已绑定
  项目。仅接受 Bearer 身份；Cookie、旧项目 Token、`ai_worker` 专用会话或其它 kind
  一律拒绝，不把它们当作备选身份。请求不得带项目覆盖、查询串身份或客户端时间。
- **未绑定覆盖头严格拒绝**：`headerCount("Authorization")` 必须恰为 1，多值不选任一个；
  任何 `Cookie`、`X-Project-ID`、`X-User-ID` 头（即使值为空）或非空查询串一律拒绝。
  该判断与正文尺寸/白名单先于任何会话读取；`Authorization` 含逗号/多值或非 `Bearer`
  形状返回 401。项目、账户与时间只取服务端会话/时钟，不接受未绑定到该路由的覆盖头。
- **正文**：只允许 `{"capabilities": {…}}` 对象，能力 JSON ≤16 KiB；多余字段、非对象、
  超限即 400，不进入存储或 Raft。
- **无 touch 认证读**：该入口使用不续期 `last_seen` 的会话读取（不调用通用 `webSession`
  的 touch 路径），先得到项目、账户、会话摘要、凭据绝对到期与当前项目 `data.convert`
  判定；不在准入前产生任何 Raft 追加。
- **先准入，后追加**：顺序固定为
  1. 解析/尺寸/字段白名单；
  2. 唯一 Bearer + 无 touch 认证读；
  3. Leader 判定；
  4. 读当前登记与该账户最后一条心跳；同一 Leader 任期、同一登记代次内，两次被接受
     心跳至少间隔 30s（含 30s）；不足 30s 返回 429，不追加。跨任期/跨代次的单调
     时刻不可比，允许立即覆盖，由读路径按任期/代次过滤；
  5. Leader 本地准入：全局 burst 8、refill 4/s，并维护 ≤256 个最近账户的有界表；
     同账户 30s 内重复只拒绝、不消耗令牌；表满只回收已过期行，不驱逐仍在窗口内的
     活行，无法回收则 429 失败关闭；被拒绝请求不消耗令牌、不记账；
  6. 冻结命令并提交 Raft。提议结果未知/超时时不得假设准入已释放，记账保留到 30s
     自然过期。
  普通会话 touch 若未来复用到该入口，必须排在上述准入之后；准入失败时零追加。
- **apply 复核**：用命令冻结的账户、会话摘要、登记代次、Leader 任期、观测单调时刻、
  wall-clock 当前时刻、凭据到期与能力正文，复核当前任期、登记启用/代次/账户在册、
  会话未撤销、项目 `data.convert` 仍在、观测不晚于命令时钟、凭据到期晚于命令时钟。
  apply 不读本机时钟/配置，不写 TTL 到期墓碑、不做后台过期删除；只有一条
  “每账户最后一条已接受心跳”的覆盖写。
- **请求结果**：接受/相同内容重放返回 `204`，无正文；未启用/不在册/代次不符/内容冲突/
  时刻回退等 4xx；准入或 30s 内过快 429。准入前拒绝不产生 Raft 追加；若登记或授权在提议
  后变化，apply 复核可拒绝已追加的命令，不改变已有心跳。

#### 读取、计数与未知原因

- **Leader-only**：`GET /v1/quality/capability` 的 `worker_readiness` 只在 Leader 完成
  新鲜读屏障（读取索引不低于开始时的 committed index）并用一致快照读取登记 + ≤16 条
  心跳后返回 known。Follower、读屏障失败、快照失败或任期未定返回 unknown；不返回旧缓存
  或上一任期的 known。
- **计数**：`compatible_workers` 是 0..16 的整数，按已登记账户去重；同一账户多个会话/
  多次心跳只算 1。只有“当前任期、未过 90s、未过凭据绝对到期、当前项目授权仍有效、
  能力与当前激活配置兼容”的心跳才计数。已知撤销/停用/无授权/不兼容是确定排除；
  认证/能力/时钟无法解释则整个结果 unknown。
- **0 的含义**：已知 0 只表示“没有最近上报的、已登记且兼容的账户”，**不表示集群里
  没有 Worker**，也不表示调度不可用。`enabled=true` 的空登记也会得到已知 0；
  `enabled=false` 是 unknown，不是 0。
- **不合并 presence**：`worker_presence` 仍只观测 300s 内 Leader 受理的 claim poll；
  本计数只来自显式心跳，二者不互相替代。

未知原因（`known=false`、`compatible_workers=null`）使用稳定码：

| 原因码 | 含义 |
|---|---|
| `worker_readiness_disabled` | 未 opt-in / 已停用；不是已知 0 |
| `worker_readiness_paused` | 项目提交暂停；就绪不可用 |
| `worker_readiness_config_invalid` | 当前激活配置非法 |
| `worker_readiness_config_mismatch` | 激活/配置/能力要求不一致 |
| `worker_readiness_enrollment_invalid` | 登记损坏、超 16、重复或非法 |
| `worker_readiness_leader_unresolved` | 非 Leader、任期 0 或 Leader 未定 |
| `worker_readiness_clock_unresolved` | 单调/wall 时钟缺失、非正或前后矛盾 |
| `worker_readiness_state_unresolved` | 读屏障/一致快照失败、存储损坏、其它不可解释状态 |
| `worker_readiness_term_transition` | 新任期仍有上一任期心跳，且未满足恢复条件 |
| `worker_readiness_auth_unresolved` | 心跳会话认证状态无法解析 |
| `worker_readiness_capability_unresolved` | 能力声明无法解析/匹配 |

**换主、时钟与任期**：

- 每条心跳持久化 `leader_term` 与 `observed_monotonic_ms`；比较顺序是登记代次 → 任期 →
  当前 Leader 单调时钟。跨主机/跨任期的单调 tick 不可比，绝不互相减。
- Leader 本地准入表按实际任期重置：首次观测到更高任期时清空旧预算与账户记账；更低
  任期或单调时钟回退不能重置预算，只按失败关闭拒绝。
- 新任期忽略上一任期心跳；只要还有上一任期行，返回 unknown `term_transition`，直到
  （a）所有在册账户都被当前任期心跳重新观测（等价于不再有任何上一任期行；从未上报的
  账户不构成旧证据，按“未上报”处理），或（b）当前 Leader 单调时钟从本任期起点起已
  过去完整 90s。达到任一条件后只统计当前任期行；旧行即使仍在也不计数。
- 90s 是当前任期的最大报告寿命；凭据绝对到期是 wall-clock 上限，可更短。两者都按
  “恰好到期即失效”。不写到期记录，计数可在无写的情况下下降。
- 任期超前、观测时刻回退、同观测时刻不同内容、30s 内重复分别按冲突/未知处理，不覆盖。
- 8/4/s 与 256 是初始值；只有本地测量/故障证据才能调整，调整需重新评审并补测试。

#### 拟议验收（尚未执行）

本提案实现后，至少通过以下本地证据才能去掉“仅设计”标签；任一未过则不宣称实现或发布：

| 层 | 验收 |
|---|---|
| 纯决策/存储单测 | 合成到期/竞态：30s 含界、90s 含界、凭据 wall 上限、上一任期忽略、全部重观测提前恢复、90s 后恢复、代次变化删旧行、enabled 空集 vs disabled、撤销/无权/不兼容排除、未知认证/能力/时钟 unknown、>16/重复账户拒绝、记录不含 Bearer、相同重放不写、时刻回退/冲突拒绝。 |
| 限流/竞态 | burst 8/refill 4/s、≤256 账户表满失败关闭；两个并发心跳/登记更新只有一个按预期写；拒绝路径零 Raft 追加（含普通 touch）。 |
| 真实本地换主 | 三本地节点：旧 Leader 接收心跳 → 选新主 → 旧任期心跳不计数且读为 `term_transition`；所有仍有旧行的在册账户在新 Leader 重报后读回 known；旧任期提交被拒/忽略；Follower 读为 unknown；新鲜读屏障后读到的计数与提交顺序一致。 |
| API/身份 | Cookie/旧 Token/`ai_worker` 会话拒绝；请求带项目/用户/worker/时间字段 400；只含 capabilities 的 program Bearer 成功；`worker_presence` 不变；claim poll 不写入。 |
| 范围 | 本地合成数据和已有录制验收；登记默认关闭，不作为调度/激活依据。 |

#### CV48 集成与待验收项

- 命令固定 cv48；管理员登记 GET/PUT、唯一 program Bearer 心跳、读屏障/快照读取、apply
  复核与 `worker_readiness` 读取已接入。心跳先验证最多 16 KiB 的正文，仅允许
  `capabilities`；拒绝任何 Cookie、身份覆盖头及非空查询串，认证不续期 `last_seen`。
- 待验收：完整构建、本地三节点换主、429/30s/90s 边界、Follower 读及拒绝路径零追加。
- 未启用、无可用时钟或读屏障失败等条件返回 `known=false`；只有可靠观测无兼容心跳才返回已知 0。
- CV47 报告 Blob Phase A/B 已应用在共享工作树，是与本计数独立的另一条契约；本文只
  记录 readiness，不把两者合并。

## 运维指标（§12.2，QC）

计数器沿用 `Metrics` 的无标签命名（同一事件只用一个名字）；JSON 字段里的模式、配置 ID
不进入指标名，避免无界标签。所有计数都是**运维观测值**，不改变任何审核或训练判定。

| 指标 | 打点位置 | 语义 |
|---|---|---|
| `sp_quality_report_pass_total` | `engine_package.cpp::completeConversion` → `workflow::recordQualityReportOutcome` | 通过核验且任务成功落盘的 PASS 报告，每报告一次 |
| `sp_quality_report_review_total` | 同上 | REVIEW 报告，每报告一次 |
| `sp_quality_report_reject_total` | 同上 | REJECT 报告，每报告一次 |
| `sp_quality_report_qc_failed_total` | `completeConversion` 的报告核验异常分支 | 报告核验失败导致任务 QC_FAILED，每次完成回报一次 |
| `sp_quality_coverage_insufficient_total` | `workflow::recordQualityReportOutcome` | 报告 `coverage` 任一项 `execution=insufficient`，按报告计一次（不按流放大） |
| `sp_quality_training_blocked_total` | 同上 | 报告 `qc_ref.training_blockers` 非空，按报告计一次 |
| `sp_quality_evidence_read_failed_total` | `workflow::validateMmReportEvidence` | 证据/候选正文不可读、超过 4MiB 或摘要不符（含候选索引正文） |
| `sp_quality_evidence_invalid_total` | 同上 | 证据条目结构、必填字段或清单引用不符 |
| `sp_quality_candidates_invalid_total` | 同上 | 候选索引/分块形状与计数链条不符 |
| `sp_quality_recheck_total` | 本地 `commit()` 或 RPC `onPropose()` 提交成功后读取 `recheck_created` | 复检新代次和任务入队，幂等重放不加计数 |
| `sp_quality_submission_paused_total` | `engine_annotation_api.cpp` 暂停门控 | 因 `quality_submission_paused` 拒绝的新提交请求 |
| `sp_quality_late_result_total` | 同上，读取 `late_result` | 旧任务终态落盘且当前流转保持原样 |
| `sp_quality_freeze_failed_total` | `engine_training.cpp` 冻结 `training_ineligible` 分支 | 训练冻结因准入事实（含 `training_blockers`）失败 |

说明：

- 结论、覆盖与训练阻断在完成回报成功落盘后计数；核验失败在异常发生处计数，因此失败
  路径同样有观测值。
- apply 在外层信封写入 `recheck_created` 或 `late_result`。实际完成 propose 的节点在读取
  严格 JSON 成功信封时计数。相同幂等键重放使用缓存的业务正文，Follower 转发与副本重放均不计数。
  修复前构建的指标归属随请求入口变化，禁止用这两个指标做发布门禁。
- **PASS 比例不是质量提升指标**：它受选数、数据集难度、规则覆盖与阈值确认状态影响，
  不能单独用于评价规则或标注质量；必须结合 REVIEW/REJECT、覆盖不足、训练阻断与人工
  误报反馈一起看。
- 现有 `sp_annotation_submitted_total`、`sp_conversions_*` 保持原语义，未改打点位置。
- 启动时置 0 的计数器清单在 `src/api/service.cpp`；新增计数器已加入，首个事件前
  `/metrics` 即暴露 0。

## P5/P6 已实现（保护、事件定义、指标、分块、前端确认）

- **引用保护**：删除版本时扫描当前活动流转（QC_QUEUED/AWAITING_REVIEW/NEEDS_CONFIRMATION/
  APPROVED/RETURNED/QUARANTINED），被 `qc_ref`、被检派生版本或源版本引用 → 409
  `referenced_by_quality_flow`；历史轮次不阻断，版本存活期间 GC 不回收证据/源数据 Blob。
- **事件冻结定义**：配置 `labels[]` 下发到 Worker；MM-E01 按 `arm_requirement`（required 缺 arm
  出问题）、`allowed_arms`、`event_kind` 校验；契约 0 保持原行为。
- **运维指标**：13 个 `sp_quality_*` 计数器（结论/覆盖/训练阻断/证据读取与结构失败/候选失败/
  复检/暂停/迟到结果/冻结失败），启动置 0；PASS 比例不作为质量指标。
- **问题分块**：>300 条或 >1MiB 时写 `qc/issues/<集号>/index.json+part-*.json`，报告
  `issues=[] + issues_ref`；服务端核验路径/摘要/大小/计数并拼接后按内联口径处理，问题分页
  跨分片工作；转换器校验附件与引用完整。
- **前端**：工作流面板显示 schema=2 证据索引（按需读取预览）、候选索引、事件语义确认表单
  （语义/起止/手臂/证据 ID/依据），空事件集必须填写依据；确认草稿纳入离开守卫。

## 评审核查修复（2026-11-16）

按代码评审逐项修正，以下为结果与回归：

| 评审项 | 修复 |
|---|---|
| P1-1 新版硬拒绝来自旧同步层 | v2 不再调用 `synchronize`、不内联 R15；硬拒绝只来自 MM-T01。同步偏移/掉帧/周期偏差仅在配置确认 `time.alignment.max_error_us` / `time.streams.*.expected_rate_hz` 时作为 MM-T02 P2 提示（可批量处置），否则 unknown/limitation。回归：`test_qc_review_p1.py`、`test_mm_time_axis.py` |
| P1-2 依赖旧模板/全局配置/profile | 服务端 schema=2 跳过旧版本/模板/绑定/profile 校验，改核对冻结配置与 required_capabilities；Worker v2 覆盖、相机、列映射、预期频率全部来自冻结配置，移除 MM-I02 与旧 profile 回退；v1 仅用于索引展示分。回归：`test_qc_review_p1.py::test_v2_ignores_legacy_rules_and_global_config`、`testChunkedIssuesAcceptance` |
| P1-3 读取/解码失败当数据问题 | cv2 缺失/文件缺失/打不开 → `QcError`（QC_FAILED）；仅摘要已核验、能打开但截断/尺寸变化才记 `derived_artifact` 派生产物问题。回归：`test_pipeline_maps_*`、`test_truncated_but_openable_video_is_derived_artifact_review` |
| P1-4 ACCEPT 允许否定语义 | ACCEPT 要求 `semantic_status=confirmed`、起止/手臂不为 rejected；rejected→RETURN_FOR_EDIT、unsure→ESCALATE；审核记录绑定 `config_digest` 与 `label_definitions_digest`。回归：`testEventConfirmations`、`testReviewDefinitionBinding` |
| P1-5 retry 身份错误 | 新任务 ID 含 generation，`quality_attempt` 同步更新。回归：`testRetryTaskIdentity` |
| P1-6 recheck 不能换配置 | 支持 `config_id+config_digest`：目标配置校验、generation+1、任务参数/能力重冻结、old→new 历史、旧 limitations/training_evidence/review 归档。回归：`testRecheckConfigChange` |
| P1-7 大问题集合写回 Raft | 流转只存 `issue_summary`、`must_handle_issues`（≤200）、`must_handle_ids`（≤5000）、`issues_truncated`、`issues_ref`；quality_result 裁剪；ACCEPT 逐条 must_handle + `rule_resolutions` 按规则批量；分页从 Blob 读并支持 must_handle/rule 过滤。回归：`testIssueSummaryProjection`、`testIssueSummaryFlow`、`testChunkedIssuesPaging` |
| P1-8 前端缺 generation | 动作请求经纯函数 `buildQualityActionPayload` 统一带 `generation/qc_ref`；新增行为测试 `web/test_quality_action_payload.mjs` |
| P2 删除保护/能力匹配/派生输入/证据旧形态/结论重推/逐路覆盖 | 活动状态加 QC_RUNNING/QC_FAILED；能力匹配加 `config_contract_versions`；提交冻结 derived version/digest；schema=2 证据必须带 path；服务端按 §7.2 重推结论并拒不一致；按冻结配置逐路要求 MM-C/J/G 覆盖。回归：对应引擎用例 |
| P2 问题结构化字段 | `stream/camera/arm/measure/threshold/evidence_ids/attribution`，服务端校验；问题证据在报告定稿前按事件/窗口回填。回归：`test_issue_model_fields.py`、`testIssueStructuredFields` |
| P2 人工接受限制/作用域 | 前端补 `window_us/confirmed_facts/unknown_facts/evidence/training_impact` 表单；限制证据支持 `{path,sha256,size}`；作用域键含 generation+报告摘要并重置确认草稿。回归：`testWorkflowReviewGenerationAndLimitation`、`test_quality_evidence_ui.mjs` |
| P3 跨语言浮点/转义 | Worker 规范化 JSON 按 nlohmann 规则输出（指数区间 `[-4,14]` 定点），夹具修正 `\u007f` 控制字符并覆盖 1e15 区间。回归：`test_config_contract.py`、`engine-workflow-unit` 跨语言夹具 |
| P3 相机持续窗口/缺口阈值 | 连续段时长补一帧间隔（16 帧@33.3ms 触发）；缺口阈值优先配置预期频率。回归：`test_mm_camera.py` |
| P3 issue_id 定位 | `issue_id` 由报告摘要 + 规则/事件/流/窗口 + 序号生成，跨报告不再误关联。回归：`testChunkedIssuesAcceptance` |

## 测试矩阵与验收缺口

| 场景 | 覆盖 |
|---|---|
| T05 网络超时/对象不可读 | `test_pipeline_maps_decoder_unavailable_to_qcerror`、`test_pipeline_maps_missing_video_to_qcerror`、`test_workflow_qc_read_failure` |
| T06 原始良好、派生损坏 | `test_truncated_but_openable_video_is_derived_artifact_review` |
| T16 修改配置后普通 retry | `testRecheckConfigChange`（换配置 recheck）、`testRetryTaskIdentity`（retry 沿用原配置） |
| T19 旧 Worker 领取新版任务 | `testCapabilityContractVersions` |
| T21 大问题集合/证据超限 | `testIssueSummaryProjection`、`test_issues_chunk.py`、`testMmEvidenceContract` |
| T22 冻结前状态变化/删除被引用证据 | `testVersionReferenceProtection`、`testQualitySubmissionFreeze` |
| T23 切主/重启/备份恢复/快照安装 | 已验证三节点复检丢响应、切主和成员归队后的幂等重放、两处快照安装崩溃边界，以及单节点和三节点冷备恢复。实际部署环境的灾备流程与其余事务边界待验收。 |
| T24 混合版本/未知成员/旧快照 | 现有命令版本与快照测试；本轮未新增混合集群演练 |

隔离候选已验证复检的提交前崩溃、提交后丢响应及切主，以及真实浏览器中的人工审核与训练资格分离，见末节。
独立冷备恢复用例覆盖单节点和三节点。其余事务故障边界、部署环境中的灾备流程与混合版本演练仍待验收。

## 待实现

1. **整集运动曲线的验收范围**：首版仅供审核，按[曲线附件契约](ai-annotation-qc-evidence-contract.md#8-整集审核曲线schema2-可选)
   读取当轮 QC 固定版本。真实录制已验证同一预览时间轴上的曲线定位，冻结索引与校验清单不收录曲线正文；
   规范时钟同步和真实采样缺口需另用匹配的录制验证。
2. **Worker 就绪观测验收**：CV48 项目级登记/心跳已接入，仍待统一原生及三节点换主验收。
   `worker_presence` 只统计当前 Leader 最近收到的自报 claim poll，有固定观察窗、去重/容量边界及
   leader-local scope，不用于调度/激活，也不代表集群全量就绪。三节点回归覆盖 204、
   去重、能力匹配、会话切换后的项目 scope、Follower 不可见、换主重置和容量截断，
   定向用例已通过；这些不验证 CV48 心跳。详见上文“CV48：受控 QC Worker 就绪”。
3. **包级索引分块**：单集分块和包级 `issue_summaries[]` 逐集摘要（`counts.version=1`）已实现
   （`worker/qc/pipeline.py` 在包级报告后写入，完整问题留在单集报告与 `qc/issues/**` 分片）。
   包级汇总及超 4 MiB 索引分片仍需要独立契约，最终形状留 task-39（B3/B4），本文不冻结。
4. **MM-C05 关键操作可见性/遮挡**：按设计由人工语义确认提供，自动检查只提供证据与提示。
5. **真实数据试点（§11.3/§12.3）**：离线工作表已准备，待项目样本、两名审核人和负责人填写签署。
   [B4 试点工作表](ai-annotation-qc-b4-pilot-workbook.md)

## 已知限制（评审 P3 未完全消除）

- **converter 版本匹配（本轮定向回归）**：`required_capabilities.converter` 最初只有名称
  `lerobot-event-qc`。当前静态阅读确认**三方核对已存在**且三方语义已改正：
  （1）**本次回报版本**——`engine_package.cpp::completeConversion` 取 HTTP body 的
  `converter_version` 并作为 `strReportedConverter` 冻结进核验调用，**不**取任务记录里的旧值；
  （2）**结果包 `converted_by` 标签**——`lerobot-event-qc@<version>` 拆出 `@` 之后的部分；
  （3）**报告 `execution.converter_version`**。schema=2 时缺任一条即拒收、三方不等即拒收；
  只有核对通过才写 `qc_ref.converter_version`（取标签值）。Worker 侧该字段只填 QC 转换器自身
  版本（`converters.py` 未声明 version 直接失败，不回落到上游转换报告）。
  schema=2 的缺项/不一致拒绝与 schema=1 旧兼容分支已加入工作流单测。旧 schema=1 报告缺任一腿时仍接收，
  但新生成的 `qc_ref` 不再写未经核对的 `converter_version`；三腿都提供而不一致仍拒收。契约见
  [实施方案 §8.4](ai-annotation-qc-p1-p2-implementation-plan.md#84-完成回报的版本核对)。
- **指标计数位置（存在实现，未验收）**：`sp_quality_recheck_total` 与 `sp_quality_late_result_total`
  都只读 apply 的**外层 envelope** 标记计数（`recheck_created` / `late_result`），apply 本身不计数。
  静态阅读确认两个标记**不进入业务 `response`**，因此 `appendIdempotencyWrite` 存进幂等回放值的
  正文里没有标记，缓存未过期时重放不会再返回标记、也不会重复累计。此前“标记写进业务响应进而
  污染幂等缓存”的判断与当前代码不符，已按源码改写；该结论为**静态阅读（存在实现）**，
  **无本轮测试证据**。
- **问题编号同源**：`issue_id` 由共用函数 `workflow::issueIdFor` 生成。非合并报告与合并报告的
  三条路径（核验、分页、Leader 冻结）都按同一列表取 `n`，合并报告统一为内联投影序号。
  该结论为静态阅读，未执行测试，一致性由测试固定。
- **现有编号缺口（兼容暂留）**：窗口数组没有单独编码（`scalarText(window_us)` 为空），数组
  形状窗口只靠下标 `n` 区分。这是**现有 ID 方案的缺口**，为兼容已落盘编号本轮暂不迁移，属
  待评估的兼容性欠账，见 [问题分块契约 §6](ai-annotation-qc-issues-chunking.md#6-计数id-与已知限制)。
- **夹爪反馈新鲜度**：Worker 仅能验证 provenance 声明的 `feedback`/`command_filled` 来源；没有
  feedback 时间戳或 max-age 契约，不能证明已声明的 feedback 未过期。MM-G04 现在仅对明确的
  `feedback` 算跟随偏差；缺失、unknown、非法或 command_filled 均为 insufficient/unknown 且不产生
  跟随问题。新鲜度阈值和实际命令发送语义需由采集/产品负责人冻结，未定义前不能把它解释为执行正常。
- **旧失败事实清理**：新结果落盘时按 `clear_stale_failure` 擦除旧
  `error`/`error_code`/`quality_issue_set_not_retryable`（仅 `SUCCEEDED` 落盘），显式 recheck 换代
  时在同一批次清同样三字段；普通 retry 路径本身不清，依赖其后的成功回报。未走到这两条路径的
  旧 `NEEDS_CONFIRMATION` 与不可重试标记仍可能残留到新一轮审核视图；成功回报清理、失败回报保留、
  未标记成功旧形状保留及同批写失败原子性已有独立工作流回归。
  详见 [问题分块契约 §6](ai-annotation-qc-issues-chunking.md#6-计数id-与已知限制) 与下文“C”条。
- **混跑安全未证明**：`quality_interpretation_version` 只隔离历史回放，不能证明滚动升级期间旧
  cv=10 / 旧血缘 cv=11 写入方安全；混跑风险尚未闭环，见
  [api.md 发布门禁](api.md#命令版本与升级门控2026-11-11-更新2026-11-17-核对-commandh)。
  全部节点停机升级只是**可选待批准方案**，未批准、无演练证据，不能对外宣称部署流程已验证。
- **故障注入与真实浏览器**：定向复测见末节；不据此宣称新版 QC 的故障矩阵和正式 B3 验收通过。
- **本节结论性质**：未列关联复测的实现条目仅来自静态阅读；“存在实现”不代表通过。
- **T23/T24**：隔离实测覆盖复检切主、审核及冻结提交前崩溃、两处快照安装崩溃边界，以及单节点和三节点 QC 冷备恢复。真实旧成员混跑仍待验证。

## 验证入口

```bash
cd /home/user/zerobot/daq/storage_platform
cmake --build build-grpc -j8
ctest --test-dir build-grpc -R "engine-workflow-unit|engine-conversion-unit|engine-command_version-unit|engine-annotation-unit|api-gateway-unit" --output-on-failure
PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 /home/user/opt/lerobot-venv/bin/python -m pytest worker/tests -q --override-ini=addopts=
cd web && npm run build && npm test && node smoke_visual_layout.mjs
```

实际结果见末节。每次复测记录命令、退出码、通过数、跳过数、失败原文及源码快照。
全量 CTest 含 `engine-lineage-unit`，失败归因以隔离复测和源码对照为依据。

## 评审后新增修复（2026-11-17）

> **本节状态口径**：按契约要求 + 对当前工作树的只读核对书写。用词统一为“存在实现”
> （代码里能找到对应分支，**不表示测试通过**）与“测试验收”（需由测试代理 task-35 串行回填
> 命令、退出码与通过数）。此前文中任何“回归：…”只说明测试文件位置与意图，不是本轮执行结果。

- **A cv=10 语义版本隔离**：流转命令新增 `quality_interpretation_version`（新 Leader 写入点
  `engine_workflow.cpp` 组命令处固定写 2，缺省按 1 重放）。
  apply 只接受 1 与 2，其余（字符串/布尔/null/浮点/负数/≥3）确定性拒绝；按版本分支：
  retry 旧公式/新代次公式；ACCEPT 旧语义/新严格语义；recheck 旧同配置/新换配置；
  新字段、`review_issue_facts` 与 issue_summary 投影只在 2 生效。**状态**：存在实现（静态阅读，
  未执行测试）。**仍不关闭的边界**：该字段只解决**历史回放**区分，**不**阻止运行中的旧 cv=10
  （甚至旧血缘 cv=11）写入方忽略字段造成混跑分叉；cv=10/11 **混跑安全未验证**（风险未闭环，
  不设已裁决前提，也没有演练证据），见
  [api.md 命令版本与升级门控](api.md#命令版本与升级门控2026-11-11-更新2026-11-17-核对-commandh)
  与 [issues-chunking §8](ai-annotation-qc-issues-chunking.md#8-发布门禁澄清未经裁决不得宣称混跑安全)。
- **B 第 201 条以后接受限制**：Leader 预检从报告分片读取非内联问题，冻结
  `review_issue_facts`（issue_id/rule/category/hard_reject/acceptable_limitation）；apply 在
  `accepted_limitation` 分支优先取流转内联对象，缺失时取冻结事实，不再要求先内联。
  **状态**：存在实现（静态阅读：`engine_workflow.cpp` 预检冻结 + apply 只读事实），**未执行测试**。
  `issue_id` 三条路径（核验/分页/Leader 冻结）共用 `workflow::issueIdFor`，合并报告统一取
  内联投影序号；同属静态结论，**无本轮测试证据**。
- **C 需处理审核项上限**：Worker 同规则/同流/同事件相邻窗口合并（`merged_count`），原始明细留在
  `qc/issues/**` 分块；报告 `issues` 为合并列表 + `issues_merged=true` + `issues_ref` 明细。
  上限 5000 只作用于**合并后的需处理审核项数 M**（`issue_summary.must_handle_count`），
  **不是原始明细数 R**（`issues_ref.count`）：原始 6000 条能合法合并成少量审核项则正常接收；
  只有合并后仍 >5000 才转 `NEEDS_CONFIRMATION` + 错误码 `quality_issues_exceed_review_limit`，
  retry/restore 返回 409 `quality_issue_set_not_retryable`。**状态**：合并（`worker/qc/issue_merge.py`）、
  投影复算比对（`validateMergedIssueProjection`）、明细二次完整校验与 409/NEEDS_CONFIRMATION 门控
  **均存在实现**。`testIssueLimitTwoCounts` 与 `testReviewLimitRealChain` 覆盖双计数、超限拒绝和换代；
  不含已排除的共享金样例测试。
  (a) **失败字段清理与保留**：区分以下三条路径：
  1) 显式复检 recheck：换代的**同一批次**里清 `error`/`error_code`/
     `quality_issue_set_not_retryable`，且只在 `quality_interpretation_version=2` 时执行
     （v1 按原形状重放）。同一批次擦除新任务继承的 `error_code`，新任务的 `error` 在克隆时
     已置为 null，旧任务保留原失败记录；
  2) 完成回报（含 retry 新任务成功落盘）：`completeConversion` 对质检任务置
     `clear_stale_failure`，apply 在**成功落盘且 `state==SUCCEEDED`** 时清同样三字段；
     失败/执行中不清（避免提前打开重试窗口）；
  3) 普通 retry：`engine_package.cpp` 的其它 `encodeTransitionConversion` 调用点不置该字段，
     因此**普通 retry 路径自身不清**，只靠其后成功回报所在的路径 (2) 清理。
  残留边界：`clear_stale_failure` 是新增命令字段，旧 cv=10 构建不认识，混跑窗口内同一日志可能
  被两侧重放出不同流转（与 A 的混跑边界同源，未验证）。`testReviewLimitRealChain` 断言 v2
   换代清理流转和新任务、保留旧任务失败码、普通失败后仍可 retry。
   `testQualitySuccessClearsStaleFailureFields` 单独覆盖完成回报清理和同批写入失败。
- **指标 Leader 归属**：`engine_adminqueue.cpp` 本地提交与 `engine_rpc_backend.cpp`
  的 `onPropose()` 复用已解析的命令对象，从成功的 apply 信封读取指标标记。验证归属须使用
  独立进程并分别读取各节点的 `/metrics`。
- **converter 版本**：完成回报三方核对的是 **当前回报版本 / 结果包标签 / 报告**——(1) 本次
  HTTP 完成回报 body 的 `converter_version`（Leader 冻结进核验调用的 `strReportedConverter`），
  (2) 结果包 `metadata.tags.converted_by` 的 `@` 后段，(3) 报告 `execution.converter_version`。
  **不是任务持久化的 `converter_version`**：任务记录里那个值由上一次结算写入，用它当第三腿会让
  旧值替代真实回报（源码注释明确拒绝该做法）。schema=2 缺任一条即拒收、三方不等即拒收，
  一致才写入 `qc_ref.converter_version`（取标签值）。Worker 报告与索引只记 QC converter 自身版本
  （`converters.py` 未声明 version 时整个任务失败），不回落到上游转换报告版本。
  schema=1 缺项时沿用旧版接收规则，并省略新 `qc_ref` 的 `converter_version`。三项齐全而不一致时拒收。
  工作流回归覆盖真实完成回报的这两种结算结果。
  契约见 [实施方案 §8.4](ai-annotation-qc-p1-p2-implementation-plan.md#84-完成回报的版本核对)。
- **包级索引逐集计数**：`issue_summaries[]` 可带 `counts.version=1`，记录审核项、必处理项和原始明细行数。
  旧字段保持明细口径。Worker 回归覆盖合并、分片、内联和空集。包级汇总与索引分片另行设计。

### 状态口径（本节全部条目）

- **存在实现**：源码里能找到对应分支/字段/打点位置，结论来自**静态阅读**；
- 实测结果以末节回归记录为准。各项记录关联命令、退出码、源码与二进制身份。
- 保留边界包括 cv=10/11 的混合版本演练、包级汇总和索引分片。AI 预留 cv=12 属于单独工作。

### 版本事实（2026-11-17 核对 `include/engine/command.h`）

`kCurrentCommandVersion=11`；`kLineageCommandVersion=11`；QC 安全阈值 9、写请求/配置/提交/能力领取
均为 10。仓库内无 `kAiCommandVersion` 及任何 AI op 登记或 apply 分支 → **AI 预留 12 未实现**，
不计入节点能力，抬高最高版本或启用 12 均须单独裁决。已落盘的 QC=10、血缘=11 不回改。

### 代码核对快照

其他文档不重复标注时间与行号，统一引用本节；引擎仍在并行修改，下表是**某一时点的静态阅读
结论**，不是测试结果。引擎收口后需按新快照重核，过期条目直接改写而非追加历史。

| 时点 | 核对对象 | 结论 |
|---|---|---|
| 2026-11-17 15:57:57（`engine_workflow.cpp` mtime） | `include/engine/command.h` | 最高版本 11；QC=10、血缘=11；无 `kAiCommandVersion` |
| 同上 | `src/engine/engine_workflow.cpp` 509–517 | `jsIssues = jsReport.value("issues")` 后按 `n` 建 ID，即审核项（P）序号；`jsOriginalIssues` 仅供投影复算与明细重建正文，不参与建 ID |
| 同上 | `src/engine/engine_workflow.cpp` 520–524（投影复算）、590–605（明细重建） | 投影复算 + 明细重建正文二次完整核验，明细不并入内联 |
| 同上 | `src/engine/engine_workflow.cpp` 1000–1034（分页）、`readQcReportIssues` 660–722（冻结） | 分页与 Leader 冻结在 `issues_merged=true` 时均以内联投影为列表 |
| 同上 | `src/engine/workflow.cpp::issueIdFor` | 单一公式；`lenientScalar` 对数组/对象退化为空串 |
| 同上 | `src/engine/workflow.cpp::appendTaskState` | 签名增加 `bClearStaleFailure`；为真且 `state==SUCCEEDED` 时擦除 `error`/`error_code`/`quality_issue_set_not_retryable`，为假保持旧形状（旧结论“成功分支未擦除”已过期，按当前代码改写） |
| 同上 | `src/engine/engine_adminqueue.cpp::commandVersionAcceptedForSubmission` | 提交前按已上报 cv 门控；cv≥5 要求全部 voter/learner |
| 同上 | `include/engine/engine_internal.h::applyResult` | `first_execution`/`recheck_created`/`late_result` 只写 apply 外层 envelope，不进 `response`；`appendIdempotencyWrite` 存的是 `dumpJson(jsResponse)`，因此幂等回放值不含标记 |
| 2026-11-19 隔离候选 | `engine_adminqueue.cpp::commit`、`engine_rpc_backend.cpp::onPropose` | 实际完成 propose 后才读取指标标记并计数 |
| 同上 | `engine_workflow.cpp` 组命令处 | 非项目配置类流转命令固定写 `quality_interpretation_version=2`；apply 只接受 1/2，其余确定性拒绝 |
| 2026-11-19 隔离候选 | `engine_workflow.cpp` recheck apply 分支 | 解释版本 2 同批清流转三个失败字段与新任务继承的 `error_code` |
| 同上 | `engine_package.cpp` 质检完成回报 | 置 `clear_stale_failure`；apply 仅在 `SUCCEEDED` 落盘时清同样三字段；其它 `encodeTransitionConversion` 调用点不置该字段 |
| 同上 | `engine_workflow.cpp` 完成核验 | converter 第三腿取本次回报值（`strReportedConverter`），非任务记录里的 `converter_version` |

链接与锚点做过一次脚本校验（相对路径与标题锚点，结果 0 处失败）。该检查只验证 Markdown
链接可达性，**不构成功能测试证据**。

## B3 与 B4 后续验收

- **人工批准**由审核动作提交，绑定当轮 `round`、`generation`、`qc_ref`、
  `expected_revision` 和有效审核租约。机器给出 PASS 后仍需审核人提交。复检换代后，
  旧审核记录进入历史，使用旧依据的后续审核须刷新并重新确认。
- **训练资格**由服务端从当前人工批准、报告阻断、限制的训练影响及训练证据计算。
  `APPROVED` 的 episode 仍可能 `training.eligible=false`。冻结时在 apply 内重新校验
  所有成员和证据，失败保留草稿。活动流转和已冻结清单分别保护其引用的版本。
- B3 验收分别记录审核、资格和冻结结果，覆盖同修订并发、旧代次审核、接受限制时的
  训练阻断、冻结前证据变化，以及过期清单引用释放。整集曲线的真实客户端验证限于末节所述单份录制，
  不代替完整故障矩阵和正式 B3 验收。
- B4 需要按采集批次或同源组隔离校准集与验证集。每例由至少两名审核人先独立判断，
  再记录分歧归因。逐规则记录命中、误报、漏报、无法判断、能力不足和审核耗时，
  按相机、手臂、任务和数据版本分层并保留分母。工程矩阵与项目质量负责人签署记录
  均为验收输入。离线采集表见 [B4 试点工作表](ai-annotation-qc-b4-pilot-workbook.md)；单份录制样本用于工程连通性验证。
  [试点样本与准入门槛](ai-annotation-qc-p1-p2-implementation-plan.md#113-真实数据试点)

## 2026-11-19 隔离候选复测

| 层 | 结果 |
|---|---|
| 引擎 | 候选 `def0fb4` 的 CTest 36/36（`qcctest-final.Uwz8JB.log`），包含更新后的 `engine-service-unit` Leader 等待，未运行被交接排除的共享金样例 B。其修复前 35/36 失败及根因复现证据仍保留在 `qc-final-engine.log`、`qc-t20-seq-same-root-1.log`；隔离串行 10/10、共 2240 项检查通过（`qc-t20-seq-fixed-*.log`）。工作流单测 1549 项通过（`qc-workflow.GOWlUx.log`），检验完成回报写失败时任务与流转均保持原状态。 |
| 网关与三节点 | 领取网关转发并校验 `config_contract_versions`。真实 HTTP 上验证版本不匹配时 204、匹配时领取成功。三个独立服务进程分别读取 `/metrics`，从 Follower 发起复检和迟到回报时，Leader 上对应指标各 +1，两个副本均 +0。同键复检重放与重复迟到回报均无增量。 |
| Worker | 提交 `30827e4` 上的 LeRobot 全量 755 通过、1 跳过（`qcworker.CYTt22.log`，本机缺少部署目录 `/etc/sp`，另有隔离目录用例覆盖）。覆盖冻结的派生清单摘要、逐集 P/M/R 计数、T07 静止高亮提示和 MM-G04 的反馈来源门控。 |
| Web | 当前候选前端契约测试 36/36、TypeScript 检查与生产构建通过（`qcweb-final.gS8hYW.test.log`、`qcweb-final.gS8hYW.build.log`）。 |
| Python 定向 | 质量流转、三节点指标、训练不变量与 GC 共 22 项通过。 |
| Python 全量 | `qc-python-100.log` 记录 1313 通过、6 失败、11 跳过。5 项血缘路由、权限及 CLI 契约失败已在隔离起点 `7422f1c` 和候选 `6c4668a` 复现。按既有血缘设计修正文档与契约后，提供当前普通版二进制的定向复测 81/81、无跳过（`qclineage-bin.tWDcTr.log`）。此前 T04 健康相机解码时间戳曾异常，夹具也曾因毫秒/微秒错比而跳过；修复后在 cv2 4.13 与系统 cv2 4.6 各 1/1 通过（`qc-t04-owner-final-20261119T172445Z.xml`、`qc-t04-mixedcv46-20261119T172634Z.xml`）。全量 Python 需在 T23 新用例归并后重跑。 |
| 故障注入 | 独立 failpoint 构建：QC 复检提交前注入 1 项通过，基础用例 14 项通过。当前构建的复检切主、审核和冻结提交前崩溃、两处快照安装故障共 5 项通过（`qct23.Vye2cA.log`）。 |
| 真实浏览器 | 登录定位器修复后，后端、标注、转换及真实 HDF5 四次烟测通过。HDF5 覆盖转换、三路预览、标注和本轮 QC 报告展示，不含新版人工批准。 |
| B3 定向浏览器 | `python/tests/test_quality_review_browser_e2e.py` 1 项通过（需要 Node、Playwright 和 Chromium）。单节点真实浏览器提交和重读当轮人工批准；schema=2 夹具中，齐全训练证据后缺一路相机仍是唯一阻断，冻结 409 且草稿不变。不验证自动检出准确率，也不等于 B3 正式验收。 |
| B3 整集审核曲线 | CTest 36/36（不含共享金样例 B），Web 36/36 且构建通过。真实后端浏览器覆盖夹具审核和训练拒绝，真实 React 回归覆盖无报告和身份切换。训练导出回归调用实际 `sp-admin export-training`，确认交付目录、索引及校验清单均省略曲线正文，QC 报告保留引用。 |
| B3 真实录制 | `SP_REAL_CURVES_HDF5` 可选用例 1 项通过：真实 Worker 转换、三路预览、新版 QC 报告和曲线；478 帧、四组流分别展示记录与目标，Chromium 点击与方向键更新时间轴。逐集和包级报告使用任务冻结的派生版本清单摘要，非转换内容摘要。录制时间由替代源重建，机器结论为 `REVIEW`，没有提交人工批准。|
| T04 相机故障闭环 | 原缺相机链路在 cv2 4.13/4.6 各 1/1，通过 `MM-C01 insufficient/unknown`、报告完成核验与审核/控制证据补齐后 `camera_incomplete` 仍阻断训练。另三个真实 HTTP 用例覆盖零视频逐路不足及阻断、不可解码视频归 `QC_FAILED` 且无伪造报告、短视频产生 `video_ends_early/derived_artifact` finding 并拒绝按限制放行（cv2 4.13/4.6 各 4/4，见 `qc-t04-faults-20261119T180327Z-cv*.log`）。均为确定性故障夹具，不宣称相机检测准确率或试点表现；短视频 finding 当前由 RETURNED 未批准状态阻止训练，没有伪造 `training_blockers` 码。 |
| T12/T13 规则边界 | Worker 新增事件外夹爪局部候选和多物体重抓/交接/重叠事件，不制造六阶段或排他冲突；30 项定向回归通过。 |
| T07 静止画面 | 静止白桌面和暗物体的确定性视频产生亮度、重复帧提示，机器结论为 REVIEW，完整性检查无异常。 |
| Worker 领取观测 | `test_quality_worker_presence_http` 三节点 1 项通过（`qc-presence.tdMiXo.log`）。覆盖项目内去重、暂停时兼容数为 `null`、恢复激活后恢复计数、声明截断、Follower 和换主。该字段仅统计 300 秒内 Leader 受理的自报转换领取轮询。 |
| T20 页面隔离与审核撤权 | `6c4668a` 的 Web 套件 36/36 且生产构建通过（`qc-t20-web-final.log`、`qc-t20-web-build.log`）。当前普通版的撤权 HTTP 复测 1 项通过（`qc-t20.1DXDPb.log`），已撤权会话的审核请求被拒且历史和当前状态一致。 |
| T23 复检切主 | `test_quality_recheck_failover.py` 串行复跑 2 次通过：转发器收到提交成功的完整响应但客户端收到零字节；原 Leader 被终止后，新 Leader 可读已提交任务与原审核证据。原投票成员离线时，同键重试因全员命令版本门禁返回 503，状态不变；归队后同键逐字节返回首个响应，不重复创建任务、代次或动作，不重复计数。 |
| T23 标注提交/领取/完成回报 | `test_quality_task_response_loss.py` 1/1 通过（`t23-task-response-loss.log`，使用独立 failpoint 构建但不启用故障变量）。同根重启后提交同键逐字节重放、异 body 409；领取未到租期时仍 RUNNING/attempts=1，超时后同 task 重领且 attempts=2；完成后读回 SUCCEEDED、流转和报告引用一致，重复 complete 409 且状态/历史不变。 |
| T23 审核与冻结事务 | `test_quality_review_freeze_faults.py` 当前 4 项全过（`qc-t23-review-freeze-all-20261119T174441Z.log`）：审核/冻结提交前崩溃各 1 项，提交后客户端零响应、同根重启和同键重放各 1 项。提交前重启后现场不变，重试只执行一次；提交后回放正文一致、审核/历史无增量，冻结 revision 只 +1 且导出闭包不变。 |
| T23 快照安装 | `test_quality_snapshot_recovery.py` 2 项通过。落后副本分别在恢复元数据前、恢复后清除安装标记前退出 86。无注入同根重启，监听前恢复到快照边界，读回相同配置、流转、任务、审核及报告清单。健康 Leader 单独读取报告和曲线正文。 |
| 包级逐集计数 | Worker 定向 115 项通过。合并样例的 400 条原始明细形成 2 条审核项，其中 1 条必处理。 |
| T23 三节点冷备恢复 | `test_quality_cluster_cold_restore.py` 1 项通过：当前候选源提交 `873aaa6`、failpoint 构建二进制 SHA 见 `qccold.EDSU8T.source`，测试 1/1（`qccold.EDSU8T.log`）。三节点分别离线备份/校验/恢复至独立根，无旧进程和原根参与；恢复后三节点重新选主，每节点读回配置、审核、历史、任务及相同报告/曲线正文。仍不覆盖真实异地介质和运营灾难流程。 |

### 本地验收结论（2026-11-20）

验证候选为 `f8c099a8ea841d52defc2546aed62ada52669653`。普通版与故障注入版分别构建，
测试串行运行并使用独立临时目录及数据根。各阶段退出码均为 0，源码身份、二进制 SHA-256、
日志、JUnit 和退出码见隔离验证目录 `logs/qc-local.aueRbd.*`。

| 验证 | 结果 | 日志 |
|---|---|---|
| 普通版与故障注入版构建 | 两者通过 | `qc-local.aueRbd.{normal-build,fp-build}.log` |
| CTest | 36/36 | `qc-local.aueRbd.ctest.log` |
| Raft / 装配定向 | 480 / 247 项检查，均无失败 | `qc-local.aueRbd.{raft,assembly}.log` |
| Python/Worker 全量 | 2089 通过、13 跳过、0 失败、0 设置错误；`competing-cas`、`shared-pin-raw`、T04 的四个用例和跨秒血缘重放均通过 | `qc-local.aueRbd.python.{log,xml}` |
| 独立故障注入套件 | 30/30，无跳过；包含两处通用和两处 QC 快照安装故障、复检切主、事务崩溃及三节点冷备 | `qc-local.aueRbd.failpoint.{log,xml}` |
| Web 契约与生产构建 | 36/36，构建通过。自该轮以来 Web 源码和测试脚本不变，复用证据 | `qcweb-final.gS8hYW.{test,build}.log` |

普通版的 13 个跳过：7 个故障注入或 opt-in 模块已在独立套件运行；1 个命令版本上报的
failpoint 专项未纳入该套件；1 个无节点 RPC 的拒绝测试不适用于当前启用 RPC 的构建；
本轮未显式传入真实 HDF5（已有真实录制链路证据）；2 个旧二进制兼容测试缺工件或混跑环境；
1 个本机 `/etc/sp` 不存在（另有隔离凭据目录回归）。CTest 未纳入交接中排除的共享金样例 B。

本次本地收尾完成，不等于发布验收或 QC 100%。T10 反馈新鲜度契约、T24 真实旧版混跑和
B4 真实双人试点仍待外部输入；部署级异地恢复演练未执行。测试通过不代表负载下的提交时延保证，
也不撤销下列历史失败。

### 收尾期间的历史验证与归因

- 普通版 `7f37ce3` 已完整重建，CTest 36/36（`qcct.PhOrCn.log`）。`42cbaf1` 只改 Python 快照测试，未改变上述普通版二进制、CTest 或 Web 输入。
- 原生 schema=2 血缘闭环：适配器从 `identity.episode_index`、`inputs.annotation.digest` 读取身份和摘要，不改原报告或摘要算法。真实 HTTP 证明完成命令提交前不登记 QC 事实，恢复后成功回报才登记正确报告和 `checked_by` 关系。适配器单测 369 项检查无失败，提交前故障模块 5/5（`qc-adapter-unit-20261120-084153.log`、`qc-adapter-precommit-20261120-084230.log`）。自动血缘登记是提交后的补偿操作，不与 QC 回报构成同一事务。
- 普通版首次全量 `qcpy.Y1x9lb.log`：2069 通过、9 失败、2 个设置错误、13 跳过。其中 8 项缺测试依赖的同目录 `storage-unit` 或 `engine-workflow-unit`；另 3 项分别发生 Raft 提交超时、扩容日志重放期间未就绪、上传装配重试期间租约仍有效。补齐二进制后定向复测 13/13，覆盖全部原失败（`qcfix.He4KEu.log`）；不能据此排除上述时序问题在高负载下复现。
- 补齐二进制后的普通版全量 `qcpy2.rEIgpw.log`（`42cbaf1`）：2079 通过、1 失败、13 跳过、无设置错误。原失败均未复现；T04 四项和 T23 提交后断连用例均通过。唯一失败为同键跨秒重放返回新报告：apply 回放了首份报告引用，HTTP 层却组装了新的报告。`c9d0d39` 改为回读原报告，trace/impact 两项在旧二进制均失败、新二进制均通过，血缘 HTTP 模块 13/13。同键异内容仍为 409，已清理报告不被重放复活。重放仍受现有发布前配额等门禁约束；本轮未改变门禁顺序。
- 独立 failpoint 初跑 `qcfp-final.Yavh7q.log`：29 通过、1 失败、无跳过。含复检切主、QC 提交前 5 项、提交后断连、审核/冻结 4 项、两处 QC 专项快照、三节点冷备及领取观测。失败为通用快照恢复用例在批量 GET 重试中超时。`42cbaf1` 改为跟踪每个 Blob，连续 20 秒无读取进展才失败，仍要求所有对象读到 200、恢复后还能写入。复验 `qcfpsnap.Z0lAlY.log` 为 1 通过、1 失败；失败参数尚未到故障注入，在上传初始测试对象时收到 503，不能据此判断快照恢复断言。
- 通用快照的第二次失败归因为夹具重复分配 HTTP 端口，节点启动退出而探测读到其他节点的就绪状态（`qc-snap-fixture-diagnosis.metadata.txt`）。`24bc2b2` 使用独立端口分配、存活检查和选主等待，要求 260 个初始对象全部写入。修正后两处边界共跑三次，均实际退出 86、同根恢复、读取 260 个对象并再次写入，3/3 且无跳过（`qc-snap-fixture{,2,3}-20261120-*.log`）。这些定向结果不改写两次失败的整组记录。
- `c9d0d39` 普通版重建成功；同候选 CTest 35/36（标注租约释放落盘失败断言），Python/Worker 2079 通过、1 失败、1 设置错误、13 跳过。血缘查询重放两项均通过；其余红项为 `competing-cas` 场景切主后创建包 503，以及训练 GC 三节点 fixture 未就绪。原始日志为 `qc-close.fMwFpd.{ctest,python}.log`，不以早期通过结果覆盖本轮失败。
- 节点日志显示训练 GC 的 node-3 因 HTTP 端口被占用而启动退出，未进入 GC 场景。`competing-cas` 的 503 则已在两次全量复发：健康节点日志持久化分别耗时约 412/523 ms，超过 append RPC 截止时间，新 Leader 未能及时获得多数派确认。底层 I/O 延迟原因及负载下可用性仍未解决，不能以隔离通过或吞掉 503 关闭。
- `c9d0d39` 独立 failpoint 全量 `qcfpclose.61Vq5L.log`：29 通过、1 失败、无跳过，两处通用快照均通过。QC 专项 `before_restore` 的 Leader 实际安装索引 204，测试错用了另一副本的本地索引 301。`d096c12` 按 Leader 导出及实际安装边界验收，同时保留故障前 QC 水位和监听前恢复检查。修正后该模块 2/2，无跳过（`qcqsnap.9tlM3i.log`）。
- 标注租约失败写批未改变租约，但失败后 Raft 可重试已提交命令。`b2ce97b` 在同步 apply 失败时核对租约，另测入口映射 503；单测连续 5 次通过（`qcrecheck.iVGlf9.annotation.log`），未改生产行为。训练 GC 的 `3d7846e` 仅在自有节点确认端口绑定失败后有限次重建测试集群，其他故障照常失败。更新后所有用例进入测试正文，定向 6 通过、1 失败（`qcrecheck.iVGlf9.training.log`）；失败发生于 `shared-pin-raw` 的上传准备，Raft 慢写与选主变化伴随 `assembly_in_progress` 409，未执行到该用例的 GC 断言。
- `3d7846e` 独立 failpoint 整组 30/30、无跳过（`qc-final-check.6u0EGk.failpoint.log`），包括两处通用和两处 QC 快照边界。同一轮 CTest 35/36，新增 Raft 追加合并失败源于固定 apply 暂停和施加耗时耗尽等待预算。`3de297b` 移除固定暂停，保留真实阻塞、在途窗口、追加次数、逐条结果及重开后水位断言；独立三次各 463 项通过，随后 CTest 36/36（`qc-raft-close.Mmebt0.ctest.log`）。
- `4ca0b0a` 只在切主后的快照填充循环为准确命中的提交未确认 503 使用同键同体、有界重试，保留每次失败响应。8 项重试定向用例及两种发布竞争/恢复参数通过；后两项各有 120 个唯一、已确认且可读的包，本次未触发真实 503。不声称生产提交延迟已消除。
- 训练 GC 的 409 已在 WAL 中确认：同一 `begin_assemble` 在不同任期重复追加，首条进入装配状态，第二条返回冲突，原请求未开始装配。`f8c099a` 只在确定本地未追加时自动重发；本地或转发的旧装配命令若遇换任，只在限定窗口内核对仍存在、身份相同且已提交并施加的原条目。Raft 定向 480 项、真实装配入口定向 247 项均无失败（`qc-local.aueRbd.{raft,assembly}.log`）。装配回归检查会话终态、Blob 正文与摘要、单条装配 WAL 及相邻换任条目。不改变正常超时、远程 RPC 响应不明确时的行为，也不替代旧装配进程死亡后的恢复或新版接管协议。

## 完成度矩阵

分母取实施计划 §10 的四个批次和 §11.1 的 25 个场景。`PASS` 表示已有相符的执行证据，
`OPEN` 表示工程验证未完成，`BLOCKED` 表示需要外部工件、真实数据或契约裁决。
`OWNER-WAIVED` 仅用于有签署记录的豁免，本表暂无此类记录。场景允许分层验证，批次还须满足各自交付门槛。

| 批次 | 状态 | 证据与未完成项 |
|---|---|---|
| B1 | PASS | Worker 完整性拒绝原因回归与 Web 历史原因展示通过。 |
| B2 | BLOCKED | 配置、任务冻结、能力领取、报告工作流和候选本地套件均已验证；跨版本启用仍需 T24。 |
| B3 | BLOCKED | 真浏览器审核、训练阻断、整集曲线定位、导出隔离、训练 GC 和 T23 本地故障场景已验证；部署级异地恢复演练仍待外部环境。 |
| B4 | BLOCKED | 需要 T24 发布裁决及混跑证据、按来源隔离的真实试点样本、双人独立评审、分歧归因和负责人签署。 |

| 场景 | 状态 | 证据与未完成项 |
|---|---|---|
| T01 | PASS | `test_plan_matrix_b.py` 验证无标签映射时的语义 REVIEW。 |
| T02 | PASS | `test_plan_matrix_b.py`、`test_mm_event.py` 验证合法空集、瞬时事件和标签定义。 |
| T03 | PASS | `test_qc.py`、`test_batch5_annotation_behavior.mjs` 覆盖拒绝原因与历史展示。 |
| T04 | PASS | `test_quality_camera_failure_e2e.py` 的零视频、不可解码文件和短文件服务端/准入链路，加原 `test_quality_missing_camera_e2e.py` 缺一路链路，在 cv2 4.13 与 4.6 各 4/4（`qc-t04-faults-20261119T180327Z-cv*.log` 与前述两个 `qc-t04-*final*.xml`）。故障夹具不作为真实检出准确率证据。 |
| T05 | PASS | `test_mm_camera.py` 的流水线读取失败回归、服务端 QC 证据读取失败回归。 |
| T06 | PASS | `test_truncated_but_openable_video_is_derived_artifact_review` 验证可打开但截断的派生视频归因。 |
| T07 | PASS | `qc-t07-static-advisory-2.log` 验证静止高亮样本为 REVIEW，重复帧和亮度仅生成提示。 |
| T08 | PASS | `test_mm_time_axis.py`、`test_plan_matrix_b.py` 覆盖时轴倒退、重复、缺口和低频。 |
| T09 | PASS | `test_plan_matrix_b.py`、夹爪规则回归验证不从运动候选推断抓取结果。 |
| T10 | BLOCKED | 非 `feedback` 来源已禁止 MM-G04 跟随结论。过期语义需数据负责人确定反馈时钟、采样时间戳和最大有效年龄。 |
| T11 | PASS | `test_plan_matrix_b.py`、`test_mm_joint_gripper.py` 验证左右侧独立与缺失覆盖。 |
| T12 | PASS | `1e36f6e` 的事件外夹爪候选与结束依据回归。 |
| T13 | PASS | `1e36f6e` 的多物体、重抓、交接和事件重叠回归。 |
| T14 | PASS | 工作流限制审核及事件确认回归拒绝硬拒绝项和错误语义。 |
| T15 | PASS | 工作流限制审核、训练准入和真实浏览器审核回归。 |
| T16 | PASS | `testRetryTaskIdentity` 验证普通 retry 沿用原冻结配置。 |
| T17 | PASS | `testRecheckConfigChange` 和三节点复检证明换代、历史保留及重新排队。 |
| T18 | PASS | 工作流回归覆盖迟到与错绑。Worker 完成回报定向覆盖丢响应后读回确认。 |
| T19 | PASS | `testCapabilityContractVersions` 和领取网关/Worker 能力回归。 |
| T20 | PASS | `6c4668a` 的 Web 项目与切集隔离断言、撤权后的 HTTP 回归。 |
| T21 | PASS | `testIssueSummaryProjection`、`test_issues_chunk.py`、`testMmEvidenceContract` 覆盖分块与超限。 |
| T22 | PASS | `testVersionReferenceProtection`、`testQualitySubmissionFreeze` 与冻结提交前故障回归。 |
| T23 | PASS | 本地缩比覆盖六项事务的提交前/后恢复、复检切主、两处 QC 快照安装及三节点冷备；最终故障套件 30/30。部署环境的异地恢复演练不在此本地通过范围内。 |
| T24 | BLOCKED | 现有命令版本门控和历史重放回归已执行。需要可追溯、支持 cv=10 且无新版解释语义的旧工件，以及负责人批准的升级方案。 |
| T25 | PASS | `test_return_recheck_failure_and_four_outcomes`、`test_rework_assignment_permissions_and_three_returns` 及工作流返工和隔离恢复回归。 |
