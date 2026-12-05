# 血缘写 v2 激活协议 cv13 草案（P4）

> **Stage B 生产协议仍是草案，未批准、未实现、不启用。** 本文不含任何生产接线、命令登记、
> apply 分支、磁盘键或能力声明。当前 `kCurrentCommandVersion`、`kLineageCommandVersion` 与
> `GET /v1/lineage/capability` 报告的 `command_version` **仍为 11**；cv12 仍只是未实现的预留号。
> 在 Stage B 获批并实现之前，生产二进制**不会登记、追加或施加**本文件描述的 cv13 激活命令，
> 现有 cv≤11 日志的回放语义保持不变。

相关权威：实施状态 `docs/lineage-implementation-status.md`（P2–P5 现状与“必须保留的未证范围”）；
设计 `docs/data-lineage-design.md` §14.3；既有纯门槛 `include/engine/lineage_activation.h`；版本判定
`src/engine/engine_apply.cpp:118-121`；启动水位检查 `src/engine/distributed_engine.cpp:73-92`；
Raft 提交与 `applyCommitted`（`include/engine/raftnode.h:644-651`）以及 MetaState
`state/max_command_version` 水位。

## 0. 结论先行（供裁决定夺）

- 本文**只**描述“激活一次、绑定一次、证明一次”的最小协议面：一个 leader 内部的激活条目，及其
  施加后写入的非业务证明记录。**不**引入任何业务、项目、配置或事实类公开 op。
- P2（共享 append 预检 + `predecessor_conf_in_flight`）与 P3（锁内复核）的现有证据是
  `tests/engine_command_version_unit.cpp` 与 `tests/engine_raft_membership_unit.cpp` 两个**单元**测试：
  它们在 Raft 真实“未决成员配置”场景里用一个**合成的 cv13 载荷**（测试自制字节，非生产编码）验证拒绝/
  放行形状，**不**是 `tests/engine_lineage_*` 血缘工具，也**不**等于本协议已实现或已验证。
- 分两阶段推进：**Stage A**（获批后）只做无消费者的离线编解码/模型与夹具；**Stage B**（需另一次
  显式发布/兼容裁决）才讨论精确的内部 cv13 白名单。本文**不**抬高已接受版本区间、**不**放松
  max-cv 水位/启动检查。
- 本草案刻意不发明签名、线协议、凭据格式或 rollback 保证；未决项集中见 §9。

## 1. 当前不变式（起草时的仓库事实）

1. 版本：`cmd::kCurrentCommandVersion = 11`（`include/engine/command.h:41`），
   `kLineageCommandVersion = 11`（同文件 :86）。二者本轮均不改。
2. apply 侧：命令版本高于本节点最高版本即 `haltApply`（`src/engine/engine_apply.cpp:118-121`）；
   水位只在通过版本判定、真正要施加的命令上抬高，并接入同一 WriteBatch（同文件 :137+）。
3. 启动侧：仅当**已持久化的** `maxCommandVersion() > kCurrentCommandVersion` 时，旧二进制才拒绝
   启动（`src/engine/distributed_engine.cpp:73-92`）。该水位只在“经批准的新版本真正 apply 了 cv13 且
   与证明同批写入”或“安装了一份满足资格的快照状态”时才会被抬到 13；**物理上 append 了一条未提交的
   cv13 日志本身不会**让旧二进制拒绝启动。旧二进制是否会因 cv13 **apply 阶段**而停：只有已提交的 cv13
   日志到达它的 apply 并因 `engine_apply.cpp:118-121` 触发 fail-stop 时才会，这与其启动检查是两条
   不同的路径。
4. 现有 cv≤11 历史日志回放路径与本协议无关，保持逐字节不变。

**推论（必须如实声明的边界）**：在 Stage B 被显式批准之前，
- 所有 `cv=13` 的命令在 apply 与预检**仍然一律 fail-stop 或不被接受**，不存在“部分放行”。
- **不得**声称“任何 ≤11 的磁盘都仍能启动”：一旦有 cv13 与其证明/水位同批落盘（或安装了合格快照），
  旧二进制就会拒绝启动。append 了但**未提交**的 cv13 日志，以及“首条 cv13 已提交到 apply 之前”的
  窗口，都**不**是安全窗口，不得据此宣称旧进程仍兼容。
