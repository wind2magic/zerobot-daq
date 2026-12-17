# 数据血缘首版实施状态（2026-11-11，2026-11-24 回填）

本文记录 `docs/data-lineage-design.md` 契约下的实际落地与验收边界；设计正文仍是权威定义，
此处只说明“哪些已做、证据在哪、哪些未做”。未关闭项不得在验收矩阵中标记通过。

> **2026-11-24 文档回填**：`CAP-LINEAGE` 的能力状态按代码/API 记为 `CURRENT`（不再写
> `DESIGNED`）；验收未闭环项不变。已同步 `api.md`、`data-loop-joint-acceptance.md`、
> `data-lineage-design.md` 与 `examples/lineage-v1/README.md` 的血缘状态说明。

**阅读口径（2026-11-18 修订）**：本文分三层，互不推导。

- **实现**：代码已落点，不代表契约已验收；"已实现"≠"已验收"。
- **历史结果**：以往轮次跑过的 smoke/回归，保留原结论但标注时间与范围，不因本轮新证据回填。
- **新证据**（§新证据分阶段）：本轮可复核的原始日志。其覆盖范围严格以日志自述为限。
  局部通过不改变验收未闭环状态；能力状态按代码/API 记为 `CURRENT`（见 `docs/data-loop-joint-acceptance.md`）。
- **`/tmp` 证据易失**：下列 `/tmp` 路径在机器重启或临时目录清理后可能消失。
  若日志不可读，应记为"原始证据当前未能定位"，不得据记忆补写结论或另造路径。

## 已实现

| 能力 | 落点 | 证据 |
| --- | --- | --- |
| 身份/规范化/分片（native@1） | `include/engine/lineage.h`、`src/engine/lineage.cpp` | 规范向量摘要逐字节一致；`engine-lineage-unit` |
| cv=11 命令（**共 12 条**：`lineage_admin`/`ingest`/`import_commit`/`conflict_resolve`/`rebuild`/`backfill_task`/`outbox_ack`/`review_drain`/`import_state`/`import_transition`/`query_publish`/`query_purge`） | `include/engine/command.h`（`s_mapMinVersion` 逐条登记为 `kLineageCommandVersion=11`）、`engine_apply.cpp` | `engine-command_version-unit`；血缘命令族自身固定为 CV11（12 条登记 op，不随二进制上限漂移）。共享工作树的全局上限 `kCurrentCommandVersion` 为 **CV48**（QC Worker 就绪；截至 2026-12-07）。**历史歧义**：旧稿在 :43 列"五项 getter"、:82 列"四项"并称"应区分历史 cv11 import_state"，均系同一批 12 条的**分组列举**而非完整清单；现行以源码 12 条为准 |
| 规范存储、事实身份去重、矛盾组、登记序号 | `src/engine/lineage_store.cpp` | 原子批次；“同身份异摘要”生成冲突 |
| 六个内部适配器 | `src/engine/lineage_adapters.cpp` | 六份示例 native_fact 逐字节一致；336 项 |
| 十二类外部解析器 | `src/engine/lineage_external.cpp` | 422 项；示例交付 9/9 解析 |
| 导入创建/校验/定位/解析/逐项状态 | `src/engine/engine_lineage.cpp`、`lineage_import.cpp` | 单测 + 2026-11-18 单节点真实 HTTP 2 用例（见 §新证据 U1；`/tmp`，日志生命期有限） |
| 固定水位 trace/impact、报告发布/续页/JSON/CSV/清理 | `lineage_query.cpp`、`engine_lineage.cpp` | 查询核心 720 项；导出含逐证据可读性覆层 |
| 证据查询、矛盾列表/详情/人工决定 | `engine_lineage.cpp` | 代码落点；冲突闭环/旧 revision 409 未经真实 HTTP 验收（历史"真实 HTTP 冲突闭环"仅弱 smoke 口径，见 §历史结果） |
| 补登记（已发布包）与索引重建 | `engine_lineage.cpp` | HTTP 202：BACKFILL/REBUILD 任务可读回 |
| outbox（包发布）与转换登记 | `engine_gc_chunk.cpp`、`engine_package.cpp` | 发布命令与 outbox 同批落盘；CV26 转换/QC `lineage_facts` 由 apply 并入同一写批（2026-12-07 静态源码复核，见 §首版实现与限制 1） |
| 血缘 HTTP 路由 | `src/api/handlers.cpp`、`gateway.cpp` | 能力/解析器/导入/查询/导出/证据/矛盾/补登记/重建/开关 |
| 离线 check/pack、Python SDK | `python/sp_admin/lineage.py`、`python/sp_client/lineage.py` | 24 + 40 项 |
| Web 页面与侧栏入口 | `web/src/pages/lineage/**`、`Sidebar.tsx` | 211 项 node 测试；tsc 通过 |

## 已修复的正确性项

| 项 | 状态 | 证据 |
| --- | --- | --- |
| apply 无条件授权复核（缺上下文即拒） | 已实现 | `engine_lineage.cpp` 入口 `lineage_auth` 校验；`lineage_auth.h` |
| 写命令带 actor/session/permission 上下文 | 已实现 | `commitLineage()` 注入；HTTP 走 user，内部走 internal |
| 统一幂等：同键同指纹回放、异指纹 409 | 已实现（导入/查询/矛盾/purge/补登记/重建） | `applyLineageCommand` 幂等外层；HTTP 回归 |
| 资源 ID 不含当前时间 | 已实现（import/rebuild/backfill） | 由稳定请求字段派生 |
| 批内去重与批内冲突 | 已实现 | `LineageStore::ingestRecords` 暂存索引 |
| 冲突变体正文可审计（evidence 可读） | 已实现 | 变体保存 fact；`lineageGetEvidence` 回退扫描 |
| internal 白名单（`internalMayRun`，**当前 cv11 六项**：`ingest`/`outbox_ack`/`backfill_task`/`rebuild`/`review_drain`/`import_state`） | 已实现（源码为准） | `lineage::internalMayRun`：`include/engine/lineage_auth.h:26-32` 实返**六个**字符串；同文件头注释与函数注释仍写"四类/四项"、旧稿只列五项，**均系陈旧注释，以返回值为准**。`import_state` 属历史 cv11 面；**目标新 worker 面五项**（不含 `import_state`），**新协议未上线** |
| 外部身份按 op 派生必需权限，不信任命令自报 | 已实现 | `lineage::requiredPermissionFor` |
| 缺凭据返回 401，不再隐式降为 internal | 已实现 | `lineageUserAuth` 返回 optional |
| 授权先于幂等命中 | 已实现 | `applyLineageCommand` 先鉴权后查缓存 |
| 内部 rebuild 必须绑定已登记任务（项目/state/epoch） | 已实现 | `internalTaskBound` |
| 更正链语义：父未到 pending、跨主体/自指成环/跨 producer invalid、多跳祖先校验 | 已实现 | `validateCorrectionChain`、`collectCorrectionAncestors`、`findIdentityAnyProducer` |
| pending 反向等待索引与父到达入待复核队列（≤100） | 已实现 | `LineageStore::pendingKey`、`lineage/review/<seq>` |
| 待复核队列消费：重放等待者并生成新登记序号 | 已实现 | `processReviewQueue`（保留首次接收状态） |
| 复核 CAS：父记录 sha 变化则跳过并保留队列 | 已实现 | `expected_parent_sha256` |
| 60 秒兜底扫描（ticker → `lineage_review_drain`，仅 Leader） | 已实现 | `lineageReviewSweep` |
| capability 三态：能力布尔按实现上报、`backfill_state` 动态读任务、feature 关闭拒绝导入 | 已实现 | `lineageCapability`、`lineageCreateImport` |
| 查询预算：扫描边数/单调时钟/报告字节 | 已实现 | `kMaxScanEdges`/`kQueryTimeoutMs`/`kMaxReportBytes` |
| 项目配额：报告数 10000、活动导入 1000 | 已实现 | `lineage_quota_exceeded` |
| 导入任务状态机：QUEUED/epoch/attempt/lease 字段 | 已实现 | `lineage_import_state`、`lineage_import_commit(expected_epoch)` |
| 导入取消/重试：epoch CAS、attempt 上限、状态校验 | 已实现 | `lineage_import_transition` |
| 导入后台恢复（独立 worker 每 2s 领取 QUEUED（最小年龄 1s），解析并推进终态） | 已实现 | `lineageImportSweep` + `materializeImportTask` |
| 导入纯异步：创建只入队返回 202，后台 claim/解析/finish | 已实现 | `lineageImportSweep`；单测口径（真实 HTTP 轮询未在新证据中单列） |
| 实体状态修订链（PENDING→KNOWN 追加，按 as_of 回溯） | 已实现（仅该转移单测覆盖） | `revisions` 数组；查询按水位取最后状态；未见跨水位多翻转契约验收 |
| 导入任务严格契约 + 内部状态独立记录 | 已实现 | `lineage/import_meta/` 存 epoch/lease/路径 |
| 索引 generation：重建生成新代、实体/边带代、查询按 active 过滤 | 已实现（离线切换） | `lineage/generation/`；`u64Generation`；**仅离线切换，未做在线换主/在线切代验收** |
| 分阶段在线重建：prepare → 分页 process（写 building）→ finish（合并切换） | 已实现（阶段机） | `lineage_rebuild` 的 phase 字段；**阶段机实现 ≠ 切换验收**（未验证追平、原子切代与追平期读写） |
| 报告正文走 Blob（命令只带头部与引用） | 已实现（发布侧编码） | `encodeLineageQueryPublishBlob`；**仅编码路径**，引用保护/Blob 迁移/GC/pin 未闭合（见 §未证范围） |
| 配额计数器（reports / active_imports，读-改-写于 `lineage/quota/<project>`） | 已实现（非 CAS） | 上限判定 + 递增；`reports` 无递减路径（purge 不减），见 §未实现 6 |
| building 代双写（ingest 同时写 building 前缀） | 已实现 | 单测验证双写键与当前键 |
| outbox 后台排空（多项目、每 2 秒、Leader） | 已实现 | `lineageOutboxSweep`；单元测试验证投影 |
| 导入领取与租约：claim 置 RUNNING、epoch+1、attempt+1、lease 60s | 已实现 | `lineage_import_state(action=claim)` |
| 导入 RUNNING 超时接管：sweep 先 claim 再执行/失败 | 已实现 | `lineageImportSweep` |
| outbox 接入 snapshot 冻结（同批写条目，后台投影） | 已实现 | `engine_training.cpp` + 上下文形状单测 |
| QC 完成自动登记（CV26 同批写 `lineage_facts`，apply 内投影 platform_qc） | 已实现（静态源码复核，pending 全量回归） | `engine_package.cpp`；适配器形状单测 |
| review 追加 → outbox（同批写条目，QC 摘要取自已登记实体） | 已实现 | `engine_workflow.cpp`；形状单测 |
| 正式 submit 自动登记（CV26 同批写 `lineage_facts`，apply 内投影 platform_annotation） | 已实现（静态源码复核，pending 全量回归） | `engine_annotation_api.cpp`；形状单测 |
| 登记后自动排空待复核队列 | 已实现 | `lineage_ingest` 响应含 `reviewed` |
| 并行更正进 `PARALLEL_CORRECTION` 冲突组 | 已实现 | `correctionIndexKey` + 冲突组（两条分支均不作为依据） |
| 矛盾决定投影到边可见区间（SELECT/REJECT_ALL） | 已实现 | 决策同批写 `valid_to_seq`/`valid_from_seq`；查询按区间过滤 |
| 查询水位投影：边按 `[valid_from,valid_to)` 过滤、事实 gaps 进报告 | 已实现 | `lineageQuery` 装配；`QueryEdge.m_u64ValidFromSeq` |
| 报告边使用真实起始序号 | 已实现 | 不再写死查询水位 |