- 因此**在任何激活之前，把旧二进制与旧实例隔离是一条显式的部署前置条件**，由发布流程保证，而不是
  本文或代码提供的运行时保证。
- 本文**不**提供、**不**暗示滚动升级或降级安全；混跑语义仍属 `data-lineage-design.md` §14.3
  所述“尚未闭环”。见交接 §7。

## 2. 两个阶段

### Stage A：无生产消费者的离线编解码

- **已验收（2026-11-20）**：`include/engine/lineage_cv13.h` 仅由测试使用，验收证据见
  [实施状态](lineage-implementation-status.md)。这不构成 Stage B 的批准或实现。
- 只新增：cv13 载荷的**纯离线编解码/模型**（结构体、严格 JSON 编解码、规范化与限量校验），
  以及对应的纯单元夹具与负例。
- 明确**不做**：不登记 op，不接入 `commandVersionAcceptedForSubmission`/Raft/apply，不加 apply 分支，
  不写任何磁盘键，不在 `GET /v1/lineage/capability` 或任何支持声明里出现 cv13。
- 证据边界：Stage A 的单测通过 ≠ P4 已实现；只是“编解码与判据的合成证明”，沿用 P2/P3 同类口径。

### Stage B：需独立发布/兼容裁决（本文不平替）

- Stage B 的门槛是**精确的内部 cv13 白名单**：显式枚举允许以 `cv=13` 出现的 op 名（本文示例仅
  `lineage_activate_write_v2`），且——
  - **不**抬高对外的 `kCurrentCommandVersion`/`kLineageCommandVersion`（仍 11）；
  - **不**扩大“已接受版本区间”；
  - **不**弱化 `max_cv` 水位或启动检查的口径（见 §1.3）；
  - 白名单之外任何 `cv=13` 仍 fail-stop。
- 该白名单是 Raft/apply 的内部判别，不进入公开能力广播，也不改变 `cluster_version_too_old` 的
  现有语义。是否落地、以何种发布顺序落地，由 Stage B 裁决单独决定，本文不预先认定。

## 3. 激活载荷（leader 内部，规范字节）

仅由**当选 Leader**构造，不广播为公开 op，不接受业务/项目/事实负载：

```json
{
  "cv": 13,
  "op": "lineage_activate_write_v2",
  "schema_version": 1,
  "domain": "lineage_write_v2",
  "request_id": "<stable bounded ASCII>",
  "configuration": {
    "conf_index": 0,
    "voters": ["<id>", "..."],
    "learners": ["<id>", "..."]
  }
}
```

规范要求：

- 顶层键集合封闭：`cv, op, schema_version, domain, request_id, configuration`，未知键一律拒绝。
- `cv` 必须是**整数值 13**（字符串 `"13"`、浮点、负数、缺省都不算）；`op` 固定字符串；
  `schema_version` 精确为 `1`；`domain` 精确为 `"lineage_write_v2"`。
- `request_id`：稳定、有界 ASCII（建议 `[A-Za-z0-9._:-]`，1–128 字节；ASCII 下字节数与字符数一致），
  重试时**逐字节复用**同一值，不新造键。
- `configuration`：`conf_index` 为 uint64；`voters`/`learners` 必须是**规范有序**（字典序）、
  **唯一**、**非空 id**、**无逗号与首尾空白**的数组（沿用现有成员集结构判据的 `isWellFormedRoleSets`
  口径：至少一个 voter、voter/learner 不交叠、无重复）。`learners` 允许为空数组。
- 出处（provenance）只取**条目实际位置**的 `log term/index`（施加时由 Raft 提供），
  **不**采信调用方或载荷 JSON 里“自报已 applied/自报 term/index”的字段。

**限制值（临时建议，仅本 schema，待裁）**：规范化必须在任何昂贵循环之前先做**预算**判定，避免用超大
输入驱动 O(n²) 校验。临时取值（非现有语料的不变式，可更严）：

- 编码硬上限 **96 KiB**（超出即拒绝，不截断）；
- 单个节点 ID **≤128 UTF-8 字节**（**仅**本 schema 的约束，不推广为全局 ID 规则）；
- 参与成员（voters + learners）总数 **≤512**；如需更小则给出**显式合并上限**，不得隐式截断。
- 规范化解码必须拒绝：重复 JSON 键、未知键、缺失键、`voters`/`learners` 未字典序、空 id、含逗号或
  首尾空白、voter/learner 交叠、无 voter、非 uint64 的 `conf_index`。

### 3.1 追加前预检（DRAFT，append 之前）

- **初次尝试**要求**每一位** voter 与 learner 都经过**已鉴权**的**显式域确认**，并对**精确取样的**
  成员配置与**当前** term/leader epoch 给出肯定；每条观测都绑定到**预期 append 令牌**和**当前实例
  incarnation**。未经鉴权或身份不符一律不算正证据。
- **既有覆盖当前提交配置的 applied 证明**可作为**唯一**豁免来源：只能豁免**确认不可达**（连接拒绝/
  超时）的成员；**绝不**豁免显式不支持、格式错误/解析失败、未知错误或**陈旧**（旧 term/epoch/conf）
  观测。
- **同一成员集、不同 conf_index** 视为不同证明，**必须**重绑定（复用 `requiresRebind` 的语义）。
- 本节的鉴权、传输信任与 incarnation ID **尚未设计**（见 §9）；因此 **Stage B 被阻塞**，本文不发明
  签名或线协议。
- **不在 `m_mtxRaft` 持锁期间做任何网络 I/O**：确认在锁外收集完成；随后在**持锁**下，把锁外采样的
  观测与“追加令牌 / 未决成员配置 / 角色 / term / epoch”在**紧邻 append 之前**做一次比较。若期间发生
  变化，则按“同一稳定 request”重试（适用时），**不**静默接受旧采样。
- 必须区分两类拒绝：**追加前拒绝**（准入不满足，日志尾未变：`lastIndex` 不变、
  `sp_raft_propose_append_batches_total` 不增）与**追加后**结果（提交/apply/UNKNOWN）。
- **不声称** P3 已在本节意义上验证了“令牌/能力比较”：现有 P3 单元测试只覆盖“在途成员配置下 cv13
  被拒、释放后放行（只到 append）”的形状；针对本节 append 令牌/CAS 的专门测试属**另行新增**，不是
  P3 既有结论。

## 4. hold（持有）的语义

- 推荐：**不引入新的 commit-hold**；而是用“**追加前资格**（§3.1）+ 对**确定性 apply** 的普通**有界**
  确认”。二者是两个相互配合的环节，**不是**二选一。
- “held”若要一个名字，指**追加之前的准入裁决**（§3.1 通过）或对已提交条目**等待有界确认的 apply 响应**；
  **不**是对 Raft 做阻塞式 commit 持锁，也**不**在最终 apply 之后额外“持有”一个提交阀门。该措辞选择
  仍需 Lead 确认（§9 第 2 项）。
- 若在**append 之后**发生超时/换主，结果为 **UNKNOWN**：复用**同一** `request_id` 与同一指纹重试，
  **不**新建键；既**不**撤销已落盘的提交，也**不**保证下一次一定不 append。
- 初期沿用**现有有界等待**并返回 UNKNOWN，不新增超时参数。

必须区分的状态（互不折叠）：

1. **append 前拒绝**：准入不满足，日志尾未变（`lastIndex` 不变，`sp_raft_propose_append_batches_total`
   不增）。
2. **冲突后缀截断**：仅截断未提交后缀，不影响任何已提交条目。
3. **正常提交**：多数派匹配后推进 commitIndex。
4. **apply**：状态机施加。
5. **applied 结果**：写入证明记录并抬水位成功。
6. **历史上已施加、当前不可用**：成员配置已变更时，旧证明和水位仍保留，但该证明不授权当前配置。