**已知限制**：直接构造 Raft 日志仍可写入带 internal 身份的命令，属于运维特权面（与其它
管理命令同级）；此项由部署侧的命令通道管控，不在 apply 内可关闭。HTTP 链路始终以 user
身份经 `workflowActorAllowed` 实时复核，且 internal 白名单为 **当前 cv11 六项**——五项内部投影
（`ingest`/`outbox_ack`/`backfill_task`/`rebuild`/`review_drain`）+ 历史项 `lineage_import_state`
（`lineage_auth.h:26-32` 实测返回六个；文件内"四类/四项"注释陈旧）。**目标新 worker 面为五项**
（不含 `import_state`），**新协议未上线**。

## 首版实现与限制（cv11 历史口径）

本节保留 `cv11` 的历史实现说明（第 1 条 outbox 已按 2026-12-07 静态源码复核更新为当前口径，
其余仍为历史说明）。报告配额、导入租约和暂存索引回收的现状见下文
「P2 cv24 维护族」，其中未覆盖的线上切代、主索引及 Blob 生命周期仍按限制处理。

1. **outbox 覆盖（2026-12-07 静态源码复核）**：六类平台记录**均有登记点**，且当前源码显示
   **六类都在同一次 apply 写批内落盘**，不再有"补偿式"分支：
   - package 发布：Leader 在提交前物化 `lineage_outbox`（`engine_package.cpp:645-684`），
     apply 在 `applyBatch` 前把条目并入 `vWrites`（`engine_gc_chunk.cpp:1715-1728`）。
   - QC 完成 / conversion：完成回报携带 CV26 `lineage_facts`（`engine_package.cpp:2102-2163`）；
     apply 的 `applyLineageConversionOutbox` 在 `applyBatch` 前追加 `vWrites`
     （`engine_gc_chunk.cpp:2077-2127`）。
   - 正式 submit：CV26 同批写入（`engine_annotation_api.cpp:2891-2893`）。
   - review 追加：`vWrites` 追加 outbox 后统一 `applyBatch`（`engine_workflow.cpp:2621-2641`）。
   - snapshot 冻结：`vWrites` 追加 outbox（`engine_training.cpp:590-613`）。
   提交后的立即排空失败不去除 outbox，保留给维护 sweep 重试
   （`engine_annotation_api.cpp:2891-2893`）。
   版本删除/停用不产生新 native_fact（设计只定义六类平台记录），其可读性由导出 overlay 表达。
   **混跑缺口（2026-12-07 Oracle 复核，未关闭）**：上述“同批落盘”只是**当前源码在生产者本身
   已提供 outbox 载荷时**的事实，**不是混合版本下的完整性/安全性保证**。`publish_version_v3`
   的最低版本仍为 **CV6**（`include/engine/command.h:418`）、`quality_workflow` 普通写仍以
   **CV10** 发令（`kQualityWorkflowWriteCommandVersion=10`）、`lineage_admin` 仍为
   **CV11**（`kLineageCommandVersion`）。因此旧二进制可发出**不带血缘载荷的低 CV 命令**，新版
   apply 仍会按旧语义提交业务状态、却不补写该 outbox，且不会因版本门控被拒。故当前同批写
   **不构成混跑完整性**。待办（未关闭 P2）：按特性补齐版本门控/激活语义，并证明启用后旧
   Leader 被阻止；**当前无证据**表明启用后旧 Leader 不再提案低 CV 命令。
   **陈旧口径**：旧稿"3 类同批 + 3 类补偿式、补偿失败仅记日志并由 backfill/重试兜底"与当前源码
   不符，仅作历史说明保留，不得再作为当前状态引用。
   **状态**：以上仅为静态源码复核，**pending 全量回归与集群验证**，不构成测试或集群验收关闭，
   也不构成混跑完整性或旧 Leader 阻止证据。
2. **导入后台执行**：**创建只入队**——`lineageCreateImport` 只写 `state=QUEUED` 并返回 202，
   请求期内不解析任何材料（`engine_lineage.cpp::lineageCreateImport` 注释与实现一致）。后台 claim
   （epoch/attempt/60s 租约）→ 解析 → finish，逐项状态在后台预判
   （accepted/already_received/conflict）；解析已抽成 `materializeImportTask` 供创建与后台共用。
   独立导入 worker 每 2 秒由 Leader 领取 QUEUED（最小年龄 1 秒）或租约过期的 RUNNING
   任务并推进终态（成功/失败），覆盖崩溃恢复；正常入队任务在下一轮扫描即可被领取。
   租约为一次性 60 秒、无续期；没有多 worker 竞争（单 Leader 串行，每轮最多 3 个任务）。
   **历史歧义**：旧稿 :157 "创建请求内仍同步解析"与源码冲突，已按源码删除；
   `lineageImportSweep` 的"每轮最多 3 个"属实现参数，未做契约验收。
3. **索引 generation**：active 代记录、按代写入、查询按 active 过滤、
   **building 代双写已存在**（`lineage_store.cpp:730`：`u64BuildingGeneration>0` 时同步写
   `buildingEntityKey`/边键）、分阶段在线重建（prepare/process/finish）阶段机已具备。
   仍**未回收**历史 building 前缀（仅占空间，不参与查询）。
   **未验收**：在线切代、追平、原子切换、追平期读写一致性。
   **历史歧义**：旧稿 :156 "无 building 代双写"与 :63/:66/:96 冲突，已按源码 :730 校正为"双写存在、回收未做"。
4. **实体状态历史**：`PENDING_REFERENCE → KNOWN` 已按追加式修订链保存
   （`lineage_store.cpp` 写 `revisions`，`engine_lineage.cpp` 按 `as_of` 取 seq≤水位最后状态），
   与本表上文"已修复正确性项"一致。**残余限制**：仅覆盖 `PENDING_REFERENCE → KNOWN` 这一转移，
   其它状态回退/多次翻转与跨水位整体回溯未做契约验收。
   （2026-11-18 修订：原条目"仍原地更新、未保留修订链"与源码及上文互斥，已按源码校正。）
5. **更正链剩余项**：已做父存在性/同主体/自指环/跨 producer/多跳祖先/反向索引/入队/队列消费/
   CAS/并行更正冲突；兜底扫描由 ticker 每 60 秒对 Leader 提交 `lineage_review_drain`（最多 3 个项目），
   尚未保存扫描位置（每轮从前缀头开始）。