**重试与重复**：一次重试**可能**在日志里追加**重复条目**，但**不会**重复改变状态（apply 的确定性真值
函数保证同一 `id`+指纹重放到同一结果）；不得承诺“真实链路绝不重复追加”。
若结果为 UNKNOWN 后成员配置变更，不得用新配置重写同一请求的载荷。应先查询原请求结果；无法确定时继续报告
UNKNOWN。查询接口及保留期限是 Stage B 的前置设计项。

### 4.1 施加失败：结构性 vs 暂态

- **结构非法**（确定性损坏/不兼容，例如载荷形状非法、配置前缀不匹配、无法解释）：属**确定性失败**，
  结果是对该条日志 **fail-stop**，**不**施加、**不** ack 为成功；重放会得到同一结论。
- **暂态失败**（WriteBatch 写失败、尚无 apply 检查点）：**不**产生持久效果，`lastApplied` 不前移，
  后续重放同一条；**不**写半条、**不**抬水位、**不**产生“applied”成功边界。
- **同 id + 同指纹** 的重放给出确定性结果；**同 id + 不同指纹** 是**冲突**，必须拒绝（不得以新内容
  覆盖旧 id 的语义）。
- **不**采纳“无界的 receipt/提案累积”：结果只保留有界、可回收的形态（见 §6 的保留问题）。

## 5. apply 时的确定性历史前缀（关键实现阻塞点）

- **禁止**在 apply 时读取“最新/实时”成员配置来判定。cv13 必须针对**确定性的历史前缀**：
  在索引 `i` 处，成员配置取“快照基 + 已提交日志在 `i-1` 处的配置折叠”。
- 现有 `m_fnApply` 回调**不携带**可信的历史配置上下文（`include/engine/raftnode.h:644-651` 的
  `applyCommitted`/`m_fnApply` 只给条目字节与索引）。因此这是 Stage B 的实现前置：需要一个新的、
  仅为 apply 期提供的只读历史前缀接口；**在此之前无法正确实现 cv13 的配置校验**（记为 blocker）。
- 在该前缀上校验：载荷 `configuration` 的成员集合与 `conf_index` 是否与 `i-1` 的历史前缀**精确相等**，
  以及条目身份（`term/index`）是否与**实际位置**一致。任一不符即拒绝（fail closed），不施加。

## 6. apply-only 的证明记录与水位的原子性

在通过 §5 校验后，**仅由被消费的已提交 apply** 生成一条非业务记录（示例键）
`lineage/activation/v1`，内容包含：`version`、`domain`、绑定的 `configuration`（`conf_index` +
规范有序 voters/learners）、**实际**施加条目 `index`+`term`、`request_id` 与其指纹。

- 该记录与 `state/max_command_version = 13` 必须在**同一个 MetaState 批次**内原子落盘：
  要么两者都成功，要么都不产生持久效果（失败不写半条；无“成功/applied”边界；重试同一请求）。
- 施加失败：不写记录、不抬水位、不产生任何“已 applied”成功边界；同 `request_id` 可重试。
- 历史标记在成员变更后**保留**，但**可用性证明**必须匹配**当前精确配置**：集合相同、索引不同
  （`requiresRebind`）不得复用。
- 瞬态证据/缓存在配置或任期变化时按需清空；**同一配置**的持久证明可跨换主存活
  （`proofCoversCommittedConf` 刻意不比现任 term/epoch）。
- rollback 只丢弃未提交的提案态，**绝不**改写已 applied 的证明。

**结果历史与保留（未决）**：只保存“最新一条” `lineage/activation/v1` **不足以**在**再次激活**之后
正确应答**更早 id** 的重试（旧 id 需要其自身已 applied 的结果，而不是被新激活覆盖）。因此需设计
**有界的持久结果历史/保留策略**及其**快照语义**（携带、安装、回收），本节尚未定稿（见 §9）。在此之前，
“单键最新记录”只保证当前激活的可用性，不保证跨多次激活的 id 幂等。

**不**声称：此 apply-only 历史证明本身即是对“attestation/信任传输”的证明，直到传输信任被决定（§9）。

## 7. 快照、安装与边界

- 快照必须在**已 applied 的边界**取样：与 MetaState/已提交 Raft 状态（`lastApplied`、已提交配置、
  水位）**一致**；可携带历史证明 + 水位 + 已提交配置。
- **允许**快照携带一份**合法的更早历史证明**，其绑定的配置**不必等于**加载时的当前配置；此时加载后
  **当前资格为 off**（该证明对现配置不构成可用性），但**已持久的历史证明本身保留**，不被删除。
- **激活前**的旧格式（format2/v3）兼容策略是 **Stage B 的开放项**，本文不预先裁定其接受边界。
- 安装必须在发布/恢复意义上**跨各存储原子**完成（install 标记下先校验后提交）；能力允许时应**在变更
  任何状态之前**就拒绝不支持/不匹配的输入；安装中途被打断时节点必须保持 **non-ready**，不得对外服务。
- **只清除瞬态证据**（每实例的观测/在途/指针等此前可能支撑豁免的状态）；**不清除**合法且持久的
  历史证明。
- **不**从原始文件复制、快照头或未知/更旧的不受支持格式**推断**任何证明；无证明的旧快照只在**低于
  激活水位**时允许；拒绝任何“盲目回滚/持久水位下降”。
- 损坏、配对不符（证明与水位不成对）、或运行时不支持：一律 fail closed。

## 8. 验证矩阵（≤12 行，现有缝口）

状态标记：**已测**＝现有仓库证据（引用具体测试/二进制）；**提案/NOT_RUN**＝本草案建议、尚无证据。
Raft append 令牌/CAS 是指**另行新增**的专门测试，**不**算 P3 既有结论。

| # | 关注点 | 现有缝口/方式 | 现状 | P4 获批后目标（提案/NOT_RUN） |
|---|---|---|---|---|
| R1 | 版本/能力 | `command.h:41` 映射；`/v1/lineage/capability` 只读报告 | **已测**：`kCurrentCommandVersion`/`kLineageCommandVersion`/`capability.command_version` 均为 11；`cv12` 的提交与实际 apply 仍被拒（即便 Raft 直接接受，也不因此启用） | Stage B 精确白名单；对外仍 11 |
| R2 | schema/编码 | Stage A 纯解编码夹具（新增） | 不存在 | 严格 schema；先预算后校验；未知/重复键/越界/重复角色拒绝 |
| R3 | 回放不变 | 现有 cv≤11 回放单测 | **已测**：逐字节不变 | 不变（判别性：破坏即失败） |
| R4 | 日志尾 vs 已提交 vs apply+DB | 真 Raft：`lastIndex`/commitIndex/DB | **已测**：三态可分别观察（cv≤11） | 追加前拒绝不增批计数；提交后才 apply |
| R5 | 在 pending 配置下的拦截 | `tests/engine_command_version_unit.cpp`、`tests/engine_raft_membership_unit.cpp`（合成 cv13 载荷，真实未决配置） | **已测**（P2/P3 形状）：在途时 cv13 被拒、cv11/cv12 照旧、释放后 cv13 恢复（只到 append） | 见 R6：不据此声称令牌/能力已验证 |
| R6 | append 令牌/CAS（§3.1） | 需**另行新增**专门测试 | **N/A**（现有 P3 不覆盖） | 锁外采样、锁内紧邻 append 比较；变化即稳定 request 重试 |
| R7 | 崩溃（durable 前/后） | 可用 C++ 钩子/进程 kill（build-grpc，failpoint 关闭） | 未覆盖 cv13 | append 后 UNKNOWN 可重试；不撤提交；不重复改状态 |
| R8 | rollback/截断 | 冲突后缀截断 | **已测**（只截未提交，cv≤11） | 绝不改已 applied 证明 |
| R9 | 同键/幂等/term | 复用 `request_id` | 不适用 | 同 id 同指纹确定性；不同指纹同 id 冲突；换主后旧观测作废 |
| R10 | proof+wm 原子失败 | `MetaState::failNextBatchForTest()` | 不适用 | 失败无半写、无 applied 边界 |
| R11 | 快照 v2/v3 与 pending install | 快照 v2/v3 **分别**测；install 钩子 | **已测**（格式/安装既有行为，cv≤11） | applied 边界取样；更早证明保留但资格 off；中断安装 non-ready |
| R12 | 混跑/降级 | 旧二进制启动检查（`distributed_engine.cpp:73-92`） | **隔离单测**：启动/降级 fail-closed 各自独立 | 混跑 **NOT_RUN**；仅测隔离启动/降级，**不**把滚动升级测成“接受” |