6. **配额**：报告数与活动导入队列上限已实现。**校正三处旧陈述**（2026-11-18 依源码）：
   - **不是 CAS**：`readQuota` 读出 → 写入端累加 → 写回元数据键 `lineage/quota/<project>`，
     属读-改-写，不在同一事务内做比较交换；并发扣减/竞争未验收。
   - **`reports` 只增不减**：全仓仅两处上限判断并递增（`engine_lineage.cpp:2339-2343`、
     `:2384-2388`）；**`lineage_query_purge`（`:2399`/`:2951`）路径不递减 `reports`**，
     故 purge 后计数持续虚高直至触顶 10000。
   - **不是纯前缀扫描**：限额判定来自元数据键读取（`readQuota`），非逐前缀枚举。
   报告正文发布侧已走 Blob 编码，但引用保护闭合与 Blob 生命周期未验收
   （§新证据 U3 的 409 为契约桩，不证服务器 CAS）。
7. **外部验收**：真实旧二进制兼容、**真实换主新写**、真机数据交接均**未执行**。
   本机三节点快照安装（§新证据 S1）**不是换主验收**，且不证明快照数据来源。
8. **自动登记覆盖（2026-12-07 静态源码复核）**：六类平台记录均有登记点；当前源码显示六类均为
   同一 apply 写批内落盘（逐条见 §首版实现与限制 1）。旧稿"3 类同批 + 3 类补偿式"为历史/陈旧
   口径，与当前源码不符。**未验收**的是全量回归与集群验证尚未重跑；静态源码复核不关闭测试或
   集群验收，也不是"未接入"。

## 历史结果（各轮原结论，保留原文口径并按时间/范围标注）

> 下列为以往轮次结论，**不因本轮新证据回填或升格**。"弱 smoke"表示脚本自带的
> 范围声明收窄（非端到端契约验收）。

| 时间 | 项目 | 原结论 | 范围与当前解读 |
| --- | --- | --- | --- |
| 2026-11-16 | 构建 / CTest / 单测 | 构建零告警；CTest **36/36**；`engine-lineage-unit` **225 项**；血缘 Python **74 项**；Web **211 项** | 范围：各套件自身。CTest 36 为当轮全量口径，与本轮 6 项子集（§新证据 U0）不同口径，不可互替 |
| 2026-11-16 | 集群层换主 | `cluster_membership_smoke.py --only a8` **ALL PASS** | **集群成员层** A8 场景；不含血缘新写，不得读作"换主后血缘新写通过" |
| 2026-11-16 | 血缘换主 smoke | `cluster_lineage_failover_smoke.py` **PASS**：换主前后能力一致、`registration_seq` 保持 2 | **弱 smoke**。水位不变只说明"未回退/未分裂"，**不等于"换主后新写生效"**；本轮无原始日志，不追溯升格 |
| **2026-11-17** | 离线 wheel+sdist | **25 通过、0 跳过**（测试代理当日记录） | **仅历史记录**；**原始 `/tmp` 日志当前未能定位**，无可复核原件，结论不升格（见 §新证据 D1） |

## 新证据分阶段（2026-11-18 采集；范围严格以日志自述为限）

> 本节只列**可复核原始日志**的证据。每条都标注"能证明 / 不能证明"。任何单条 PASS 都不
> 改变“验收未闭环”的结论。`/tmp` 路径若已不可读，记为"原始证据当前未能定位"。

| 阶段 | 证据（原始日志） | 结果 | 能证明 | 不能证明 / 不覆盖 |
| --- | --- | --- | --- | --- |
| **U0** CTest 子集 | `/tmp/sp-u0-lineage-r4-uPp2t5ca/ctest.log` | 6/6 passed（12.86s） | `engine-command_version-unit`、`engine-lineage-unit`、`engine-lineage_query-unit`、`engine-lineage_import-unit`、`engine-lineage_external-unit`、`engine-lineage_adapters-unit` 在该构建下通过 | **只测试调用 RocksDB Write 之前的注入**（预写 failpoint 路径），**不测真实 IO、不测崩溃恢复**；非全量 CTest；不含换主 |
| **U1** 真实 HTTP 2 条 | `/tmp/sp-p1-r11-diab4dXr/http.log`（只有 pytest summary 行） | `2 passed, 10 deselected`（7.50s） | 单节点本机真实 HTTP 服务上 2 条用例通过。**用例身份以执行记录为准**：本会话指定 `-k` 命名的两条用例（聚合计数 2/2；`/items` 返回 ordinal 0/1 且逐项证据自洽），执行者为同一 isolated binary、其 SHA 与冻结源码前后不变（回执可查） | **原始 log 只有 summary**，不含用例名/请求响应，故 log 本身不能独立复核是哪两条；另**不证明**换主、冲突闭环、旧任务不迁移/后台重生成结果的 ordinal 差异 |
| **U3/F1 前端三契约** | `/tmp/sp-u0-lineage-r4-uPp2t5ca/web-f1-slot/smoke.log` | A/B/C1 通过（真实 Chromium + HTTP **契约桩**）；C2 未运行 | A：路由键下迟到响应不污染 B；B：卸载代际下在途导出不落地；C1：**当前 409 形状**在契约桩下被如实接收与呈现（code 映射、请求体/CSRF/幂等键、不自动刷新） | **C1 是"当前 409 形状的契约桩"，不是真实服务端 409**——`/v1/**` 全部由 `page.route` 桩应答；**不证明服务器 CAS**；真实鉴权/权限未验收；C2（`--future-cas-race`）未运行 |
| **F1** 170 pure mock | `/tmp/sp-ab-r10-YrzaCxrz/a-f1-r10.log` | **2026-11-18** 结果：170 passed（0.86s） | 纯 mock 契约/组件逻辑 | 不触碰服务端/浏览器；**不构成契约验收**，不得与 U3 混计 |
| **S1** 三节点快照安装 | `/tmp/sp-snap-v5-1KNaqIWK/snapshot.log`；安装事件在 `/tmp/sp-lineage-snapshot-hxo5gcq1/node-1.log`（第 383 行：`engine.raft_snapshot_installed_remote` peer=`node-2`, snapshot_index=**247**, `chunked=false`） | ALL PASS（口径收窄） | format2 路径下 follower（node-2）原盘重启后 InstallSnapshot **安装成功应答**；其停机前已有事实与历史报告（sha/分页/导出）仍可用 | **不证明** ① 数据来自快照而非日志补齐（停机前全员已持有）；② 补齐了原本不存在的本地值；③ 换主/cutover；④ format3。日志无 `format` 字段，`chunked=false` 只是未分块发送 |
| **D1** 离线 wheel+sdist | **原始 `/tmp` 日志当前未能定位** | **2026-11-17**（测试代理记录）：25 通过、0 跳过 | 仅测试代理当日记录 | 原始日志不可复核；不得据本文补写命令或路径 |
| **SL1** 血缘代重建只读判据（S1 切片；与上表 **S1 三节点快照安装** 无关，勿混读） | **独立编译**：`/tmp/opencode/s1-20261119T1030Z/S1.generation_check.log`（编译/链接 + 运行均为 0，**新独立二进制 75/75**）；**现有 CTest**：同目录 `S1.ctest.log`（`engine-lineage-unit` 1/1，6.25s，`CTEST_EXIT=0`）。两项为**不同口径**：后者是既有套件项的回归，不是新判据的覆盖计数。附件 SHA 与完整命令以日志自述为准（`/tmp` 易失，见文首说明） | 编译/链接成功；独立二进制 75/75；既有 `engine-lineage-unit` 在该构建下通过 | `include/engine/lineage_generation.h` 的 `judgeFinish`/`judgePrepare` 只读判据（同一视图内读取、结论只在末尾产生、prepare/finish 结果类型编译期可判别）在**纯本地假 reader** 下按用例自述成立。**仅支持 `head == base` 固定水位**，跨水位重放 fail closed（`kWatermarkDiffers`），本切片不实现重放 | **不证明** ① 真实 `IGenerationReader` 绑定（是否真不可变快照、是否真来源分离属适配器契约，**生产适配器未接线**）；② 任何写路径（不写键、不发起切代、不覆盖 CAS/fence、无旧代回收）；③ 真实追平/切代/回收/并发；④ 摘要编码非生产持久格式；⑤ P2–P5 仍**未验收**（append 预检/锁内复核/cv13 载荷/发布边界） |
| **P2** 提交侧共享预检（2026-11-19） | `/tmp/opencode/lineage-final-20261119T150833Z/` | `engine-command_version-unit` **247/247**、`engine-admin_queue-unit` **253**、`engine-raft_membership-unit` **134**、QC workflow **1478** 项通过 | 既有提交侧版本门控与明确的 cv13 前置预检被组合成单一入口，四个门（本地锁前/拓扑后、远端锁前/拓扑后）共用；拒绝带独立错误码 `predecessor_conf_in_flight`、独立日志事件，并在管理队列里单独归类为短退避重试，原有版本错误与文案保留。**已过独立源码评审** | **仅为直接后端入口的预检证据**：**不证明**真实 Raft 锁内裁决、HTTP/wire 行为或生产 cv13 准入；P5 的 Python 端到端状态见 P5 行 |
| **P3** 锁内追加前阻断（2026-11-20） | `/tmp/opencode/p3-20261120T010914Z/`：`engine-raft_membership-unit` **172**、`engine-raft_snapshot-unit` **149**、`engine-command_version-unit` **247**、`engine-admin_queue-unit` **253** 均通过（该目录**仅 core 失败**）；`/tmp/opencode/p3-core-20261120T013227Z/`：仅改测试夹具的计时后，聚焦 core **467/467** 通过，**生产代码不变**，其余四个二进制未改动 | 上述五个套件在该构建下通过；core 的失败由**仅夹具**的计时调整消除 | 在 `appendProposeBatch` 锁内、追加前用 `fillLineageAppendContextLocked` 取样：真实 pending 配置下**合成 cv13 被拒**，`sp_raft_propose_predecessor_conf_in_flight_total` 按被拒条目计数，`sp_raft_propose_append_batches_total` 不变、被拒命令的字节未追加；混合批次只过滤 cv13，其余保持原顺序与连续索引。**已过独立源码评审** | **不证明**生产 cv13 被准入：无 codec/水位/证明载荷，**未覆盖 HTTP/wire**；`kCurrentCommandVersion` 仍为 11（12 保留、不启用）。**P5** 的本机门禁见 P5 行；**P4 因协议未定义而阻塞** |
| **P5** 配置与替换入口（2026-11-20） | C++：`/tmp/opencode/p5-cpp-20261120T022348Z/` 五个套件通过（storage **380**、core **467**、snapshot **149**、admin **253**、command **247**）+ `/tmp/opencode/p5-membership-20261120T023222Z/` 成员 **207/207**（仅修正测试夹具，服务器和其余五个测试二进制未改动）；Python：`/tmp/opencode/p5-py-20261120T024309Z/` **71/71**、零跳过，服务端 SHA `3e0f8cfcf51e5147b6e2b9db4d9e9ac30f30007c5dbb8289a9e2921d262dc6ad`（raw 第 78–81 行：本机回环移除旧成员 → 新 learner → 专用 2→3 晋升，空白模式的空盘多节点启动被拒绝） | 对应构建下六组 C++ 与 71 项 Python 用例通过 | 设种模式（`bootstrap` / `join-learner` / 缺省）与专用替换入口在本机回环上按用例通过；**独立审查只验收本机范围** | **不证明**激活后 cv≥5 的替换、多主机/mTLS/证书生命周期、Leader 在晋升未提交时丢失或普通成员变更在途时的就绪转换。`CAP-LINEAGE` 按 `CURRENT`（代码已实现）记录，验收未闭环（2026-11-24 回填） |
| **P4 Stage A** 离线编解码（2026-11-20） | `/tmp/opencode/p4-stage-a-20261120T031950Z/`：`build.cmd.txt`、`ctest.cmd.txt`、`ctest.log.raw` 和源码/二进制 SHA 清单；服务器未重建，SHA 未变 | `engine-lineage-unit` **393/393**、`engine-command_version-unit` **247/247**，CTest **2/2**；已过独立源码审查 | `include/engine/lineage_cv13.h` 只被测试使用：规范字节往返、关闭字段集合、严格整数/UTF-8/重复键规则及深度、字节、成员数边界 | **不启用 cv13**；当前与血缘命令版本仍为 11，cv12 保留。离线编解码未接入生产登记、Raft、apply、证明/水位或快照路径，见 [协议草案](lineage-cv13-protocol-draft.md) |
| **P4 B1.1** 保留日志中的历史配置（2026-11-20） | `/tmp/opencode/p4-stage-b1-context-20261120T040022Z/`：构建和 CTest 命令、原始日志、源码/二进制 SHA；服务器未重建，SHA 未变 | CTest **4/4**：Raft 核心 **535**、快照 **149**、成员 **207**、命令版本 **247** 项均通过；已过独立源码审查 | `RaftLog::historicalApplyContext` 在本地已提交、仍保留的目标条目之前查找配置，不采用更晚的当前配置；回溯有界，缺口、配置候选损坏或安装在途时返回不可用 | **只读接口，无生产调用点**。不校验整个日志的业务载荷；不证明压缩后的快照配置锚点、跨节点播种身份一致、apply 集成、能力取证或证明/水位落盘；cv13 未启用 |
| **P4 B1.2** 显式本地快照锚点（2026-11-20） | `/tmp/opencode/p4-b12-anchor-20261120T052715Z/`：构建和 CTest 命令、原始日志、源码/二进制 SHA；服务器未重建 | CTest **4/4**：Raft 核心 **606**、快照 **149**、成员 **207**、命令版本 **247** 项通过；已过独立审查 | 显式本地接口从已提交前缀推导配置并与内联快照边界同批保存；验证了边界配置、压缩后重开、继承及普通保存和接收安装清除锚点 | **无显式写入接口的生产调用点**。旧快照、远端快照和 format 3 描述符不是可信历史锚点；不证明跨节点配置来源或生产快照路径 |
| **P4 B1.3** 单次激活临时库持久化（2026-11-20） | `/tmp/opencode/p4-b13-20261120T061435Z/`（Raft 核心、血缘核心通过）与 `/tmp/opencode/p4-b13-20261120T062152Z/`（修正测试前置配置后仅重跑命令版本；其余二进制不变） | Raft 核心 **606/606**、血缘核心 **393/393**、命令版本 **301/301**，无跳过；已过独立审查 | 临时 MetaState 库中证明与 13 水位同批同步写入；整批失败不留半写；重开后同请求重放不写新批次，不同请求不覆盖回执 | **模拟落盘顺序，不是真实崩溃测试**。不证明跨库 apply 原子性、成员能力鉴权、重新激活或生产准入。服务器未重建，生产 cv13 未启用 |
| **P4 B2.1** 独立探测契约与离线判定（2026-11-20） | `/tmp/opencode/p4-b21-probe-20261120T073808Z/`：生成代码、源码及二进制 SHA、构建和 CTest 原始日志 | CTest **2/2**：血缘核心 **414/414**、命令版本 **301/301**，无跳过；已过独立审查 | 新增独立 protobuf/gRPC 服务描述，未改 `Membership`；离线判定要求每个 voter 和 learner 恰好一次肯定应答，且挑战、角色和令牌完整匹配 | **无服务注册或客户端调用**，服务器未重建。离线测试的对端身份标记由夹具提供；不证明 mTLS、挑战时效、实例新鲜度或生产准入。cv13 未启用 |
| **P4 B2.2** 测试专用回环 mTLS 探测（2026-11-20） | `/tmp/opencode/p4-b22-probe-20261120T081046Z/`（Raft 核心通过）及 `/tmp/opencode/p4-b22-probe-20261120T082101Z/`（仅修正错误 SAN 用例的逻辑服务 ID，复验血缘；传输、证书夹具和核心二进制不变） | Raft 核心 **606/606**、血缘核心 **440/440**（含 gRPC 回环夹具），无跳过；已过独立审查 | 临时回环监听和内存 CA 上，双方核对同次调用的叶证书 DNS SAN。已验证全员肯定、证书链/节点身份分别拒绝、错回显、已过期请求和同证书同节点的新监听实例使用新标识 | **仅启用节点 RPC 的测试二进制**。不证明在途超时、真实进程重启、生产证书策略或 Raft 锁内令牌复核。生产未注册探测服务，服务器未重建，cv13 未启用 |
| **P4 B2.3** Raft 锁内令牌只读复核（2026-11-20） | `/tmp/opencode/p4-b23-token-20261120T094552Z/`：构建、串行 CTest 原始日志与源码/二进制 SHA；服务器未重建 | CTest **4/4**：Raft 成员 **247/247**、核心 **606/606**、快照 **149/149**、命令版本 **301/301**，无跳过；已过独立审查 | 临时节点在同一把 Raft 锁下核对角色、任期、代际、配置和截止时间。夹具覆盖合法 voter 心跳退位、在途和已提交配置变化、测试钩子触发代际变化；稳态复核前后提交与施加水位不变，停机后只读核对日志尾符合预期 | **仅测试调用，无生产调用者**。返回时即释放锁，不是追加 CAS；不验证探测身份，不证明配置更改后回滚到相同状态仍可检测，也未验证重启后的令牌判定。生产 cv13 未启用 |
| **P4 B2.4** 认证探测与锁内追加夹具（2026-11-20） | `/tmp/opencode/p4-b24-append-20261120T112314Z-lnhx20/`：构建、串行 CTest 原始日志与源码/二进制 SHA；服务器未重建 | CTest **4/4**：Raft 成员 **294/294**、核心 **606/606**、血缘 **440/440**、命令版本 **301/301**，无跳过；已过独立审查 | 测试全员通过回环 mTLS 探测后签发一次性本地凭据；在同一把 Raft 锁内复核并追加原始 `put_node` cv1 字节。陈旧凭据在混合批次中被拒且不占索引；注入落盘失败不派发；重开核对普通条目顺序与字节 | **探测不对命令签名**。Raft 复制使用受控传输，apply 仅记录字节；截止只约束追加前复核。不证明配置回滚后令牌仍可区分、进程重启围栏、生产证书或 cv13 准入。非 gRPC 构建不运行回环夹具 |
| **P4 B2.5** 双库硬退出与重放（2026-11-20） | `/tmp/opencode/p4-b25-crash-20261120T115819Z/`：命令版本构建和 CTest 原始日志、重放 `3→4`、源码/二进制 SHA；Raft 核心沿用 B2.4 的相同二进制 | 命令版本 **320/320**，Linux 无跳过；已过独立审查 | 测试适配器同批同步写入证明和水位 13 后，在 Raft 施加索引落盘前让子进程 `_Exit`；重开确认已提交条目与旧施加索引，启动重放恰一次且证明与水位零重写，第二次启动不再回调 | **真实进程退出，不是断电测试**。仅 Linux 夹具，不证明 `DistributedEngine` 的生产 apply、已有水位 13 的启动、快照或部署兼容。服务器未重建，生产 cv13 未启用 |
| **P4 B3.1** 成对记录离线分类与启动对照（2026-11-20） | `/tmp/opencode/p4-b31-pair-20261120T121821Z/`：构建和 CTest 原始日志、启动拒绝事件与源码/二进制 SHA | 命令版本 **364/364**，无跳过；已过独立审查 | 离线按原始读取状态与有界字节区分缺键、读失败、损坏、保留水位和结构有效的配对；当前 cv11 引擎明确拒绝水位 12、未配对 13 和真实写入且结构有效的配对 13 | `kActivationPairShapeValid` **不表示历史来源可信或允许启动**。读错误为合成状态；未改变现有水位解码失败回落、生产启动或 apply。没有验证旧二进制混跑；服务器未重建 |
| **P4 B3.2** 快照字节携带与描述符锚点清除（2026-11-20） | `/tmp/opencode/p4-b32-snapshot-20261120T123331Z/`：构建、串行 CTest 原始日志及源码/二进制 SHA | Raft 核心 **646/646**、命令版本 **407/407**，无跳过；已过独立审查 | format 2/3 临时库恢复保留证明和水位的原始字节，并刷新水位镜像；无证明快照替换时清除旧证明，水位由源决定。同一索引和任期的描述符发布或安装会实际删除本地锚点键，已提交后缀仍在 | **携带字节不证明历史来源**。未验证网络安装顺序、跨库恢复原子性、断电、真实旧二进制或生产 cv13。仅测试代码变更，服务器未重建 |
| **P4 B3.3** 保留条目与证明的离线核对（2026-11-20） | `/tmp/opencode/p4-b33-binding-20261120T124957Z/`：构建、串行 CTest 原始日志、启动拒绝事件和源码/二进制 SHA | 命令版本 **429/429**，其中新增 **22** 项，无跳过；已过独立审查 | 封闭临时库中的证明与目标条目的索引、任期、规范载荷及前置配置逐项匹配；之后的成员变更不影响历史匹配。目标压缩、读取状态失败、角色不符或仅有配置索引 0 时不确认匹配 | **匹配不证明首次激活、授权或当前资格**。读取错误为合成状态，角色错误由夹具注入；不证明运行中跨库同一视图或远端来源。服务器未重建，现有启动仍拒绝水位 12 和 13 |
| **P4 B3.4** 单库只读取证接口（2026-11-21） | `/tmp/opencode/p4-b34-evidence-20261121T010810Z/`：构建、串行 CTest 原始日志和源码/二进制 SHA | Raft 核心 **684/684**、命令版本 **447/447**，无跳过；已过独立审查 | Raft 在同一把锁内读取目标条目与历史前置配置，返回独立持有的原始字节；旧上下文接口仍不复制载荷。MetaState 在同一把锁内读取证明与水位，区分缺键、空值、超限和读取错误，不用缓存水位作回退 | **各库内部一致，不是跨库原子读取**。MetaState 调用方仍需排除并发开关库；未注入物理 I/O 错误。无生产启动、apply 或远端快照接线，服务器未重建，cv13 未启用 |
| **P4 B3.5** 独占临时库跨库观测（2026-11-21） | `/tmp/opencode/p4-b35-sealed-20261121T014242Z/`：构建、串行 CTest 原始日志和源码/二进制 SHA；Raft 核心二进制不变，未重跑 | 命令版本 **478/478**，新增 **31** 项，无跳过；已过独立审查 | 两库写句柄关闭后，核对证明与保留条目，并区分施加检查点落后、等于或超过目标。特意构造的恢复状态中，待安装标记阻断取证；标记清除后，同一份证据可匹配，检查点仍落后 | **检查点到达不证明证明由 apply 写入，也不表示可以启动**。不证明在线隔离、合法远端快照来源或缺失 Raft 库的处理；缺键用例在读取 Raft 前返回。仅测试代码变更，服务器未重建，cv13 未启用 |
| **P4 B3.6** 临时运行节点跨库取证夹具（2026-11-21） | `/tmp/opencode/p4-b36-running-20261121T023242Z/`：构建、串行 CTest 原始日志和源码/二进制 SHA；Raft 核心二进制不变，未重跑 | 命令版本 **497/497**，新增 **19** 项，无跳过；已过独立审查 | 夹具按生命周期、apply、Raft 顺序尝试加锁。检查点落盘前、落盘后尚未发布，以及安装恢复回调暂停时均返回忙；发布成功后能匹配预置证据。故意中止安装后取证不可用，停机只读重开确认标记仍在 | **只验测试节点，证明是预置的，不证明生产 apply 来源**。两个 apply 窗口都由 apply 锁拒绝，未单独验证发布标志。管理员与直接维护写入不在夹具内，未验证通用在线隔离、并发停机或墙钟上限。服务器未重建，生产 cv13 未启用 |
| **P4 发布前置：离线证据校验**（2026-11-21） | `/tmp/opencode/p4-lineage-release-validator-hu5bg2/`：`test_upgrade_matrix.py` 原始输出与源码 SHA | pytest **81/81**，无跳过；已过独立审查 | 未注册的候选校验器对合成数据核对外部指定 SHA、逐节点公开 cv11 与持久水位、旧版停止 apply 和启动拒绝的不同事件、换主后不同于基线的已确认写入 | **未运行真实采集器或旧二进制**；不验证记录来源、提交边界或就绪探测是否实际执行。缺失 HTTP 状态不等于探测到未监听；未来采集器须明确区分，不能把单独的 503 当成版本拒绝 |
| **P4 完成阶段 1：已提交条目 apply 与重放**（2026-11-21） | `/tmp/opencode/p4-committed-apply-20261121T032614Z/`：构建、串行 CTest 原始日志和源码/二进制 SHA | CTest **3/3**：Raft 核心 **684/684**、命令版本 **585/585**、血缘 **440/440**，无跳过；已过独立审查 | 隔离组合令真实 Raft apply 调用引擎的专用校验并同批写入证明和水位 13；缺失或不符的历史证据不推进检查点；注入批次失败可重试。Linux 子进程在成对落盘后、检查点前硬退出，重放推进检查点且不重写两键 | **普通启动不接这条路径**。私有回调仅由夹具在启动 Raft 前装配，未验证生产装配、自动重试或下游成功回执语义；真实进程退出不是断电测试。服务器未重建，生产 cv13 未启用 |
| **P4 完成阶段 2A：保留日志的隔离启动恢复**（2026-11-23） | `/tmp/opencode/p4-retained-startup-20261123T010946Z/`：构建、串行 CTest 原始日志、拒绝原因和源码/二进制 SHA | CTest **3/3**：命令版本 **669/669**、Raft 核心 **684/684**、快照 **149/149**，无跳过；已过独立审查 | 私有单节点模式通过真实引擎启动，从无快照且本地保留的已提交末条核对证明和精确水位 13；检查点已到达或仅落后一条可恢复，不重写成对键。快照、描述符、待安装标记或不匹配记录均在恢复前拒绝，常规启动仍拒绝水位 13 | **隔离恢复不表示对外就绪**。预检依赖临时目录的独占使用，不排斥外部写入者；Raft 会启动空闲 worker，调用方负责停止。引擎不启动 RPC/ticker，不验证快照连续性、远端来源或真实旧版兼容；服务器未重建，生产 cv13 未启用 |
| **P4 2B1a：首份本地 format 2 见证**（2026-11-23） | `/tmp/opencode/p4-inline-witness-20261123T015651Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **3/3**：命令版本 **727/727**、Raft 核心 **684/684**、快照 **149/149**，Linux 无跳过；已过独立审查 | 写入时按激活条目自身的保留索引核对历史前置配置，并核对快照边界任期；见证与正文、边界及压缩同批落盘。重开校验快照与成对键的摘要，普通保存、传入安装和 format 3 描述符会清除旧见证 | **重开验证不会重新推导已压缩的前置配置**，依赖写入时的本地证据及稳定捕获假设。未接启动或自动快照；未验证连续压缩、format 3 正向见证或远端来源。服务器未重建，生产 cv13 未启用 |
| **P4 2B1b：本地 format 2 见证续用**（2026-11-23） | `/tmp/opencode/p4-inline-carry-20261123T021936Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **3/3**：命令版本 **764/764**、Raft 核心 **684/684**、快照 **149/149**，Linux 无跳过；已过独立审查 | 同一把锁内完整校验旧快照见证及新图像的原始成对键，再同批发布新快照和见证。验证了连续压缩 **6→7→8** 及重开；外来配对、仍保留目标但前置历史缺失、以及旧见证被清除均在写入前拒绝 | **续用不重新证明已压缩的历史**，只延续已验证的本地绑定。未接启动、自动快照、format 3 或传入快照的信任规则。服务器未重建，生产 cv13 未启用 |
| **P4 2B1c：本地 format 3 见证与续用**（2026-11-23） | `/tmp/opencode/p4-file-witness-20261123T033833Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **3/3**：命令版本 **827/827**、Raft 核心 **684/684**、快照 **149/149**，Linux 无跳过；已过独立审查 | 有界流式校验完整快照文件；独立见证绑定原始描述符与成对键，并与描述符、快照边界和压缩同批写入。验证了首次写入、同格式续用、跨格式拒绝、篡改与外来文件拒绝、普通描述符清除见证 | **文件不可变由调用方保证**，不防外部路径替换或 ABA。文件扫描上限 32 MiB；不重新证明前置配置。未接启动、自动快照或远端安装；服务器未重建，生产 cv13 未启用 |
| **P4 2B1d / 2B2a：本地快照恢复与入站分类**（2026-11-23） | `/tmp/opencode/p4-snapshot-restart-triage-20261123T040954Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **3/3**：命令版本 **907/907**、Raft 核心 **684/684**、快照 **149/149**，Linux 无跳过；已过独立审查 | 独占单节点夹具在本地 format 2/3 见证核对后执行真实恢复，标记键被替换、证明与水位原始字节不变，随后复核且不开放服务。独立分类器区分旧版、激活记录和无效或无法读取的入站数据，完整核对文件摘要及头部/原始水位 | **恢复标记键对照不证明所有 CF 完整恢复**，后置拒绝不回滚。分类不是安装准入或来源校验；文件限额和提交等于边界为本切片限制，读故障和畸形同属不可用。无入站调用者、无服务器重建，生产 cv13 未启用 |
| **P4 2B2b：内联快照写前拦截**（2026-11-23） | `/tmp/opencode/p4-inline-install-fence-20261123T043749Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **4/4**：命令版本 **943/943**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，Linux 无跳过；已过独立审查 | 私有夹具仅允许本地和入站均为旧版状态的内联安装。激活记录、无效正文或本地已有证明时拒绝，不写快照边界或替换 MetaState。模拟恢复失败后，旧版重发也不会清除已有标记 | **仅测试模式**，被核验的 MetaState 与恢复目标由夹具保证相同；拒绝不表示任期不变。该模式在 apply 忙或拒绝不支持的文件入口时可能不处理更高任期；常规路径不变。未验证远端来源或生产启用，服务器未重建 |
| **P4 2B2c：format 3 文件安装写前拦截**（2026-11-23） | `/tmp/opencode/p4-file-install-fence-20261123T045358Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **4/4**：命令版本 **994/994**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，无跳过；已过独立审查 | 私有夹具用真实文件租约保护锁外扫描，随后在同一次安装中核对本地状态。合法旧版直装和暂存安装均实际恢复；激活文件、摘要不符、篡改或本地已有证明在改写快照状态前被拒。模拟恢复失败后标记保留 | **租约防注册表回收，不防外部写入或路径替换**。旧版分类不认证来源，拒绝不保证任期不变；私有模式的分块入口仍关闭。常规路径不变，服务器未重建，生产 cv13 未启用 |
| **P4 2B2d：分块快照完成时拦截**（2026-11-23） | `/tmp/opencode/p4-chunk-install-fence-20261123T051910Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **4/4**：命令版本 **1060/1060**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，无跳过；已过独立复审 | 私有夹具中，旧版 `.sp3` 多块传输只在最后一块通过文件检查后恢复；激活正文和本地已有证明均被拒。迟到的最后一块不写入安装状态且回收本次文件，新任期可重传；逻辑恢复失败保留标记及其文件 | **仅限同一接收器、无外部写入者**。独立暂存路径和租约不认证来源；format 3 标记本身只检查文件类型和大小，不验证摘要。未注入物理 I/O 故障，未验证激活节点的远端恢复或生产启用；常规行为不变，服务器未重建 |
| **P4 2C1：自动 format 2 快照保留本地见证**（2026-11-23） | `/tmp/opencode/p4-auto-inline-witness-20261123T060543Z/`；其余三组沿用 `/tmp/opencode/p4-auto-inline-witness-20261123T060023Z/` 的同哈希二进制证据 | 命令版本 **1104/1104**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，无跳过；已过独立审查 | 私有单节点两阶段导出可首次生成、同格式续用本地见证，再通过私有模式重启恢复。配对缺失、畸形或旧见证缺失时拒绝，不回退到普通压缩；常规启动仍拒绝该现场 | **手动驱动自动快照方法，不验证 ticker 调度**。后续边界由真实单节点 Raft 提案推进，但夹具使用 apply stub 并手动对齐 MetaState 边界。捕获与发布间的状态变化检查已审查，未做定向竞争测试。未验证跨存储并发写入、format 3 自动发布、远端恢复或生产启用；服务器未重建 |
| **P4 2C2a：format 3 见证分阶段准备与发布**（2026-11-23） | `/tmp/opencode/p4-prepared-file-witness-20261123T062417Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **4/4**：命令版本 **1138/1138**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，无跳过；已过独立审查 | 锁外扫描新旧文件，准备阶段不写状态；同一次打开期间以一次性结果复核边界、历史绑定或旧见证后同步发布。验证了首次生成、同格式续用、指定旧路径不符、重复准备过期和旧见证被清除时拒绝 | **准备结果不持有文件租约**，发布不重读快照文件；调用方需保证文件自扫描到发布保持不变。不声称防 ABA 或外部路径替换。未接自动入口、未验证远端来源或生产启用；服务器未重建 |
| **P4 2C2b：自动 format 3 快照保留本地见证**（2026-11-23） | `/tmp/opencode/p4-auto-file-witness-20261123T070405Z/`：构建、串行 CTest 原始日志与 SHA 清单 | CTest **4/4**：命令版本 **1179/1179**、Raft 核心 **684/684**、快照 **149/149**、分块快照 **156/156**，无跳过；已过独立审查 | 私有单节点通过真实文件导出生成并续用见证。扫描后推进日志使过期候选被拒并回收，保留旧文件；后续发布可用于私有重启。旧见证缺失时即使导出成功也不会回退到普通压缩 | **手动驱动，不验证 ticker 调度**；夹具绑定同一 MetaState 与文件注册表，路径引用计数不证明注册表身份。未验证外部写入、物理 I/O 故障、远端恢复或生产启用；服务器未重建 |
| **P4 2D-a：固定三投票者的本地保留日志判定**（2026-11-23） | `/tmp/opencode/p4-sealed-cohort-evidence-20261123T080806Z/`：构建、串行 CTest 与 SHA 清单 | 命令版本 **1223/1223**，无跳过；已过独立审查。其余三组测试二进制和服务器哈希未变 | 三个独立、已封存的测试根仅凭本地已提交条目、历史前置配置、原始证明和检查点通过。非成员、缺失或未提交条目、后缀、检查点落后、无效证明及快照证据按各自判据拒绝 | **独立预置，不是 Raft 复制**；无节点启动、重放、法定人数或对端授权。“无证明或仅旧版水位”不区分从未激活与证明被移除。64 条上限仅用于夹具，生产启动与 cv13 开关不变 |
| **P4 2D-b1：三投票者配置下的独立本地重放**（2026-11-23） | `/tmp/opencode/p4-retained-cohort-replay-20261123T083752Z/`：构建、串行 CTest 与 SHA 清单 | 命令版本 **1294/1294**，无跳过；已过独立审查。其余三组测试二进制和服务器哈希未变 | 在三个独立测试根分别调用真实 `RaftNode::start()` 和引擎 checked apply。已提交普通对象重放后可在再次启动时读回，未提交后缀未生效；回调次数、批次增量和原始字节共同验证已有激活对不重写 | **日志直接预置，节点不通信**；批次只计总数，不检查批次内部构成。未调用 `DistributedEngine::start()`，不是生产启动验证、崩溃注入、法定人数、复制或换主证据；生产 cv13 仍关闭 |
| **P4 2D-b2：预置激活状态下的进程内换主写入**（2026-11-23） | `/tmp/opencode/p4-retained-cohort-failover-20261123T091345Z/`：构建、串行 CTest 与 SHA 清单 | 命令版本 **1360/1360**，无跳过；已过独立审查。其余三组测试二进制和服务器哈希未变 | 三个固定投票节点经真实 Raft 处理器投票并追加日志。基线 cv1 对象在三根均落盘；旧主双向隔离后，剩余两票选出更高任期的新主并持久化新对象，隔离旧主无新条目或对象。停机只读核对了任期、边界、对象和未变的激活对 | **激活日志与证明独立预置**。旧主隔离后不再推进定时器，未尝试少数派写入或重新入组。无快照传输、外部网络、HTTP/数据块传输、激活提案、发布兼容性或生产启用证据 |
| **P4 2D-b3：同盘重建后的保留日志追赶**（2026-11-23） | `/tmp/opencode/p4-retained-cohort-catchup-20261123T092736Z/`：构建、串行 CTest 与 SHA 清单 | 命令版本 **1369/1369**，无跳过；已过独立审查。其余三组测试二进制和服务器哈希未变 | 旧主在隔离中停机并以同一 ID、同一目录重建，重连接前仍为本地基线，未写额外 Meta 批次。重连后从现任主经真实追加追上，三个根停机只读复核的新条目、对象和持久化边界一致，激活对未变，无快照尝试 | **清洁的进程内重建，不是进程崩溃、断电或磁盘替换**。手动驱动、固定成员、无真实网络；未验证同时重连与停机、对端授权、激活复制或生产启动，服务器未重建 |
| **P4 3A1：私有夹具内鉴权后首次追加与应用**（2026-11-23） | `/tmp/opencode/p4-auth-activation-20261123T100735Z/`：构建、串行 CTest、源码和二进制 SHA 清单 | **6/6 CTest**，无跳过：命令版本 **1480**、Raft 核心 **684**、快照 **149**、分块 **156**、成员 **294**、血缘 **440** 项检查全部通过；已过独立审查 | 单一领导者调用身份分别通过三个回环 mTLS 监听器的身份和质询检查；私有凭证绑定本地命令字节，持锁复核后只追加一次。真实进程内 Raft 在三个独立根提交并应用同一条激活，停机只读核对条目与原始证明。缺失、错配、提交前已过期及首次激活后的新凭证均未追加 | **监听器不证明成员磁盘状态，响应不签名命令**。前驱和隔离由夹具保证；未强制触发读盘期间的截止超时，第二次拒绝不单独证明闩锁或跨重启幂等。无退役、跨实例防重放、追加后 UNKNOWN、真实旧版混跑或生产授权证据。服务器未重建，生产 cv13 关闭 |
| **P4 3A2：实际激活后的同盘重启、换主与追赶**（2026-11-23） | `/tmp/opencode/p4-auth-activation-recovery-20261123T105224Z/`：构建、串行 CTest 与 SHA 清单 | 命令版本 **1551/1551**，无跳过；已过独立审查。其余五组沿用 3A1 的同哈希二进制证据 | 原三根由 3A1 实际提交和应用激活，未重新播种。关闭私有提案入口和探测监听器后，同盘重建保留 checked apply，未重写激活对。剩余两票换主、提交新的 cv1 对象记录；旧主重连后仅靠保留日志追上。三根停机后条目、对象和边界一致，激活证明未变 | **进程内清洁重建、固定成员、手动驱动**。未运行普通引擎启动、远端快照、真实网络或 HTTP／数据块演练；未验证旧版二进制、进程崩溃或发布安全。服务器未重建，生产 cv13 关闭 |
| **P4 全新版：本地三进程部署演练**（2026-11-23） | `/tmp/opencode/p4-current-only-build-20261123T115612Z/`；`/tmp/opencode/p4-current-only-drill-20261123T121035Z/`；`/tmp/opencode/p4-current-only-membership-20261123T121540Z/` | 新版 `build-grpc/storage-server` 构建通过，SHA-256 `e13b273c8cba977f042afd1a12c5cd3398e20a9d6f9e354a3511e12e7e12d1ed`。业务步骤通过，原驱动因错误 HTTP 版本探测退出 1；独立的 Membership RPC 补验退出 0，三节点均上报 **CV 11** | 三个本机进程的实际可执行文件哈希一致。`node-1` 停机后 `node-2` 当选并确认一笔新的非空 Blob 写入。旧主同盘重启、全量停复后两笔数据均可读，独立停机核对三节点六份本地块摘要一致。验完均停止 | **仅一次性本机回环目录**。RPC 补验使用原临时数据的独立副本，无新业务写入；在线水位均为 8，不等于直接持久化日志取证。未验证具体修复机制、旧版混跑、生产部署或激活后正常服务；生产 cv13 关闭 |