证据须绑定：server/binary SHA、完整命令、原始日志、退出码；仅 build-grpc；failpoint 关闭。

## 9. 明确未决（须 Lead 批准）

1. **范围**：仅激活、不涉及任何业务/项目/配置/事实 op——是否采纳。
2. **hold 语义**：采纳“不新增 commit-hold、以追加前资格 + 有界 apply 确认”的组合，以及“held”的措辞；
   初期不新增超时，沿用现有有界等待与 UNKNOWN——是否采纳。
3. **规范 schema/键/限制值**：`lineage_activate_write_v2`、`lineage/activation/v1`、`schema_version=1`、
   96 KiB 硬上限、ID ≤128 UTF-8 字节（仅本 schema）与成员总数 ≤512（或更小的显式合并上限）——是否定稿。
4. **历史前缀上下文与信任凭据**：apply 期只读历史配置接口（§5 blocker）的形态；§3.1 所需的**经鉴权的
   传输信任**与**运营发布范围/incarnation ID**（当前尚未定义）；**鉴权/传输/incarnation 未设计前
   Stage B 保持阻塞**——是否先决。
5. **启动/格式兼容**：Stage B 白名单如何在不抬高对外版本、不弱化启动检查的前提下落地；**激活前
   format2/v3 兼容策略**；旧快照无证明的接受边界——需 Stage B 单独裁决。
6. **结果历史与保留**：单条最新记录不足以保证跨多次激活的旧 id 重试；需设计有界持久结果历史/保留与
   快照语义——是否先决。
7. **append 令牌/CAS 专项测试**：§3.1 的锁内比较/重试需**另行新增**专门测试（非 P3 既有证据）——是否纳入。

## 10. 不改动项（明确边界）

- 不改 `kCurrentCommandVersion`/`kLineageCommandVersion`（11），不启用预留的 cv12，cv≤11 回放不变。
- 不改 Raft quorum/commitIndex 语义；**不在 `m_mtxRaft` 持锁期间做任何网络 I/O**；不转发过期证据。
- P5、S1 真实切换、outbox/GC/rebuild 均**不受**本草案影响。
- 不新增生产 producer/registry/apply 分支、磁盘键或支持声明；本文**未执行**任何编译/测试/命令。

## 11. 既有测试与 P4 证据的区分

- `include/engine/lineage_activation.h` 是**纯门槛**；P2/P3 的现有证据在
  `tests/engine_command_version_unit.cpp` 与 `tests/engine_raft_membership_unit.cpp`：恰在**真实未决成员
  配置**场景里用**合成的 cv13 载荷**验证“在途拒绝、释放放行（只到 append）”的形状。它们**不**是
  `tests/engine_lineage_*` 血缘工具，也**不**构成 P4（cv13 载荷/append 令牌与 CAS/held/truncate/
  apply-only/proof+水位同批/快照携带清证）已实现或已验证。
- **Raft append 令牌/CAS（§3.1）** 的专门测试属**另行新增**，不能引用为 P3 既有结论。
- 现有通用测试（成员变更、Raft、HTTP 血缘）通过 ≠ cv13 协议可用；P4 的每条结论都必须绑定 §8 表中
  对应行的真实二进制证据与 SHA/原始日志/退出码。