### P2 cv24 维护族（2026-11-28，当前代码聚焦证据）

本节只记录已落点并被本轮**现有套件**覆盖的范围；不改变上文“验收未闭环”的总体结论。

| 能力 | 落点 | 证据 | 能证明 | 不能证明 / 保留 |
| --- | --- | --- | --- | --- |
| cv24 维护族与清理 v2 | `command.h`（`kLineageMaintenanceCommandVersion=24`、`lineage_maintenance_v1`、`lineage_query_purge_v2`）、`command.cpp`、`engine_apply.cpp` | 同下三套件 | 版本精确 24 的 apply 门控；旧 cv11 op 登记与字节语义未抬高 | 真实混跑矩阵由验收方执行；共享工作树全局上限为 CV48，cv24 仍固定 24 |
| 报告配额恢复 | `engine_lineage.cpp` v2 purge：墓碑 + `reports` 递减 + 幂等回执同一 `applyBatch`（跨 `cfMeta`/`cfIdempotency`）；cv11 purge 保持只写墓碑 | `engine-lineage-unit` 1593/1593 | 同键同请求回执重放不二次递减；幂等键按项目+报告派生隔离；损坏配额 fail closed 且不写墓碑 | 只承诺**逻辑可见报告数**；Blob 物理删除/引用保护/GC 未做 |
| 首次配额校正 | `reconcile_report_quota`：1024 键/页、独立 `lineage/quota_reconcile/<project>` 标记、`IN_PROGRESS` 期间 publish/purge 围栏、命令携带实际 apply 索引做崩溃重放无操作、维护扫描续页 | `engine-lineage-unit` 1593/1593（含 1025 键两页 + 同索引重放 + 页间 cv11 purge 拒绝） | 单副本重放同一 Raft 条目不会多推进一页；分页间可见集合冻结；DONE 后迟到 cv11 purge 返回 `lineage_purge_upgrade_required`（409） | 不证明跨节点同时重放；不删除历史墓碑；未做全量性能验收 |
| 导入租约续期/终结 | `renew_import_lease`（120s，距到期 <=30s 才续，最多 3 次）、`complete_import_lease`（epoch/attempt/term/签发截止时间围栏）；旧 cv11 claim 仍 60s 一次性 | `engine-lineage-unit` 1593/1593 | `now==deadline` 与 claim 过期边界一致；不严格延长/低任期/次数耗尽/截止不符均确定性拒绝；同命令重放不重复累加计数 | 窄心跳为 15s 一轮、最坏约 330s 租约窗口；真实长阻塞 IO 与多 worker 竞争未验收 |
| 退役 staging 代回收 | `reclaim_generation`：仅 `lineage/building/<project>/<gen>`；要求 `generation.building` 为空、目标连续、命令携带 apply 索引；`lineage/generation_reclaim` 独立游标 + `lineage/rebuild_fence` 标记 | `engine-lineage-unit` 1593/1593（三次重建、页间在途查询、单键部分页同索引重放不重复删） | 旧 finish/process 在 cv24 标记后受 building 指针/状态围栏；连续回收含 active 代 staging 副本；canonical 键保留；重放无重复删除 | **canonical 实体/边不回收**：`engine_workflow.cpp:2589` 与 `lineage_store.cpp:689-746` 的 apply 侧读取不带代过滤，删除无安全证明；不做全图回收/在线切代验收 |
| 后台调度 | 导入物化迁到独立于 Raft tick 的 `lineageImportLoop`，心跳可停止，停机等待工作线程退出；60s `lineageMaintenanceSweep` 轮转回收与配额续页 | `engine-lineage-unit`、`engine-command_version-unit`、`engine-admin_queue-unit` 均通过 | 长导入不再阻塞 `m_raft->tick()`；分页续跑不依赖发起新图查询 | 未做真实长 IO/停机压力测试；不证明多节点调度公平性 |
| 提交侧版本映射 | `translateLineageCommit`：`cluster_version_too_old`/`predecessor_conf_in_flight`/`lineage_quota_reconciling` → 503，`lineage_quota_exceeded` → 429，`lineage_purge_upgrade_required` → 409，错误码保留 | `engine-lineage-unit` 1593/1593；真实 harness 由验收方复核 | 混跑窗口 cv24 purge 被版本门控拒绝时返回 503 而非 500，报告保持可见 | 仅映射本族错误码；未改探测/验收脚本期望 |

**本轮原始日志**（构建目录 `build-grpc`，未提交）：

- `/tmp/opencode/p2-cv24-build.log`：`BUILD_EXIT=0`（`engine-lineage-unit`、`engine-command_version-unit`、`engine-admin_queue-unit`）。
- `/tmp/opencode/p2-cv24-run/lineage.log`：`LINEAGE_EXIT=0`，`血缘核心：1593 项检查，失败 0 项`。
- `/tmp/opencode/p2-cv24-run/command_version.log`：`CMD_EXIT=0`，`引擎全部通过: 1622 项检查，失败 0 项`。
- `/tmp/opencode/p2-cv24-run/admin_queue.log`：`ADMIN_EXIT=0`，`引擎全部通过: 253 项检查，失败 0 项`。
- 运行需 `LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib`（gRPC 运行库）；日志中的 TLS 握手告警来自测试专用回环夹具，不计失败。

**升级证据**：`cv23→cv24/cv25` 本机三节点回环通过，参见[发布验收](release-acceptance.md#p2-血缘维护与线上原始包去重升级)。矩阵验证报告清理和原始包预留的版本门，不外推为导入或索引切代的混跑验证。

**明确保留**：主实体和主边旧键清理、在线切代与追平、Blob 生命周期、多执行者导入竞争及真机容量尚未验收。

### CV45–CV48 集成状态（2026-12-07，未改变上文历史结论）

下表记录当前工作树已应用的 CV45–CV48 及本地阶段证据。统一冻结候选的原生与集群门禁仍待完成。

| 版本/能力 | 当前落点与契约 | 状态与边界 |
| --- | --- | --- |
| **CV45 原子 outbox** | `lineage_atomic_outbox_activate_v1` 精确 cv45；`POST /v1/admin/features/lineage` 的 `atomic_outbox=true`；marker 单调、与幂等回执/命令版本水位同批；旧 cv11 producer 在 marker 后返回 `lineage_atomic_outbox_required` | 本地阶段制品通过同版三节点激活；本机三节点重跑中同版 stage gate 通过。等待集群达到 CV39 后，真实 CV44 voter 和 learner 的拒绝用例通过，二者均返回 `503 cluster_version_too_old`；同一 Leader 任期的追加计数与已应用版本水位均不变，升级后原 CAS 可激活。`enabled=false` 保留 marker，停用期间事实不回填。 |
| **CV46 读投影重建** | `lineage_projection_v1` 精确 cv46（begin/page/finish/retire）；公开重建返回 202 + 严格 `kind=REBUILD` 的 12 字段 `maintenance_task`；内部 `PROJECTION_REBUILD`/retire 记录独立命名空间；严格 selector 永久围栏旧 cv11/cv24 重建；canonical 实体/边与 active/building 投影同批镜像；查询在同一快照读 selector+登记水位+投影行 | 本机三节点完成两轮 stage 重建；三节点水位由 CV39 达到 CV46。精确闭区间 `valid_to_seq=6` 与稳定导出的用例通过；新 Leader 后以绑定 Bearer 重跑通过，旧 Leader 回归后历史报告与导出仍可读（`cv46-retest/three-node-bound-auth.log`）。最终 frozen gate 与换主复跑仍 pending。 |
| **CV47 报告 Blob Phase A** | 固定 cv47 gate + `POST /v1/admin/lineage/report-blob-gate/enable`；门控缺失保持 cv11/24 旧路径，启用后 trace/impact 走 stage/chunk-commit/publish、purge 只做逻辑清理；要求当前 Leader 与全部已提交 voter/learner cv47 | 已应用。Phase A publish 用实际物理 durable quorum（`min(kMinDurableReplicas=2, target_count)`）；只有 `kDurableFresh` 携带 fresh 位，`kDurableExisting` 计入 quorum 但不授权 fresh/gc。native 三节点 stage/publish/purge、容量 507/quorum 与换主未执行。 |
| **CV47 报告 Blob Phase B** | 独立 `POST /v1/admin/lineage/report-blob-retire-gate/enable`；额外前置 Phase A gate + `chunk_gc_v2`；维护扫描提交 `lineage_report_blob_retire_scan`，无公开 retire 端点 | 已应用。退役要求**每个冻结目标**都有物理锁内 affirmative fresh-creation 证明；缺任一证明保留对象/hold，**不按 quorum 降级删除**。同批交换 `chunkgc`/`max_gc`/`pending` 并删 object/holds/refs，owner `RETIRING`→`RETIRED` 需逐目标确认且 pending 清空。Legacy adoption 只写 `adopted=true`/`gc_eligible=false`/`HELD`，不改记录/配额、永不授权 GC。真实逐副本 retirement、崩溃/换主未执行。 |
| **CV48 QC Worker readiness** | 固定 cv48 的 `set_qc_worker_readiness_v1`/`qc_worker_heartbeat_v1`；管理员 GET/PUT `/v1/admin/projects/{id}/qc-worker-readiness`；`POST /v1/quality/worker-heartbeat` 唯一 program Bearer、无 touch、请求体仅 capabilities 且总计 ≤16 KiB、成功 204、30s 频率、90s TTL、最多 16 账户 | 已接入当前工作树；三节点换主、请求限流、Follower 读与统一原生门禁待验证。`worker_readiness` 的未知结果与已知 0 含义不同。 |

### 必须保留的未证范围（不得因上述局部 PASS 关闭）

- **generation**：在线切代、追平、原子切换、旧代回收均未验收（U0 仅覆盖重建阶段机单测）。设计要求中的“基础写 ∪ 目标 delta ∪ 游标 CAS ∪ fence 同批原子”“单键 `{active,prev,rebuild}` 切代”“旧代回收先证无读取句柄”同样未实现/未验收。
- **Blob**：报告发布编码有实现；**部分 Blob ≠ 引用保护闭合**——报告 Blob 归属、迁移、GC、pin 未验收；`purge` 后的 Blob 释放与配额一致性也未验收。
- **配额**：上限逻辑有实现，真实配额竞争/并发扣减未验收。
- **租约**：`cv11` 领取仍为 60 秒；`cv24` 续期和旧持有者围栏已有聚焦测试。真实长阻塞 IO 和多执行者竞争未验收。
- **项目绑定**：跨项目/绑定错误路径未在新证据中验收；管理员全局 ID 重建后的项目绑定亦未验收。
- **真实多进程换主新写**：全新版、未激活的本机回环演练已通过；激活后或真机部署的换主新写未验收。历史“水位不变”不构成通过。
- **旧制品/旧二进制兼容**：未执行，按用户选择移出本次新版验收；新版演练不能替代旧版证据。新旧滚动升级未演练；首个 cv13 落盘前旧二进制仍可重启的窗口未验证。
- **P5 发布边界**：空盘替换需新 `node_id` + learner 重新准入、原盘重启保留 ID、发布侧移除旧实例与证书，均未验收；P5 仅在本机回环验证设种与替换入口。
- **P4 残余**：`held commit`、日志 truncate/rollback、apply-only 绑定未验收；现有 P4 证据均为测试夹具或私有入口，生产 cv13 未启用。
- **激活后的远端 format 3 恢复**：未验收；2C2b 的本地见证和 2B2d 的私有入站拒绝不证明远端来源或可恢复性。S1 未设置 `SNAPSHOT_SEND_FORMAT`。
- **旧布局快照**：旧布局快照的读取、恢复与升级未验收；现有快照证据仅覆盖 format 2/3 的测试夹具路径。
- **审计与 GC**：审计为只读，`legacy_unprotected` 从不授权删除，当前无活跃 GC；这些边界未纳入新证据复核，不得据 GC/purge 代码反推可安全删除。
- **容量 / 真机**：未验收（S1 为临时目录三节点，非真机容量场景）。

本次按用户选择只验全新版，不部署旧版。激活前新旧 cv11 混跑、旧版对已提交 cv13 的 apply 停止、旧版对持久水位 13 的启动拒绝分别为 `NOT_RUN`，不阻塞本次本地验收。公开版本、水位和提交条目分别取证；HTTP 读回可能被转发，不能计为本机副本。生产部署和 cv13 启用仍是独立审批事项，后者还需裁决正常启动恢复、远端快照来源、退役实例隔离及重试／收据策略。公开命令版本保持 11，cv12 禁用。

## 目标未达成项（如实）

1. **outbox**：六类均有登记点，当前源码显示六类均为同一 apply 写批内落盘（逐条见
   §首版实现与限制 1；2026-12-07 静态源码复核）。旧稿"3 类同批、3 类补偿式"为历史/陈旧口径。
   本轮未做全量回归与集群验证，故 outbox 相关的测试/集群验收仍记为未闭环，不是"未接入"。
   **开放 P2（混跑门控/激活与旧 Leader 阻止）**：同批写仅对“当前生产者已提供载荷”成立，
   **不代表混跑完整性/安全**。`publish_version_v3` 仍为 CV6、`quality_workflow` 普通写仍为
   CV10、`lineage_admin` 仍为 CV11；旧二进制可不带 lineage 载荷发低 CV 命令，新 apply 会提交
   业务状态而不写 outbox。待办：按特性补齐版本门控与激活条件，并取得**启用后旧 Leader 无法继续
   提案低 CV 命令**的证据（当前无此类证据）。
2. **generation**：building 代双写及 `cv24` 暂存副本回收已有实现。主实体和主边索引仍保留；
   追平、原子在线切代及切代期读写一致性尚未验收。
3. **导入**：创建只入队并返回 202。`cv24` 已覆盖续期和迟到终结的聚焦回归；多执行者竞争、
   真实长阻塞 IO 和后台领取节奏尚未验收。
4. **外部验收**：集群层换主由 `cluster_membership_smoke.py --only a8` 验证（集群成员层）；
   血缘三节点换主弱 smoke（`cluster_lineage_failover_smoke.py`）水位不变，**不构成真实换主新写验收**；
   S1 只验快照安装与既有事实可用。旧二进制兼容与真机数据交接仍缺环境。
5. **配额与 Blob**：`cv24` 清理同批归还逻辑报告配额，旧计数可分页校正。报告 Blob 的引用保护、
   迁移和物理回收未闭环；`CAP-LINEAGE` 按 `CURRENT` 记录，部署证据仍按联合验收规范取证。

## 三节点换主脚本说明

- 项目记录与令牌需**每节点本地引导**；用户与授权只入队一次（`node-1`），否则其余节点会
  以 `username_exists` 阻塞管理队列、readiness 持续 503。
- 脚本末尾用 `client.select_project()` 选择项目，否则上传/建包返回 403 `project_required`。
