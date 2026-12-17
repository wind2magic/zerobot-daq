# 分布式存储引擎软件详细设计

- 上位文档：[分布式存储引擎架构设计](store-architecture.md)
- 分支：`dev/store`
- 文档版本：v2.62（2026-10-23，单集标注质检与固定训练交付）

> **当前证据边界**：已完成构建、串行 C++ 单测与本机多进程专项，具体结果和限制见
> 2026-10-22 验证记录。历史变更记录中的“未验证”保留当时状态；
> 尚未完成跨机、混合版本升级与目标部署验收，不能用本机结果替代。

本轮六项复评修复、cv=6 升级边界与验证结果见
全量复评修复记录。

> **口径修订（2026-10-15，2026-10-16 补充）**：统一当前管理队列、在线管理接口与 v2/v3 快照状态；历史整改保留原日期。当前实现、未来设计与已知缺口分别说明。补充部分补齐 v2.15–v2.23 的实施登记，并把原先记为已知缺陷的"投票成员永久缺席阻塞队列"（`4589611`）与"空目录重建未演练"（`5f4aae7`）改记为已解决。本次修订只改文档，未重新运行测试。

**阅读约定**：凡标注“**目标**”“**未实现**”的内容是设计意图而非当前行为；未实现项统一登记在
§11（已知缺口）。标注“推导值”的数字由代码路径推导，未经压测。章节编号 §1–§12 连续
（§10 为容量水位与 507 语义）；其他文档与源码注释对 §5、§7、§9、§11、§12 的引用保持有效。

## 1. 术语与不变量

`Object` 是对外对象或包版本；`Chunk` 是固定 256 MiB 的数据单元；`PG` 是 Placement Group
（固定 4096 个）。PG 目标由持久化节点集合按 Rendezvous 派生，块的权威副本列表保存在
ChunkRecord；手动迁移逐块推进 placement_epoch（§6.3）。`committed` 表示 Raft 已提交且副本满足持久化条件。

对象引用的每个块必须存在于 committed 副本集合；块摘要与长度不可变；同一幂等键只能产生一个逻辑结果；删除先写墓碑，再由 GC 回收数据。

## 2. RocksDB 状态模型

使用 Column Family：`meta`、`placement`、`chunks`、`tasks`、`idempotency`、`chunkrefs`
（另有 RocksDB 默认 CF，不存业务数据）。固定 CF ID（供 format:3 快照，§5.6）：
1=`meta`、2=`placement`、3=`chunks`、4=`tasks`、5=`idempotency`、6=`chunkrefs`；ID 不复用，
新增 CF 另分配。键采用前缀和长度编码（`encodeSegment` = `<长度>:<值>`；整数为大端定长），
以 `src/engine/keycodec.cpp` 为准。

| 前缀（概念形式） | 所在 CF | 内容 |
|---|---|---|
| `node/<node_id>` | meta | NodeRecord |
| `project/<project_id>` | meta | ProjectRecord（项目记录独立键，见 §11 的 §5.1；与包元数据分离） |
| `object/<object_id>`、`object/<object_id>/chunk/<index>` | meta | ObjectRecord、ChunkRef |
| `package/<package_id>/meta`、`package/<package_id>/version/<ver>` | meta | 包元数据、VersionRecord |
| `pkgidx/<project_id>/<package_id>`、`convidx/<project_id>/<task_id>` | meta | 二级索引（值为空串；键序即 ID 升序，供列表分页，见 §11 的 §5.2） |
| `state/max_command_version` | meta | 已应用的最高命令版本水位（随 apply 同批推进，见 §11 的 §5.8） |
| `feature/chunkref_index` | meta | 反向索引功能标记 `{"enabled": bool, "backfill_complete": bool}`（cv=2 门控，见 §11 的 §5.3） |
| `upload-session/<project_id>/<upload_id>` | meta | 上传会话 |
| `token/<digest>` | meta | TokenRecord（令牌按摘要存储） |
| `task/conv/<task_id>` | meta | 转换任务 |
| `user/id/<user_id>`、`user/name/<normalized>`、`user/project/<user_id>/<project_id>` | meta | 账号（同一用户 JSON 在 `id/` 与 `name/` 各存一份）、项目授权 |
| `web-session/<digest>` | meta | Web/程序会话 |
| `login-attempt/<dimension>/<subject>` | meta | 登录限流计数（维度为 `username` 或 `ip`，固定 60 秒窗口） |
| `annotation/workspace/<project>/<package>`、`annotation/labels/<project>`、`annotation/episode/<project>/<package>/<episode_index>` | meta | 事件标注工作台状态 |
| `chunk/<chunk_id>` | chunks | ChunkRecord |
| `chunkgen/<chunk_id>` | chunks | 逐块代际水位 `{"generation": N, "last_index": I, "max_gc": G}`（单调递增，不随块记录删除；`last_index` 为最后写入该水位的 Raft 日志索引，用于重放幂等；`max_gc` 为已被实际回收的最大代际，仅回收推进，见下文“块代际分配”） |
| `chunkgc/<chunk_id>` | chunks | 块回收墓碑（`{"chunk_id","generation","replica_nodes","deleted_at_ms"}`） |
| `chunkref/<chunk_id>/<owner_kind>/<seg(owner_id)>/<be32 index>` | **chunkrefs** | 反向索引（引用键集；`owner_kind` `o`=对象、`s`=会话分片；cv=2 门控维护，见 §11 的 §5.3） |
| `task/<task_id>` | tasks | 修复任务；可续传 ID 为 `repair/<chunk>/<generation>/<target_node>`，旧协议 ID 保留 |
| `idempotency/<tenant>/<key>` | idempotency | ResultRecord |
| `pg/<pg_id>` | placement | **目标，未实现**：当前不写入，PG 副本列表即时派生（§11） |
| `state/placement_v1` | placement | `epoch/state/nodes/target_nodes/cursor/processed/admin_op_id/last_apply_index`，手动迁移进度；自动 Placement 额外持久化 `auto/auto_attempt_id/auto_conf_index/auto_sample_digest/auto_budget_bytes_per_sec/auto_effective_bandwidth_bytes_per_sec/prior_state/prior_nodes` |
| `retire/<epoch>/<chunk_id>` | placement | `{epoch,chunk_id,generation,remaining}`，切换后旧副本的专用退休授权 |

ObjectRecord 保存租户、大小、块数、版本、状态、创建时间和提交索引。ChunkRecord 保存长度、SHA-256、PG、期望副本、实际副本、generation、placement_epoch 和状态；旧记录缺 placement_epoch 时按 0 解码。

**块代际分配**（`chunks` CF，键 `chunkgen/<chunk_id>`）：块记录的 `generation` **不由调用方
（Leader 预读）决定**，而是在状态机内分配——生效代际 =
`max(命令携带值, max(逐块水位, 现有记录代际, 本块回收墓碑代际) + 1)`，命令字段只允许抬高、
不允许回退。逐块（而非全局）水位是为了**重放兼容**：升级前写入的日志里新块声明的代际都是
1，逐块水位让重放得到与旧规则相同的值，不会让“从快照重放旧日志”的节点与“一直在线”的节点
分叉。记录、逐块水位与墓碑清除（写入保护）在同一 WriteBatch 落盘，崩溃不会让水位落后于
记录，也不会留下“记录已写、墓碑还在”的窗口；水位是普通键，随全量快照
（按 CF 导出全部键值，§3）一起迁移。**删除块记录不得删除水位**：水位回退会让回收后
同内容重传复用已用过的代际，迟到的旧代际副本删除就会删掉新写入的副本；回收墓碑代际也必须
参与下界计算，否则旧二进制写下的目录（没有水位键）在首次回收后的重传仍会复用同一代际。
水位耗尽（`uint64` 上限）时宁失败也不复用已用代际。

**预约作废判据以 `max_gc` 为界**（2026-10-13，§5.7）：水位值另带 `max_gc` 字段
（`{"generation": N, "last_index": I, "max_gc": G}`）——本块**已被实际回收**的最大代际，
缺省 0（旧键上转换）。它只在 `delete_chunk`/`delete_chunks` 的 apply 于删除真正发生时与
墓碑写入同一 WriteBatch 推进（`max(max_gc, 被删记录 generation)`），普通 alloc/`put_chunk`
**不**推进。三处预约复核（写文件前 `revalidateChunkGeneration`、提交时
`putChunkAllocatingGeneration`、副本侧 `onStoreReplicaChunk`）判据为
`reservation != 0 && reservation <= max_gc`，而**非** `chunkGenerationFloor > reservation`：
`floor` 含普通 alloc 推进的水位，用它判废会在并发同内容上传时把先到者尚在途的预约误判为
过期（触发整块重写重试）。真正危险的场景只有一个——预约的那一代已被 GC 回收，标记为那一代
的文件可能已被迟到的删除清掉；删除安全性仍由「文件标记 > 待回收代际则拒删」
（`ChunkStore::deleteChunk`）与墓碑参与 `floor` 承担，预约判据退位为"提交前最后一道裁决"。
`floor` 的定义不变，仍用于代际分配 `max(命令携带值, floor + 1)`。快照 v2 格式不变（字段级
上转换，旧快照无该字段按 0）。

**水位由快照携带、由重放重建**：水位是普通键，随全量快照复制；`restoreSnapshotJson` 是
**快照的纯函数**——先删旧键再写快照键，**不再把本地更大的水位并回来**（2026-10-11 修订，
见 §11）。快照之后（`snapshotIndex`, `commitIndex`] 的水位由启动重放确定性重建（重放起点
＝`snapshotIndex`，见 §11 的 Fix-1 边界）。合并本地状态会让两个节点恢复同一份快照、重放
同一条命令后得到不同代际，永久分叉。

**重放幂等（按 Raft 日志索引）**：状态机必须能安全重放“已施加、`lastApplied` 未持久化”的
日志条目（§12 的 `raft_apply_before_last_applied` 崩溃窗口）。因此分配与 `put_chunk` 都按
`last_index` 去重：水位里记录的 `last_index` 就是**最后写入它的那条日志的索引**，apply 时若
命令携带的索引（`apply` 的第一个参数）与 `last_index` 相等且不为 0，说明这条已经施加过，
直接返回水位里的存量 `generation` 并**不写任何键**（`put_chunk` 则把记录回填为存量代际后
成功返回），绝不再次 +1。只有真正首次施加（索引不同）才走
`max(命令携带值, 下界 + 1)` 的分配算术。`last_index` 缺失或为 0（旧二进制产物、直接调用）
一律视为“未知”，因此永远不会误判为当前索引（Raft 索引从 1 起）。快照恢复**不做本地合并**：
水位随快照复制，快照之后的分配由重放（起点＝`snapshotIndex`）确定性重建，因此同一份快照在
任意节点重放同一条命令得到同一代际（恢复确定性，2026-10-11 修订，见 §11）。

**提前分配代际（`alloc_chunk_generations` 命令）**：代际必须在**写块文件之前**确定，才能随
`ReplicateChunk` 交给副本并与实际文件绑定（§4 的代际标记）。因此写入路径先提交一条
`alloc_chunk_generations`（同一对象的多个块合并为一条命令，摊薄 Raft 往返），命令的 apply
为每个块取“该块下界 + 1”并推进水位，返回 `{"generations":{"<chunk_id>":N}}`；调用方拿到 N
后写文件、下发副本，最后按既有流程提交 `put_chunk`（其 apply 仍按水位 + 1 记录，因此记录
代际 ≥ 文件标记，删除按“标记 > 待回收代际则拒绝”判定时两者不必相等）。逐块分配（而非一次性
全表）也让“分配后未提交”的残留只是一个更大的水位，不会让代际回退或复用。

**一致性与快照范围**：上表中账号、授权、会话、登录限流计数、标注工作台等业务记录
**均经 Raft 命令修改**（`create_web_user`、`create_web_session`、`record_login_attempt`、
`put_annotation_*` 等，在 `DistributedEngine::applyCommand` 内确定性应用）并写入
meta 等六个 CF，因此**全部进入状态快照**（§3 的快照范围）。离线 `bootstrap-*`
改状态命令在约定单节点停机时写入本地 Raft 库的 `admin_queue/<seq>`，启动后经 Raft 应用，
不直接修改业务状态。队列本身不进复制快照，应用后的业务记录进入快照（运维步骤见
[distributed-operations](distributed-operations.md) §1/§2）。lerobot-annotation-design §4.4 与认证设计对“账号/会话/标注
状态由 Raft 复制并随快照恢复”的假设以本节为依据。

**回收现状**：`login-attempt/` 由维护循环 `sweepLoginAttempts` 定期删除（经 Raft 命令
`delete_login_attempt`）；`web-session/` 由 Leader 的 `sweepWebSessions` 回收已撤销或超过
过期宽限期的记录（经 `delete_web_session`，带 `last_seen_at_ms` CAS）；`idempotency/` 由
`sweepIdempotency` 按 `IDEMPOTENCY_TTL_SECONDS` 回收（经 `delete_idempotency`，带
`created_at_ms` CAS）。三者都随快照复制，回收失败或 CAS 不匹配会留待下一轮。

## 3. 状态机

状态分三类，不可混用：

**对象状态**（`ObjectState`）：设计为 `CREATING -> COMMITTED -> DELETING -> DELETED`、
上传超时 `ABORTED`。**当前实现**：`put_object` 在 apply 内直接写 `COMMITTED`；删除写
`DELETED` 墓碑；`CREATING`/`DELETING`/`ABORTED` 仅有枚举定义，状态机流程不驱动它们
（§11）。

**上传会话状态**（会话记录内的字符串）：`OPEN -> COMPLETE`；到期未完成为 **`EXPIRED`**
（不是 `ABORTED`；GET 返回 410）。

**版本状态**（VersionRecord）：`DRAFT -> PUBLISHED`；`deleteVersion` 写 `DELETED` 墓碑；
过保留期并回收引用对象后置 `PURGED`。

**块状态**（`ChunkState`）：设计为 `STAGING -> DURABLE -> COMMITTED -> REPAIRING`，校验
失败 `CORRUPT`。当前状态机仅写 `COMMITTED`；其余仅有枚举定义（§11）。**任务状态**：
`PENDING -> RUNNING -> SUCCEEDED/FAILED/CANCELLED`（枚举与 `task/` 记录已定义；修复巡检
当前不创建任务记录，见 §6.3）。

只有 Raft 状态机可以推进对象可见性、副本列表和删除墓碑。ChunkStore 本地文件状态不能单独使对象变为 committed；`put_object` 在 apply 内校验所有引用块已 COMMITTED 且长度/摘要自洽后才置 COMMITTED。

**持久化边界**：状态机写入（对象/块/会话/版本等）与 Raft 的 `lastApplied` 都使用同步写
（`sync=true`）并传播失败。状态机落盘失败会被转换为异常，Raft **停在当前条目之前**、
不推进 `lastApplied`（失败返回不代表已提交，下轮重放同一条）；`AppendEntries` 的日志
追加失败必须回 `success=false`，不得让 Leader 把它计入多数派。快照恢复失败必须失败
启动（fail-closed），过期快照（索引不高于已应用边界）直接 ACK 而不覆盖本地状态。
**Follower 提交边界**（2026-10-13，§5.5）：Follower 按 `commitIndex = min(leaderCommit,
prevLogIndex + 本次携带条目数)` 推进（只增不减），**不是** `min(leaderCommit, lastIndex())`——
后者会把本地未随本次消息验证的旧后缀（可能来自已被推翻的旧 Leader）一并判为已提交并施加，
造成状态机分叉。配合 AppendEntries 冲突快速回退（`conflict_term`）必须同批实施。

**幂等记录保留期**：业务 `idempotency/` 由维护循环按 `IDEMPOTENCY_TTL_SECONDS` 回收，
不承诺永久重放首次结果。管理去重 `adminop/` 不自动过期，以支持离线队列长期重试；
两者不能混用，具体幂等作用域以 [API 契约](api.md#管理接口) 为准。

**快照：当前实现**（`RaftNode::maybeSnapshot`，详细协议见 §5.6）：

- 触发：由维护循环调用，实际检查周期为 `EXPIRE_SWEEP_SECONDS`（默认 300 s）；同时满足
  “已应用条数 ≥ 上次快照覆盖索引 + `SNAPSHOT_THRESHOLD`”与“距上次快照 ≥
  `SNAPSHOT_MIN_INTERVAL_MS`”才生成。`SNAPSHOT_THRESHOLD` 默认 10000（范围 100–10000000），
  `SNAPSHOT_MIN_INTERVAL_MS` 默认 60000（范围 1000–3600000）。
- 内容：`meta`/`placement`/`chunks`/`tasks`/`idempotency`/`chunkrefs` 六个 CF 的全部键值及
  对应索引、任期，仍为全量快照，不是增量快照。v2 为 JSON 形状；v3 为文件式快照，
  两种生产导出路径均在 Raft 锁内取得一致 RocksDB 视图及边界；v2 JSON 构造、配置
  注入与 v3 文件导出在锁外进行，随后重检安装代次/快照边界再原子发布。旧格式兼容
  不得以全量 JSON 序列化阻塞心跳或 apply 发布为代价。未知 CF 拒绝恢复；
  仅旧 v2 缺失 `chunkrefs` 时按兼容规则清空该 CF 并标记索引未就绪。
- 落盘与恢复：v2 本体与边界按既有路径持久化；v3 文件先落盘，再持久化描述符与边界。
  Raft 库的标准 SST 将大值单独分块，避免小日志/元数据点读连带加载整份 v2 正文；
  未改变键值或文件格式。末索引缓存从磁盘重建且只在 sync 写入成功后更新，压缩区与
  末条之外的空日志不查库；启动配置恢复只扫描尚未压缩的日志。
  安装使用 pending 标记及可重入分批恢复；中断时必须完成恢复协议才能开放业务，不能将
  文件存在或中间分块 ACK 当成安装完成。具体持久化顺序及过期请求裁决以 §5.6 为准。
- 追赶与协商：默认 `SNAPSHOT_SEND_FORMAT=2`，使用 v2 与 `InstallSnapshot`。
  配为 3 仅允许发送 v3，还须全体远端成员报告满足 format:3、分块 RPC、CF schema 能力，
  否则走 v2 路径；v3 使用 `InstallSnapshotChunked`。接收端无切换开关，兼容两种形状。
- 限制：文件式与分块能力已经实现，不等于性能经过验证；兼容性、升级回滚、pending 恢复及
  最新整改限制见 §5.6、§11 与[运维说明](distributed-operations.md)。
- 新 Leader 当选时在本任期追加一条 no-op 条目（`becomeLeader`），使此前任期的条目得以提交。

## 4. ChunkStore 本地设计

```text
<data_dir>/chunks/<sha256[0:2]>/<sha256[2:4]>/<chunk_id>.chunk
<data_dir>/chunks/<sha256[0:2]>/<sha256[2:4]>/<chunk_id>.chunk.gen   # 代际标记（见下）
<data_dir>/staging/<request_id>/<chunk_id>.tmp
<data_dir>/trash/<generation>/<chunk_id>.chunk
<data_dir>/trash/corrupt/<chunk_id>.chunk         # 摘要校验失败而被隔离的副本
```

`request_id` 对上传即为 `upload_id`，同一上传的多个分片共享该 staging 目录：写入
只清理自己的临时文件（TempFile RAII），维护循环也只清理**陈旧**（mtime 早于
RECEIVE_TIMEOUT_SECONDS）的目录——无差别 `remove_all` 会删掉在途分片的临时文件，
使其原子 rename 以 ENOENT 失败。

写入顺序为临时文件、SHA-256、`fsync`（代码为 `::fsync`，非 `fdatasync`）、校验长度、
原子改名（并同步父目录）、写本地索引。读取按范围提供校验摘要；scrubber 周期性校验。
删除先移动到 trash，超过保留期后回收（保留期见 §6.4）。

**代际标记（`.chunk.gen`）**：每个块文件旁可以有一个只含十进制代际的小文件，内容是
**写这份文件时所分配的代际**（见 §11"提前分配代际"）。它由写入路径与块文件在同一把
"按块锁"内更新，删除时按"标记 > 待回收代际则拒绝"判定，且**核对与移入 trash 在同一
临界区内完成**——这样即使块元数据尚未提交，在途的旧代际删除也不会把新副本移进 trash。
标记只增不减（同内容被新一代再写入时取较大者）；未分配代际的历史写入没有标记，删除
退化为仅按元数据判定（与历史行为一致）。`trash/<generation>/` 的分代与标记取值一致。

**外部输入校验**：任何外部输入在拼进路径前必须校验格式，避免 `../` 越出 `data_dir`。
规则有两条，不可混用：

1. `chunk_id`：内容寻址的 SHA-256，**64 位小写十六进制**（`isHexSha256`），用于 RPC
   的 `chunk_id` 与 `chunks/` 路径。
2. `request_id` / `upload_id`（staging 目录名）：**`[0-9A-Za-z_-]`，长度 1–128 字节**
   （`isSafeSegment`），不含 `/`、`\`、`.`。

均不合法则拒绝。落盘时校验内容摘要与 `chunk_id` 一致；**已存在的同名文件不视为幂等成功**
——先核对摘要，不符则覆盖重建（损坏副本不得被当作 durable）。损坏副本一律移入
`trash/corrupt/` 隔离，随后由修复巡检从健康副本重建。

## 5. 节点 RPC

长连接 RPC 使用 Protobuf，消息带 `cluster_id`、`node_id`、`term`、`request_id` 和 deadline。以 `proto/engine.proto` 为准，逻辑服务如下（“已注册”指 `NodeRpcServer` 实际挂载）：

- `RaftTransport`（已注册）：`RequestVote`、`AppendEntries`、`InstallSnapshot`。
- `ChunkService`（已注册）：`PrepareChunk`、`ReplicateChunk`、`CommitChunk`、`ReadChunk`、
  `DeleteChunk`。其中 `PrepareChunk` 恒返回就绪、`CommitChunk` 仅确认收到（块可见性只由
  Raft 推进），当前客户端侧也没有调用它们；实际跨节点调用的是 `ReplicateChunk`、
  `ReadChunk`、`DeleteChunk`。
- `ControlService`（已注册）：`ReadIndex`（Leader 确认多数派并回报提交索引）、
  `Membership`（**仅查询**节点记录与 Leader，按已提交配置上报角色，不是变更入口）、
  `QueryPlacement`（PG 副本节点查询）、`Propose`（写转发入口：非 Leader 把命令转给
  Leader 提交）。成员变更经 Raft 配置变更落地（`raft_conf_change`，运维入口
  `sp-admin cluster`，见 §11）；修复任务租约在 `RepairService`（见下条与 §6.3）。
- `RepairService`：`ExchangeDigest`、`ClaimRepairTask`、`ReportRepairProgress` 已注册。
  维护修复使用 cv=5 可续传分支，旧 cv=3 分支保留兼容。新请求/响应只新增字段：
  `resumable/completed_bytes/lease_epoch/progress_only/supports_resume`（§6.3）。
`DeleteChunkRequest.placement_epoch` 非零时进入专用 Placement 退休授权，0 保留 GC 原语义。
Placement 退休接收端复用 `ChunkStore::retireChunkGeneration` 的块锁内逐代判据：
`DELETED`、`ALREADY_ABSENT`、`NEWER_PRESERVED` 都可提交该节点的退休确认，
`RETRY`/未知结果保留任务并重试；兼容的 `DeleteChunkResponse.ok` 仅表示“待退休的旧在线
副本已得到确认”，不把三种确认结果误解为同一物理动作。

**服务端校验**：必须校验请求头中的 `cluster_id` 与 `node_id`（成员身份以**已提交的 Raft
配置**为权威来源，静态 `CLUSTER_NODES` 仅在无成员视图时兜底；`rpcMemberAccepted` 在任何
任期处理之前调用，拒绝计 `sp_raft_non_member_rpc_rejected_total`）以及 `ReplicateChunk` 的
`length`/`sha256`/`chunk_id`（与实际字节一致），不能信任
发送方声明。写 RPC 必须幂等，断线使用指数退避重试。`InstallSnapshot` 应答必须携带服务端
**真实当前任期**（而非回显请求 term），使 Leader 收到更高任期后降级。

### 5.1 节点间 TLS：证书与节点身份的绑定

- **已实现（默认强制）**：节点证书由集群 CA 签发，证书的 **SAN 或 CN 必须等于** 对端请求头
  里的 `node_id`。服务端以 `GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY`
  要求并校验对端客户端证书（须由 `CLUSTER_CA_CERT` 签发），再把客户端证书的 SAN/CN 与请求头
  `node_id` 比对，不匹配即 `PERMISSION_DENIED`；应用层另校验请求头 `cluster_id` 与
  `node_id ∈ CLUSTER_NODES`，请求体 `candidate_id`/`leader_id` 必须等于请求头 `node_id`
  （这一条始终强制）。因此**持有同一 CA 签发证书的节点不能冒充另一个 `node_id`**。
- **过渡开关**：`SP_RPC_CERT_IDENTITY_MODE=warn` 把"非回环自动强制"降级为**只告警放行**，
  仅用于存量证书 SAN≠node_id 的滚动升级期（先换证书、再切回默认 `enforce`）；默认即
  `enforce`，未配置/空值/非法值一律按 `enforce` 处理并告警——拼错一个字母不会静默放宽，
  默认必须 fail-closed。反方向的 `SP_RPC_REQUIRE_CERT_IDENTITY=1` 使**回环明文**连接也必须
  绑定，且不被 `warn` 覆盖。两个变量均每进程缓存一次，运行期不可翻转。
- **启动约束**（`Config::fromEnv`）：`NODE_CERT` 与 `NODE_KEY` 必须成对；配了节点证书必须
  配 `CLUSTER_CA_CERT`；**非回环的 `NODE_RPC_ADDRESS`（回环白名单仅 `127.0.0.1`、`::1`、
  `localhost`）且未配 `NODE_CERT` → 拒绝启动**。只配 `CLUSTER_CA_CERT` 不配 `NODE_CERT` 不会
  启用 TLS：回环下节点 RPC 为明文，非回环下则拒绝启动。

### 5.2 Raft 与 RPC 参数（以代码为准）

| 参数 | 值 | 出处 |
|---|---|---|
| 心跳间隔 | 100 ms | `raftnode.cpp` `k_nHeartbeatIntervalMs` |
| 选举超时 | 每次重置时取 **300 ms + 名次×200 ms + [0,100) ms 随机**，名次为本节点在**排序后的成员表**中的位置（0 起）。三节点即约 300–399 / 500–599 / 700–799 ms。确定性错开用于避免多节点同时竞选造成永久分裂投票；**不是** 300–600 ms 的统一随机区间 | `raftnode.cpp` `resetElectionTimer` |
| 拒票与选举续期 | 合法 voter 的更高任期必须持久化并退位，但拒绝其选票不得延后本节点选举；只有实际授票才续期。落后日志的重加入节点不能靠连续高任期请求阻止较新节点竞选；快照安装 pending 时同样拒票、不续期 | `raftnode_runtime.cpp` `handleRequestVote`；`testRaftStaleCandidateCannotPostponeElection` |
| Raft RPC 截止时间 | 100 ms（`RequestVote`、`AppendEntries`、`InstallSnapshot`、`ReadIndex`） | `rpc.cpp` `k_nRaftRpcTimeoutMs` |
| 块/转发 RPC 截止时间 | 30000 ms（`ReplicateChunk`、`ReadChunk`、`DeleteChunk`、`Propose`） | `rpc.cpp` `k_nChunkRpcTimeoutMs` |
| gRPC keepalive | 30 s 探测、10 s 超时 | `rpc.cpp` `channelArgs` |
| 客户端通道消息上限 | 收/发各 256 MiB + 1 MiB | `rpc.cpp` `channelArgs`（服务端未显式设置，见 §11） |
| 快照阈值 / 最小间隔 | `SNAPSHOT_THRESHOLD`=10000（100–10000000）/ `SNAPSHOT_MIN_INTERVAL_MS`=60000（1000–3600000） | `config.cpp`，行为见 §3 |
| AppendEntries 字节预算 | 1 MiB（条数上限 64 保留，取先命中者；至少携带 1 条防复制死锁） | `raftlog.h` `k_u64AppendEntriesByteBudget`，2026-10-13 §5.5 |
| check-quorum 降级窗口 | 2 × 本节点选举超时；窗口内无多数派应答即同任期退位。多数派**恒按当前投票配置**计算，在途快照不改变 quorum（该 peer 没有新鲜应答就按未确认计入；ReadIndex 同口径，拿不到多数派即拒绝读取） | `raftnode.cpp` `hasRecentQuorumLocked`，2026-10-13 §5.5 |
| 快照发送格式 / 分块大小 | `SNAPSHOT_SEND_FORMAT`=2（只允许 2/3；全体成员确认快照能力后切 3，发送侧门控，接收侧无开关兼容两种形状）/ `SNAPSHOT_CHUNK_BYTES`=2 MiB（64 KiB–2 MiB） | `config.h`，行为见 §5/§6.4，2026-10-14 §5.6 |

## 6. 关键流程

### 6.1 上传

1. Gateway 以幂等键查询结果，否则向 Leader 创建上传会话（对象 ID 与分片大小确定）；创建时按声明大小做写前空间检查（§10）。
2. 每个分片按其**对象所在 Placement Group** 落盘并复制到副本组（至少两个副本
   durable），再经 `put_upload_part_v2`（cv=8）在同一个 Raft apply / WriteBatch 中
   原子登记块记录、会话分片进度与反向索引——分片与完成请求可能落在
   不同节点，因此分片内容必须跨节点可读，完成时才可能合并。
3. 会话收齐全部分片后，完成请求**流式**按分片顺序装配对象块：逐块落盘/复制/提交，
   同时增量计算整文件 SHA-256；内存上界是"一个对象块 + 一个分片"。
4. 全部块完成后提交 `COMMITTED`（对象记录含块列表），会话置 COMPLETE。**块元数据
   的 Raft 提交失败必须中止流程**（返回 503），不得在缺块记录时提交对象；对象提交
   在状态机内还要复核每个引用块已登记为 COMMITTED、长度/摘要一致、块数之和等于
   对象大小——不满足则拒绝，避免"对象可见但块缺失/被替换"。
5. 返回对象版本、摘要和提交索引。

分片进度与内容的校验都在状态机内完成（同号同内容幂等、同号异内容 `part_conflict`），
并发分片请求不会互相覆盖进度，也不整份覆盖会话记录。写确认只统计**属于该对象
Placement Group 的副本**：接入节点若不属于该 PG，其本地落盘不计入 durable。

原子分片协议首次激活要求全部 voter 与 learner 明确支持 cv=8；已应用水位 >=8 后，
原子分片允许依赖持久化激活证明处理不可达/未知能力成员，仍拒绝明确低版本及本机低版本。
成员准入必须全部支持已应用水位；此规则不放宽 cv=5/6/7 的既有门控。
首次激活仍持拓扑控制锁到 apply；持久化激活后的普通原子分片并发提交，
继续执行能力复核及状态机授权/会话校验，不在全局控制锁内串行等待 I/O。

权限信封只可提高命令最低版本，不能把 cv=8 降为 cv=7。历史 `put_chunk` /
`put_upload_part` 日志保持 cv=1 原语义；新协议采用独立 op，避免混跑节点忽略字段而分叉。
块代际、会话和引用索引同批成功或同批失败，同索引重放不重复推进代际或分片。
GC 宽限不承担事务隔离职责，不能靠延长宽限规避提交窗口。

### 6.2 读取

1. Gateway 获取对象元数据；需要最新结果时执行 ReadIndex（Leader 直接确认多数派；
   Follower 先问 Leader 的提交索引，再等待本地状态机追平，最长 2000 ms，超时返回 503）。
2. 选择本地已应用且健康的副本，按范围读取并校验——每个跨到的块先**整块校验摘要**
   （本地按 1 MiB 缓冲流式校验，**本地副本读取不整块驻留内存**；摘要一致后按需读切片）。
3. 本地副本缺失/损坏（摘要不一致）时隔离损坏副本并切换其他副本，只接受摘要一致的
   副本；损坏副本由修复巡检重建。**副本回退读会把整块读进内存**（一个对象块，
   ≤256 MiB，`distributed_engine.cpp` 的 `cache.m_strRemoteData`），回退并发时内存
   峰值按“并发数 × 256 MiB”估算（容量规划见 distributed-operations §9）；改为按范围拉回
   属后续项。
4. Blob 与媒体 GET **按块流式**返回（`common/stream.h`）：接入层每块 64 KiB 拉取
   写出，峰值内存与单块同阶、不随文件或 Range 大小增长；`HEAD` 只取真实长度，
   不读正文。

### 6.3 修复

**实现（v2.53 起；已构建，本机回归范围见验证记录）**：`repairMissingReplicas` 按已提交对象发现本节点缺失或长度
不符的权威副本，先 ExchangeDigest 找健康源，再向 Leader 领取任务，分段拉取并回报。
任务 ID 含 chunk/generation/target_node，同块两个坏副本相互独立。领取与回报经 Raft；
每次重领递增 lease_epoch，旧进程同 node_id 的迟到回报也会被拒绝。租约为 60 s，
每段持久检查点续期；三次失败转 FAILED，FAILED/CANCELLED 不自动领取。

检查点保存于 `<STORAGE_ROOT>/repair-checkpoints/<sha256(task_id)>/checkpoint.part`，
不在 staging 通用清理范围。每段最多 1 MiB，低带宽时进一步缩小；write+fsync 后才能
回报 completed_bytes。重启从文件大小与已确认偏移的较小值续传，允许在文件丢失后回退
偏移重新传输。整块 SHA/长度校验、overwrite durable 后才回报 SUCCEEDED；完成响应丢失
可幂等补报，文件已完整且任务检查点到末尾时由维护补报。写盘前预约约两倍块长空间。
若任务已是 SUCCEEDED 而清理前退出，维护先确认本地仍有检查点，再核对任务 owner、
chunk、generation、完成偏移与本地块 SHA，清理残留文件并同步目录；无残留时不触发校验。
任务不改变权威副本集合；迁移单独负责。限速沿用 REPAIR_BANDWIDTH_BYTES_PER_SEC。

`sp-admin repair status/retry/cancel` 须停本节点服务；修改只入队，运行中的任务须等租约
过期才可人工控制。retry 保留已确认偏移并清零失败次数，cancel 隔离旧代次。
检查点失败后保留以供重试，取消/FAILED 的磁盘检查点目前须停机处置，不能删除运行任务
的目录。扫描仍有对象遍历成本；任务状态的分页查询不代表全局任务计数。

**手动 Placement 迁移（v2.53 起；已通过本机正常路径与两个崩溃边界）**：首次使用显式给出旧节点集合；以后以
`placement/state/placement_v1` 为准。管理命令采用管理员信封、指纹去重和同批审计。
状态依次为 IDLE → RUNNING → RETIRING → COMPLETE，每次 begin 令 epoch 单调加一。
RUNNING 暂停块登记，旧 epoch 在途 put_chunk 由 apply 拒绝；元数据读和已提交对象读取
继续可用。每批最多 32 个块，先复制并确认全部三个目标 durable，再提交连续游标和
完整旧值 CAS，只能修改 replica_nodes/placement_epoch。读取与修复以 ChunkRecord
为权威；复用同内容块时保留其 PG 归属，不能按引用对象的 PG 覆盖。

扫描完成将 nodes 切到目标并恢复新块登记，同时进入 RETIRING。块切换与退休任务同批
落盘；接收端只能凭本地已 apply 的对应 epoch/generation/remaining 授权删除旧副本，
且在按块锁内复核当前副本不含本节点。删除移入 trash、沿用固定七天保留，不推进业务 GC
水位。每个确认经 Raft CAS 移除 remaining，任务全空才能 COMPLETE；不可达节点会使
退休阶段持续重试。RUNNING/RETIRING 禁止成员变更，入口先 ReadIndex 追平；完成后仍
承担 Placement 的节点不能移出 voters。缩容必须先迁移、后移除旧节点。
最高已应用命令水位达到5后，成员变更还须确认目标中所有voter/learner可达并支持cv≥5；
沿用既有 `state/max_command_version` 的快照水位，不另设协议开关。

这是节点集合持久化加逐块 CAS 的有写暂停方案；4096 PG 的 pg/ 物化与无写暂停迁移仍未实施。

**自动 Placement（P3，cv44）**：默认关闭（`PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC=0`）。
开启后，Leader 在 `IDLE`/`COMPLETE` 时通过 Membership 扩展字段逐个采集**全部已提交
voter** 的容量（响应方自报 node_id、available、capacity、valid；Leader 用单调时钟盖章）。
目标集合是当前已用比例**严格 <80%** 的 voter（`used=capacity-available`），按节点 ID
升序；CPU 不是放置判据。缺样本、身份不符、采样阶段 >5s、容量为 0、available>capacity、
目标文件系统身份缺失/重复（共用同一物理文件系统）、扫描错误/溢出/超过安全块数上限一律
fail-closed。

自动尝试使用独立 op/版本 `placement_auto_begin` / `placement_auto_start` /
`placement_auto_abort`（cv44），命令携带发起 Leader 的 `leader_term`/`leader_epoch` 及
单调 `plan_seq`。begin 持久化由**命令冻结**的源节点（不得写入本机 CLUSTER_NODES 默认值）、
prior 状态/节点并进入 `PLANNING`（权威写暂停，put_chunk/put_chunk_v3 在 preflight 与
apply 都拒绝）；abort 后 `plan_seq` 继续作为围栏，迟到的重复 begin 不能重开同一计划。
Leader 在 PLANNING 下先用持久化目标集合完整扫描 committed 块，然后重新采样、要求目标集合
不变、并复核 term/leader_epoch/配置未变；worker 会重写每个目标副本，因此投影按
`Placement::groupForPg` 对每个目标计入一次块长（缺失=新增，已存在=临时覆盖峰值），不把
已记录副本当成免费，再校验投影仍严格 <80% 且可用/容量 ≥ `MIN_FREE_RATIO`。start 持久化
post-scan 样本摘要；生效带宽必须 >0 且不超过 30% 预算（预算 1–3 的 floor=0 不得启动或
退化为不限速）。扫描期间删除只会减少投影；不冻结删除。自动复制按最多一秒额度分段等待，
每段复核运行状态与当前 Leader 任期，完成后再复核一次，避免低带宽下停机/换主后继续复制。
自动迁移复用既有迁移/退休 worker，但使用独立限速器；手动迁移继续使用修复限速器。换
Leader/重启时以**冻结计划预算**和**当前 Leader 的非零修复上限**重算本地 cap
（floor(预算*30%)，再与当前 repair cap 取 min），不沿用前任 repair 派生出的更严格值；
持久化 effective cap 仅作为计划证据并继续由 apply 校验。自动复制按最多一秒额度分段
等待，每段复核运行状态与当前任期，完成后写文件前再复核一次。abort 的提交版本门控只在
**已持久化 CV44 计划 + 水位>=44** 时允许未知能力的已提交成员按已证明支持计票，以保证
多数派能清除写暂停；显式低版本报告仍拒绝，begin/start 不放宽。`sp_host_cpu_busy_ratio`
持续 5 分钟严格高于 70% 发出告警，不作为放置决策输入。

**升级与回滚**：手动 Placement 引入时最高命令版本升到 5（历史；当前二进制最高版本见
`include/engine/command.h`，P3 自动 Placement 为 cv44）；迁移、退休、修复 v2/control 都是
cv=5，要求全部 voter 与 learner 明确报告支持；cv≤4 保持既有门控。先升级全部节点，再发新命令。
普通业务仍按各 op 最低 cv 编码，新增 placement_epoch 是附加字段。任何 cv=5 已应用后
禁止旧二进制原地回滚，须恢复升级前整集群冷备份。快照按既有六 CF 保存进度与任务。

**周期 scrub（批次 5 §4.1）**：受引擎生命周期管理的独立线程，按 `chunk_id` 分页扫描**本地
已落盘副本**（每页最多 128，全局游标循环，重启从头），每块**强制完整读出并核对 SHA-256**
（不受进程级"已校验缓存"跳过），发现真损坏（摘要不符）才隔离、由修复巡检重建。带宽受
`SCRUB_BANDWIDTH_BYTES_PER_SEC`（默认 16 MiB/s）独立限速；扫描周期沿用 `EXPIRE_SWEEP_SECONDS`。

**已校验缓存（批次 5 §4.1）**：`ChunkStore` 持有进程级有界 LRU（`CHUNK_VERIFY_CACHE_ENTRIES`
默认 4096），键含 `chunk_id` 与打开 fd 的 `dev/ino/size/mtime/ctime`；读路径命中即跳过整块
SHA（小 Range 不再被放大成整块读+哈希），文件身份变化、过期、写/删/隔离即失效。缓存不能发现
"不改身份"的介质静默损坏，由周期 scrub 补充该边界。

### 6.4 维护与 GC

旧协议 `delete_chunks` 对整批删除使用一次同步 WriteBatch，墓碑、块记录删除、
`max_gc` 与已启用协议所需的 pending 保留同批持久化；重复块只计一次。
引用索引未就绪时仍扫描全部权威来源并在 apply 内复核。为减少长时间持有 apply 执行权，
仅对**键和完整原始值均相同**的记录复用纯解码结果（每引擎最多 32768 条、64 MiB 预算）；
每轮仍读取权威键值，不缓存读取错误、解码失败或缺失键。缓存可随时丢弃，重启、换主、
快照安装均不把它作为索引完成证明；超限退回正常解码，不修改删除判据或协议版本。

维护循环按 `EXPIRE_SWEEP_SECONDS`（默认 300 s）周期运行，依次执行装配恢复、过期上传回收、
临时目录清理、版本墓碑回收、孤儿块回收（含 trash 回收）、登录限流回收、转换任务租约
恢复、修复巡检与快照检查，负责：

- **过期上传回收**（`expireStaleUploads`）：`expires_at` 已过的 OPEN 会话置 `EXPIRED`
  （GET 返回 410），其分片块的元数据与副本文件被回收。TTL 由 `UPLOAD_TTL_DAYS`
  （或秒级 `UPLOAD_TTL_SECONDS`）决定。过期走**条件命令** `expire_upload`：apply 内
  以状态机当前会话复核"仍是 OPEN 且已到期"，不用整份覆盖（否则会丢并发写入的分片
  进度、甚至把已 COMPLETE 的会话改回 EXPIRED）。
- **版本墓碑回收**（`purgeDeletedVersions`）：`deleteVersion` 只写 DELETED 墓碑；
  这里做第二阶段——回收该墓碑版本引用、且不再被任何存活版本引用的对象（先删块，
  再删对象记录），最后把版本置 `PURGED`。**必须先过保留期**：`deleted_at` 距今
  不足 `VERSION_RETENTION_DAYS`（或秒级 `VERSION_RETENTION_SECONDS`）时跳过，
  否则"删除一个版本"会在下一轮维护就物理消失，误删没有恢复窗口。
  `PURGED` 标记的提交失败不计数（版本仍是 DELETED，下一轮重试）。
- **孤儿块兜底**（`reclaimOrphans`）：移除既不被任何存活对象引用、也不属于仍为 `OPEN`
  的上传会话的块元数据；同时回收 trash 超保留期的分代。判据是"引用集合的补集"，
  引用集合必须覆盖**全部**来源：对象记录内嵌的块列表、文档键布局里独立的
  `object/<id>/chunk/<index>` ChunkRef 记录、以及仍为 `OPEN` 的上传会话的分片。任一来源
  漏掉都会把仍被引用的块当孤儿删掉（`releaseChunks` 会同时删元数据与各副本文件，
  不可恢复）。引用集合只读**已提交状态**、不读本机时钟：会话是否算引用只看会话状态是否
  为 `OPEN`，到期本身不是回收依据——到期会话必须先经 Raft 提交为 `EXPIRED`
  （`expire_upload`），其分片块才可能被回收；维护循环因此把 `expireStaleUploads` 排在
  `reclaimOrphans` 之前，未提交的过期只让回收晚一轮，绝不会提前删掉活数据。此外三重保护：
  1. **只由该 PG 的副本持有者发起** —— 非持有者本地没有文件、无法校验副本状态，
     由它发起等于在远端删掉它无法验证的数据；
  2. **记录年龄宽限**（`created_at_ms`，`GC_GRACE_SECONDS`，默认 60，范围 1–86400）——
     装配中的对象"块已写、对象尚未提交"期间该块无引用，而这段时间非持有者本地本就无文件
     可供按文件年龄判断，只能靠记录自带的创建时间；年龄未知（旧数据）时保守跳过；
  3. **本地文件年龄宽限** —— 记录刚提交、本地文件仍在复制中。
- **trash 保留期**：`reclaimOrphans` 调用 `reclaimTrash(7*24*3600)`，**保留期写死 7 天**
  （`distributed_engine.cpp`），**不可配置**；按 `trash/` 下各子目录（含 `corrupt/`）的目录
  修改时间判断，早于 7 天的整个目录被清空删除。`GC_GRACE_SECONDS` 只是上面第 2 条的
  “块元数据记录年龄宽限”，**与 trash 保留期无关**；`VERSION_RETENTION_*` 是版本墓碑的保留期，
  同样与 trash 无关。一个被删除的版本占用的磁盘因此要经过“版本保留期 + trash 7 天”后才
  真正释放。
- **登录限流回收**（`sweepLoginAttempts`）：回收过期的 `login-attempt/` 记录。
  （`web-session/` 已由 `sweepWebSessions` 回收；幂等记录由 `sweepIdempotency` 按 TTL 回收。
- 块元数据经 Raft 删除（`delete_chunk`/`purge_object`），本地副本文件由发起方另经
  节点 RPC 的 `DeleteChunk` 删除（文件是节点本地状态，不走 Raft）。
- 引擎以 gauge 发布 Raft 角色/任期/commit/applied/apply lag、staging 残留到 `/metrics`
  （指标名见 distributed-operations 的“巡检与修复”）。

## 7. 兼容层

保留既有 HTTP 路径、状态码、鉴权头、分页和 SDK 方法。`src/api/gateway.cpp` 只做协议
翻译：把请求转成 `StorageEngine` 调用、把 `EngineResult` 映射为响应，**不读取 RocksDB
具体键、不拼接存储路径**。引擎是唯一后端，客户端不感知存储细节。

## 8. 故障处理

| 场景 | 处理 |
|---|---|
| Leader 在提交前宕机 | 新 Leader 根据日志和幂等键重试，未提交对象不可见 |
| 两副本 durable 后客户端断线 | 查询幂等键恢复成功结果 |
| 单从副本故障 | 多数派继续服务，后台补齐第三副本 |
| 少数派分区 | 拒绝写入，恢复后追日志并修复块 |
| 摘要不一致 | 隔离损坏副本，从健康副本重建 |
| Raft 日志已应用条数超过快照阈值（`SNAPSHOT_THRESHOLD`，默认 10000 条，且距上次快照 ≥ `SNAPSHOT_MIN_INTERVAL_MS`） | 生成带状态机索引的全量快照，再把日志截断到快照索引（§3）；落后到日志已被截断的 Follower 经 `InstallSnapshot` 追赶 |

## 9. 性能与资源

### 9.1 内存与并发上界

上传采用流式分块和有界内存：请求体 `BODY_MEMORY_LIMIT`（默认 1 MiB）以内放内存、超出溢写
临时文件；分片在接入层整片累积（上界 `PART_SIZE`）；装配上传一次占用一个对象块（256 MiB）；
下载按 64 KiB 流式，仅副本回退读整块驻留（§6.2）。复制使用长连接。各路径的内存上界与
峰值估算（推导值，未压测）见 distributed-operations §9。磁盘写满（ENOSPC/EDQUOT）的错误
映射见 §10。

### 9.2 限速与资源上限：目标值与现状

**目标值（未实现）**：Raft 日志、RocksDB compaction、修复流量和前台 IO 分别限速；每 PG
设并发上限；默认不超过 CPU 70%、磁盘空间 80%、后台带宽 30%，由压测调整。以上数字均
为设计目标，**代码中没有对应实现，也未经压测**。

**现状**：

- 修复路径使用令牌桶限速（`RateLimiter`，`REPAIR_BANDWIDTH_BYTES_PER_SEC`，默认 0=不限速，
  上限 2^50）。P3 自动 Placement 使用独立令牌桶，速率由 `PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC`
  按 floor(30%) 推导；两者互不覆盖。Raft 日志、compaction、前台 IO 均无限速；没有每 PG
  并发上限；主机 CPU 70% 阈值只用于告警，不控制资源占比。
  前台并发只受 `CONNECTION_LIMIT`、`UPLOAD_CONCURRENCY`、`DOWNLOAD_CONCURRENCY`
  等接入层配置约束。
- 自动 Placement 的“已用 <80%”只是**选节点**的容量门槛，不是全局磁盘水位；释放后仍由
  `MIN_FREE_RATIO` 拒写线兜底。
- “磁盘空间 80%”与现有水位的关系：80% 使用率等价于空闲 20%，比 `WARN_FREE_RATIO`
  （默认 0.15，即使用率 85%）与 `MIN_FREE_RATIO`（默认 0.10，即使用率 90%）都更严，
  **三者尚未统一**。当前真正生效的只有 `MIN_FREE_RATIO`（拒写线，§10）；`WARN_FREE_RATIO`
  在分布式引擎路径上没有运行期效果（§11）；“80%”未实现。

### 9.3 Raft 施加、发布与复制排队

AppendEntries 应答通过显式 `has_applied_index` 能力位携带已同步落盘并已发布的
`applied_index`，复制 ACK 仍不等待本次施加。Leader 除本地容量外，对持续推进且已追上
窗口的投票副本，限制未施加前缀为16条；learner、尚在追赶的副本、未声明能力的旧应答
不持有该软容量。500ms未推进即释放软容量，相同索引的重复ACK不续租；重新追上才再次启用。
等待期间主动刷新受20ms节流的复制/心跳，不延长原绝对期限。此反馈不参与 quorum 或
ReadIndex；应答必须符合当前任期/领导代际，低任期 `success` 同样拒绝。

已提交日志由单一 apply worker 顺序施加，复制 ACK、发送者和 ticker 只发出有界唤醒，
不等待状态机施加。状态机写入及 lastApplied 同步落盘在 Raft 锁外完成，随后逐条
发布真实结果和已应用边界；全局等待者广播合并到批次末尾，提案排队时也在每 4 条
发布边界通知，使下一批复制与剩余施加重叠；失败或代次变化立即通知。
追加入口串行排队，直到本条日志已锁外派发复制后才允许下一次追加，不串行等待网络；
存在已落盘、待发布的结果时先释放 Raft 锁等待，避免连续 fsync
写者饿死发布线程。失败索引单独发布，单次 propose 不通过反复唤醒 apply 隐藏首次失败。

入口按 FIFO 合并已排队命令，每批最多 4 条、合计最多 1 MiB（首条超大命令仍单独
处理），不增加凑批计时器。尚未施加的本地日志窗口最多容纳 8 条新追加；等待容量
释放 Raft 锁，并在必要时先驱动已有前缀的复制，避免无 ticker 时互等。容量等待
与本批每条命令自己的施加结果共用原有 1000 ms 期限，不在追加或复制结束后重新
计时；实际复制确认仍有独立的 500 ms 窗口。条件变量到期后仍重检容量及角色。
每条命令保留独立索引、领导代际和真实施加结果，批量 fsync 不代表批量确认成功。

复制参数在 Raft 锁内组装、锁外投递。每 peer 保存最大已入队序号，即使较新作业已
出队，也拒绝迟到的旧序号和重复序号，避免旧参数覆盖新进度。RPC 瞬时失败后由
发送者按当前任期和 nextIndex 重新组装投递，不依赖后续业务或 ticker；继续遵守
20ms 派发节流、100ms RPC 和 500ms 提交期限。以上调整不改变 WAL、fsync、
多数派耐久性或成功响应必须已施加的判据。实际长跑结果见
[现有检查实跑证据](../scripts/existing_checks_evidence.md)。

快照正文/描述符、边界、配置条目索引及日志压缩仍在同一个 sync 批次提交。
压缩使用标准 RocksDB 范围墓碑，不在 Raft 锁内逐条扫描待删除日志，也不因迭代
越过日志前缀而连带读取大快照正文；保留后缀与冲突整段丢弃的裁决不变。
快照批次的 prepare/write 分别计时，以区分构造与 WAL/fsync 停顿。

## 10. 容量水位与 507 语义

以 `ChunkStore::checkSpace`、`fsutil::throwFsError` 与 `DistributedEngine` 为准。

- **前置预检**：
  1. **创建上传**：`createUpload` 在建会话前按**声明的对象大小**检查**接入节点本地**数据目录所在
     文件系统；
  2. **标注准备工作区前**：`annotationPrepare` 按源包 `raw` 视频字节数估算预览产物与临时用量，
     同样调用 `checkSpace`，不足即在前置检查阶段拒绝（对外 HTTP 507 `insufficient_storage`）；
- **实际新增数据的预约**：
  - 分片写入与对象装配复用 `writeChunkWithReservationRetry`，本地新增块写盘前通过
    `ChunkStore::reserveForWrite` 预约；远端 `onStoreReplicaChunk` 同样独立预约。
    预约或 `ENOSPC`/`EDQUOT` 失败按稳定错误码分类：本地容量不足、或副本因容量不足而
    未达到 durable 门槛时，对外为 507 `insufficient_storage`；已达到门槛仍允许提交。
  - HTTP 缓冲正文溢写由 `BlobStore::reserveForWrite` 预约请求体空间；同文件系统上的
    BlobStore 与 ChunkStore 共享在途预算，避免并发预留一起越过拒写水位。
  - 可续传修复为检查点及最终写块预约两倍块长；迁移的本地目标与远端副本入口也执行预约。
    后台失败保留任务、后续重试，不报告 durable 或提前切换权威副本。
- **判据**：用 `available`（不含特权保留块）而非 `free`；要求 `available ≥ 待写字节`，且
  写入后 `(available − 待写字节) / capacity ≥ MIN_FREE_RATIO`（默认 0.10），否则抛
  `insufficient_storage`。创建上传与标注准备时抛出的错误对外为 **HTTP 507**，并计入
  `sp_write_rejected_capacity_total`。创建上传的声明大小检查不是全生命周期预留，只检查
  接入节点，不乘副本数；后续每个实际新增块在落盘节点分别预约。预约为进程内状态，异常或
  退出时释放；重启后依据实际可用空间重新检查。
- **边界**：预算不能约束其它进程、Raft/RocksDB 元数据及文件系统管理开销，也不能代替
  真实磁盘满载演练。普通 I/O 故障仍是 500/503，不得按包含“空间”的错误文案误归为 507。
  legacy 装配失败后的会话恢复仍按原协议处理；容量分类本身不提供新的装配恢复保证。
- **后果**：容量不足时系统优先保留读取、拒绝写入；**读取路径不受影响，不会自动删除任何
  业务数据**。空间只会通过版本墓碑回收、过期上传回收、孤儿块回收与 trash 回收释放（保留期见
  §6.4），需要立即释放时由运维按 distributed-operations 的“容量与回收”处置。

## 11. 尚未实现（已知缺口）

以下为当前阶段的简化或疑点，与 §5/§6 的理想形态有差距，作为待办明确记录。标注“疑似/待实测
确认”的条目是依据代码阅读提出的疑点，**尚未经测试确认，不是已确认缺陷**。

**已确认的未实现 / 简化**

- **成员变更已进入 Raft（配置变更）**：投票成员持久化在 `raft/conf_state` 并随快照携带，
  `raft_conf_change` 走日志复制，**一次只允许一条未完成变更**；加入走「非投票加入 → 追平 →
  promote」，被移除节点在 **RPC 身份层**被拒（不因更高 term 退位，避免 term inflation）。
  升票的 `membership_learner_not_caught_up` 表示尚未追加配置的瞬时复制门控，管理队列
  保留原条目为 pending 并退避重试、不越序；不会写入需人工确认的 blocked 诊断。
  `matchIndex >= committed_conf_index` 的 Raft 判据与 readiness 队列门控保持不变。
  **驱逐窗口已实现**（raft-membership 设计 §4.8/Q6）：提交含「移除投票成员」的配置后，
  Leader 记录待送达集合（节点 → `conf_index` + 到期时刻），窗口内继续向该节点发送
  AppendEntries（至少包含配置条目）；收到成功应答且 `matchIndex >= conf_index` 即移出并计
  `sp_raft_eviction_window_delivered_total`，到期未送达则移出并计
  `sp_raft_eviction_window_expired_total`（日志事件 `engine.raft_eviction_window_delivered` /
  `engine.raft_eviction_window_expired` 区分送达与放弃）。窗口默认 **30 s**，可由运行期配置
  `SP_RAFT_EVICTION_WINDOW_MS` 覆盖（100 ms–1 h；非法值回落默认并告警）。收尾复制是
  **尽力而为**：被移除者不加入投票集/复制目标，其应答不参与 quorum、ReadIndex 与
  check-quorum，也不因其更高 term 退位；未发生移除时复制路径与原实现一致。**仍未实现**：
  复合变更（一次多台，需联合共识）；移除本身仍不迁移数据，先完成 §6.3 手动迁移再移除。
- **Placement 的持久化范围**：v2.53 起持久化节点集合、epoch、游标、退休任务与每块权威副本；
  不物化 4096 个 pg/ 键，也不做自动重平衡。待评审
  Placement 草案
  的完整物化/在线迁移方案未实施。**3→4 迁移与正常退休路径已有永久回归**
  （`test_placement_migration.py`：128 块迁移、退休后每块恰好三份在线文件、逐节点读回）；
  `test_failpoints.py::test_failpoint_placement_resumes_after_leader_crash` 已在本机节点 RPC
  注入构建下通过两个崩溃边界：迁移批次/游标已提交、旧副本已退休但确认尚未提交。
  两者均先停机复查持久化中间态，强制由其它 voter 选出新 Leader，再从原数据根恢复，
  最终处理数仍为 128、每块三份在线文件且逐节点读回一致。迟到/错误代次与新代际文件保护
  另有接收端单元回归；目标副本不可达、跨机及更大数据规模仍未新增验收。
- **节点证书绑定节点身份：已实现**（默认强制，§5.1）：服务端比对客户端证书 SAN/CN 与请求头
  `node_id`，不一致即拒绝。存量证书 SAN≠node_id 的滚动升级期可用
  `SP_RPC_CERT_IDENTITY_MODE=warn` 只告警放行（显式过渡，默认 `enforce`，非法值按 `enforce`
  处理）；证书轮换已有本机回环演练，跨机仍未验收（见本节末条）。
- **容量保护范围**：分片、装配、副本接收、HTTP 溢写、修复与迁移已接入空间预约或容量检查
  （§10）；实际磁盘满载、外部进程竞争和元数据盘耗尽仍需独立演练，不以预约回归代替。
- **后台限速与资源上限未实现**：仅修复路径有限速（默认不限）；Raft 日志 / compaction /
  前台 IO 限速、每 PG 并发上限、CPU/磁盘/带宽占比均为目标值（§9.2）。
- **会话与幂等记录回收**：`login-attempt/` 由 `sweepLoginAttempts` 回收；`web-session/` 与 `idempotency/` 分别由 `sweepWebSessions`、`sweepIdempotency` 按宽限期和 `IDEMPOTENCY_TTL_SECONDS` 回收，均使用 CAS。
- **快照兼容与后续验证**：v2 JSON、v3 文件式快照及分块传输均已实现，默认发送 v2，v3 受
  配置与全体成员能力门控（§3、§5.6）。容量压测、升级演练和最新整改限制仍须单独验收。
- **修复扫描成本与验收**：维护扫描接入 ExchangeDigest/claim/checkpoint/report（§6.3），
  仍遍历对象；本机回归已覆盖三副本恢复、SIGKILL 后检查点续传及成功任务残留清理
  （`test_repair_service_resume.py`）。混合版本旧协议互通与跨机仍未验收，不能据此宣称上线验收完成。
- **枚举未驱动**：`ObjectState` 的 `CREATING`/`DELETING`/`ABORTED` 与 `ChunkState` 的
  `STAGING`/`DURABLE`/`REPAIRING`/`CORRUPT` 仅有定义，状态机不使用。
- **备份/恢复**：已提供停机 CLI（`sp-admin backup` / `restore`，见 docs/backup-restore-procedure.md）；
  三节点整体演练与 RPO/RTO 演练仍在排期（见 docs/release-acceptance.md）。
- **目标环境验收未完成**：本机写路径压测、节点重建、故障转移计时和证书轮换已有记录
  （distributed-operations）；跨机、混合版本升级及目标规模容量/RPO-RTO 仍须独立验收。
- **`chunk_id` 是全局键**：未初始化 Placement 的旧路径仍保留历史行为；epoch>0 后复用块
  沿用权威 PG 与副本，读取按 ChunkRecord 回退。更改内容寻址键格式不在本轮范围。
- **令牌输入：已实现**：2026-10-08 已提供 `SP_BOOTSTRAP_TOKEN` 与 `--token-stdin`。
  兼容保留的 `--token <token>` 不用于运维流程，令牌不应出现在命令行或日志。
- **离线管理：当前实现**：约定节点停机入队，启动后经 Raft 应用；在线
  `/v1/admin/*` 已存在。入队成功、队列清空均不保证业务成功，多条命令不承诺原子性。
  投票成员永久不上报命令版本导致队列持续被门控的缺陷**已关闭**（提交侧改按投票成员多数派判定，
  合并 `4589611`，变更记录 v2.15）；队列的逐项结果查询与失败确认（`inspect-admin-queue` /
  `ack-admin-queue-failure`）仍未交付，见批次 4 整改说明 §10。

**待修复缺口（已定位，带触发条件、缓解措施与验收标准）**

以下缺口**尚未修复**，完成前不得当作已接受的长期边界；修完即从本清单删除。

- **跳过"提前分配代际"的历史日志边界**：代际标记与提前分配是 2026-10-10 引入的。由**更早的
  二进制**写入、且当时已 GC 完毕（无水位键、无墓碑）的块，其"已用过的代际"信息不可恢复——
  升级后同内容重传会重新从 1 开始编号。**2026-10-11 修订**：原先"恢复旧快照时保留本地更大
  水位"的缓解**已移除**——它与"恢复必须是快照的纯函数、同一快照重放同一命令得到同一代际"
  互斥（合并本地状态会让两节点在恢复后分叉，见 §2）。因此该缺口仍是**已接受的边界**：唯一
  缓解是升级后首个**新格式**快照落盘即关闭该窗口（此后 `chunkgen/` 随快照迁移，快照之后的
  分配由起点＝`snapshotIndex` 的重放确定性重建）。彻底解决仍需数据格式/日志版本门（升级前
  禁止跨版本重放），属后续工作。
- **批次 4 结构性缺口（全部已实施：5.1–5.3、5.5–5.9）**：设计方案写在
  `docs/code-review-remediation-plan.md` 第 5 章对应各节（含现状证据、键布局/协议变更、迁移
  与回滚、测试要点与未决问题）。**已实施（见变更记录 v2.5–v2.10，带判别性回归用例）**：§5.7（代际
  预约判据以 max_gc 为界）、§5.5（Raft 协议增强：check-quorum/冲突快速回退/Follower 提交边界/
  AppendEntries 字节预算/setTermAndVote 合并）、§5.1（项目记录迁到 `project/<seg>` 独立键，
  启动自动迁移 + `migrate-state` 离线子命令 + 过渡期双读；不可降级，回滚需恢复备份）、
  §5.8（未知 op / 解析失败 fail-stop + 命令版本 `cv`；2026-10-14 补按操作标最低 cv 与
  最高 cv 水位键 `state/max_command_version` + `sp_commands_max_version` 指标）、
  §5.2（`pkgidx/`、`convidx/` 二级索引 + 分页 + 扫描上限；可降级）、
  §5.3（`chunkref/` 反向索引置于独立 `chunkrefs` CF（第六 CF），`cv=2` 功能标记门控维护，
  回填 + 审计完成后 `delete_chunks` 才切点查、否则维持全量引用复核；新增第六 CF 不可降级）、
  §5.6（format:3 文件式快照 + 独立 `InstallSnapshotChunked` + 能力协商，见 §5、§6.4 与下方
  快照说明；**写出 v3/新增第六 CF 后不可直接降级**）、§5.9（P0-2 共用管理命令层 + `adminop/`
  去重 + 队列消费 + 在线 `/v1/admin/*`；新 op 标 cv=2，**禁止原地回滚**——见 §7 与 api.md）。
  该清单下的批次 4 条目**全部完成**；`adminop/`/`admin_audit/` 的保留期回收命令（§5.9.4
  后续）与需真实多节点/计时窗口的少数用例（按既有惯例 skip 并记录原因）为已知遗留。


**2026-10-11 复核修复（已从上述清单移出，带判别性回归用例）**

- **媒体播放未绑定请求项目**（方案 A）：媒体路由现接受可选 `project_id` 查询参数（**仅寻址**、
  优先于会话当前项目、不修改会话；仅浏览器会话且须落在授权项目内，未授权/不存在统一 404）；
  前端 `annotationMediaUrl` 携带资源所属项目。契约测试：
  `python/tests/test_annotation_smoke.py::test_annotation_media_project_param`（正常/参数缺失/越权）。
- **副本删除核对竞态**：`ChunkStore::writeChunk` 的幂等短路把“存在性校验 + 摘要校验 + 代际标记”
  移入与 `deleteChunk` 相同的按块锁临界区，消除“校验通过后、加锁前被旧代际删除移入 trash，
  仍向调用方报告 durable”的窗口。回归用例：`tests/engine_core_unit.cpp::testChunkStoreWriteDeleteRace`。
- **代际分配的重放幂等**：Raft 日志索引传入 apply；逐块水位记录 `{generation, last_index}`，
  同一索引重放返回存量代际且不写状态，`alloc_chunk_generations`/`put_chunk` 因此重放幂等，
  消除 `raft_apply_before_last_applied` 窗口下各节点记录代际分叉。回归用例：
  `tests/engine_chunk_meta_unit.cpp::testChunkGenerationReplayIdempotent`。
- **apply 读取部署常量**：基准标注摘要改由命令携带 `annotation_path`/`legacy_annotation_path`
  （Leader 依配置算好写入日志），apply 内不再读 `m_config`；basename 兜底要求**唯一**命中，
  歧义返回空串。回归用例：`tests/engine_annotation_unit.cpp::testAnnotationDigestPathFromCommand`。

**2026-10-11 P1 引擎修复（Fix-1/2/3）**

- **重启重放边界（Fix-1）**：`restoreSnapshotJson` 会整体替换状态机（重置到 `snapshotIndex`），
  因此 `RaftNode::start` 的重放起点由 `max(snapshotIndex, lastApplied)` 改为：恢复成功时
  ＝`snapshotIndex`，否则＝`lastApplied`（快照边界为 0 的损坏/空快照视为无快照，避免清空活
  状态机）。重放后若 `lastApplied` 仍落后于可重建边界（`min(commitIndex, lastIndex)`；恢复时
  另加持久化 `lastApplied`）则按 `engine.raft_replay_gap` 失败启动，拒绝以陈旧状态服务。
  回归用例：`tests/engine_raft_snapshot_unit.cpp::testRaftRestartReplaysCommittedEntriesAfterSnapshot`、
  `::testRaftRestartRejectsLogGapAfterSnapshot`。
- **快照恢复为纯函数（Fix-2）**：`restoreSnapshotJson` 不再合并本地水位（见 §2）。
  回归用例：`tests/engine_chunk_meta_unit.cpp::testChunkGenerationRestoreIsDeterministic`、
  `::testChunkGenerationRestoreMigratesWatermark`、`::testChunkGenerationOldFormatRestoreDeterministic`。
- **写入预约复核（Fix-3）**：三条主写入路径（`writeObjectChunks`、`assembleUploadToObject`、
  `putPart`）在写文件前用共用的 `DistributedEngine::revalidateChunkGeneration` 以状态机当前
  下界（`MetaState::chunkGenerationFloor`）复核提前分配的预约，过期即重新分配一次，并把新
  代际同时用于本地写入标记与副本下发；`ChunkStore::writeChunk`
  的幂等短路在文件已带**更大**代际标记时拒绝上报 durable。副本侧另有两道代际核对：
  `onDeleteReplicaChunk` 在本地状态机已持有更新代际时拒绝旧代际删除；`onStoreReplicaChunk`
  在写入前用状态机下界复核，若下界已推进到预约之上则**无论本地有无既有文件**都拒绝上报
  durable（`ChunkStore::writeChunk` 的标记核对只在文件已带更大标记时触发，无既有文件时不
  生效，二者互补，故副本侧防线覆盖全新副本）。原"读下界→写文件"的残余窗口由 **Fix-4**
  （提交前复核写文件预约，下界已越过即拒绝提交）闭合：文件写入不在下界约束内，但**元数据
  提交**必须与写文件预约一致，因此夹入的 alloc+GC 不会产生"文件已删、记录却 COMMITTED"的
  可见对象。
  回归用例：`tests/engine_chunk_meta_unit.cpp::testChunkGenerationStaleReservationCannotDeleteNewReplica`、
  `::testReplicaIngressRejectsStaleReservation`、`::testLeaderRevalidateChunkGeneration`
  （`testChunkStoreGenerationTag` 同步改为：过期预约写入返回失败而非成功）。
- **提交时复核写文件预约（Fix-4，闭合 Fix-3 残余窗口）**：三条主写入路径在提交块记录时携带
  写文件实际使用的预约（`ChunkRecord::m_u64Reservation` → `put_chunk` 命令的 `reservation`）；
  `MetaState::putChunkAllocatingGeneration` 在写入前用状态机下界复核，下界已推进到预约之上
  即拒绝提交（不写任何键），apply 返回专用码 `reservation_stale`，写入方重新分配代际后有界重试
  （≤3 次，用尽返回 `503 chunk_generation_conflict`）。
  这样"读下界→写文件→提交元数据"全程受同一下界约束：期间夹入的 alloc+GC 无法让"文件已被
  删除、块元数据却 COMMITTED"的对象变可见。`reservation==0`（历史命令/构造/单测直写）保持
  旁路语义。回归用例：`tests/engine_chunk_replica_unit.cpp::testPutChunkRejectsStaleReservation`。
- **安装快照丢弃冲突后缀（Fix-5）**：`RaftLog::saveSnapshot` 在安装权威快照时，若本地在快照
  索引处的条目任期与快照不一致（或本地无该条目且边界不等于快照），则把快照边界之后的本地
  后缀**整体丢弃**（与快照本体、边界同一 WriteBatch）。旧实现只删 `<= snapshotIndex` 的条目，
  旧后缀残留会在故障转移后被提交并施加，破坏 Raft 日志一致性。本地快照路径（`maybeSnapshot`）
  的 term 恒取自该条目，`bDiscardSuffix` 恒为 false，行为不变。
  回归用例：`tests/engine_raft_snapshot_unit.cpp::testRaftInstallSnapshotDiscardsConflictingSuffix`。
- **读取边界要求状态机追平（Fix-6）**：`RaftNode::readIndex` 在多数派确认后先 `applyCommitted()`，
  并要求 `lastApplied >= 读取时的 commitIndex` 才放行；状态机尚未追平（含启动时一次瞬时
  apply 失败）即返回 false，绝不放行"已提交但未恢复"的陈旧读。回归用例：
  `tests/engine_raft_core_unit.cpp::testRaftReadIndexWaitsForApplyBoundary`。

**2026-10-11 复核第二轮（评审方案 1/2/3/4/5）**

- **ReadIndex 本任期提交条件（方案 1）**：`readIndex` 在 quorum 确认之前先验证"当前任期已有
  条目被提交"（`termAt(commitIndex) == currentTerm`）；未满足时驱动复制已追加的本任期 no-op
  并推进提交，在有界读取期限（1000ms）内未达成则返回失败，绝不放行读取。不追加新日志
  （no-op 仍只由 `becomeLeader` 追加），且**不能只补一次 `advanceCommitIndex()`**——必须显式
  检查本任期提交条件。取得边界前重检任期与领导身份。回归用例：
  `tests/engine_raft_core_unit.cpp::testRaftReadIndexRequiresCurrentTermCommit`（撤销门控后该用例失败）。
- **复制轮次独立结果（方案 2）**：删除共享的 `m_nRoundAck`，`replicateToFollowers()` 返回
  `ReplicationRound`（发起任期、领导代际、本轮响应节点集合、是否观察到更高任期、是否达
  quorum、成功接受日志的副本数）。合并结果时在锁内校验任期与领导代际；过期结果整体作废
  （`m_bStale`），既不更新 `nextIndex/matchIndex`，也不充当新读取的确认。领导身份确认与日志
  提交推进**分开计算**：同任期、本轮的有效响应（含"日志不匹配被拒"）计入
  `m_setAcknowledged` 用于领导确认，只有成功接受日志才计入 `m_nReached` 推进 matchIndex。
  `becomeLeader` 递增领导代际 `m_u64LeaderEpoch`。
- **InstallSnapshot 持久化安装标记 + 可重入恢复（方案 3）**：不把两个 RocksDB 库的写入当
  原子事务，而用持久化安装标记跨越窗口。`RaftLog::saveSnapshotForInstall` 把快照正文、边界、
  冲突后缀处理与标记（`{index,term,sha256}`）同一 sync 批次落盘；随后恢复 MetaState；成功后
  `completeSnapshotInstall` 同步推进 `lastApplied`/`commitIndex` 并清除标记，再发布内存边界、
  返回安装成功。第 2 步之后失败即进入"安装未完成"状态（`m_bSnapshotInstallPending`），暂停
  读取与 apply。`RaftNode::start` 在正常重放前检查标记并据存快照重入恢复；快照不可用/校验
  失败则失败启动，绝不回退旧日志。**重发快照必须重入恢复、绝不提前 ACK**：安装收尾失败会
  留下未完成标记，Leader 用同一快照重发时，节点不能因"快照边界已推进"就直接 ACK——否则
  Leader 误判安装成功而 MetaState 停在旧状态；必须先重入恢复并完成收尾才 ACK。新增故障注入点
  `snapshot_install_after_raft_record_before_restore`、`snapshot_install_after_restore_before_complete`
  与 `snapshot_install_complete_persist_failed`（收尾落盘失败，不崩溃）
  （`snapshot_install_before_last_applied` 退役）。回归用例：单节点确定性用例
  `tests/engine_raft_snapshot_unit.cpp::testRaftSnapshotInstallProtocolResumesAfterCrash`、
  `::testRaftStartResumesPendingSnapshotInstall`、`::testRaftPendingInstallResumesOnReinstall`、
  `::testRaftSnapshotInstallCompletePersistFailureKeepsPending`；**真实 gRPC 三节点端到端**用例
  `python/tests/test_failpoints.py::test_failpoint_snapshot_install_resumes_after_crash`
  （参数化覆盖上述两个注入点：停掉落后节点、离线期间把 Leader 日志推过快照边界使其只能
  靠 InstallSnapshot 追赶，注入点命中 `_exit(86)` 后同根重启，`engine.raft_snapshot_install_resumed`
  日志证明走了标记重入恢复分支，且 node-3 追平后能读到全部对象、集群仍可写）。
  未启用节点 RPC 的构建下该多节点用例按能力探测跳过（打印原因，非静默）。
- **压缩区回退的前进提示（2026-10-20）**：落后节点的日志可能已被它**自己的本地快照**压缩到
  比 Leader 当前快照边界更靠后的位置。`AppendEntries` 的 `prevLogIndex` 落在对端压缩区时，
  Follower 必须回报 `conflict_index = lastIndex+1`（与“日志过短”同一语义的前进提示），
  Leader 在 `conflict_term=0` 的兼容回退中必须允许**前进**（不能只取 `min(prev, hint)`）；
  InstallSnapshot 的成功应答对 `nextIndex/matchIndex` 只增不减（matchIndex 在 Raft 中单调）。
  否则 Leader 会反复重发自己那份较旧的快照、收到“过期成功”ACK 后再改发日志，又在同一
  prev 上失败——`applied` 停在快照边界、读路径持续 503。回归：
  `tests/engine_raft_snapshot_unit.cpp::testRaftReplicationAdvancesPastFollowerSnapshotBoundary`。

**前端修复（2026-10-11 第二轮，评审方案 4/5）**

- **导航事务（方案 4）**：`navGuard` 新增 `runNavigationTransaction(fnAction)`：统一入口接收离开
  动作，串行化（同一时刻只执行一个事务，排队者在轮到它时读取当前守卫，不提前捕获旧守卫），
  等待保存/确认后核验页面代际（`navigationGeneration`），代际变化则对当前页面重新检查，核验
  通过后**同步**执行动作（核验与动作间不留 await）。episode/版本/端点切换与退出登录全部经此
  入口；端点的本地持久化与 `onEndpointChange()` 处于同一受保护动作内。回归用例：
  `web/test_nav_guard.mjs`。
- **自动保存会话代际（方案 5）**：`useDraftAutosave` 增加会话代际 `nSessionRef`，`reset` 时递增、
  **组件卸载时也在独立 effect（`[]` 依赖）递增**——卸载清理若挂在随 `fnSave` 变化的 effect 上，
  领取轮换令牌时会误作废正在进行的保存，故必须用不含依赖的 effect。
  保存任务**入队时**捕获代际，执行前、以及写入任何 ref/React 状态/调用 `optOnConflict` 前都
  重新校验；`flush()` 绑定代际，等待期间会话变化即抛明确失败；续租请求同样带 `alive` 守卫。
  旧队列任务、旧响应、旧 `finally`、卸载后的迟到响应均不得影响新会话。回归用例：
  `web/test_draft_autosave.mjs`（旧 409/成功/网络错误三种迟到响应 + reset 期间在途 flush +
  卸载后迟到响应）。

**前端修复（2026-10-11 第一轮，评审 P1-3/P2）**

- **草稿冲突后重新领取必须确认（P1-3）**：`AnnotationPage` 的 `doClaim` 在 `saver.hasPending`
  时显示工作台内联确认条；取消则保留本地编辑与失败标记并留在只读态，确认才丢弃重领。
  确认、取消、换资源和卸载均通过异步 Promise 结束，不阻塞主线程。只读加载 effect 在
  `hasPending` 时不再用服务端内容覆盖可见事件/episode 记录（仅更新领取者与发布版本）。
  回归用例：`web/test_annotation_guard.mjs`。
- **连接设置切换端点过导航守卫（P2）**：`App.tsx` 连接配置「保存」按钮在切换 API 端点前先
  过导航守卫（与"退出登录"同类出口），避免端点变化触发会话恢复、卸载工作台而静默丢弃未保存
  草稿；第二轮起改用 `runNavigationTransaction`（见上）。回归用例：`web/test_annotation_guard.mjs`。

**疑似问题（待实测确认）**

**疑似问题（待实测确认）**

- **Leader 切换后线性一致读语义**：Leader 分支的 `ensureFreshRead` 只调用 `readIndex()`
  （本轮心跳多数派应答），**不等待本节点 `lastApplied` 追平提交索引**。该窗口内读到旧状态的
  可能性仍需故障注入测试确认（Follower 路径有“等本地追平 Leader 提交索引、最长 2000 ms”
  的保护；多节点集群用例 `python/tests/cluster_smoke.py` 需要 gRPC，本机未装）。
  **2026-10-08 更正并修复**：本节此前称“新 Leader 追加当前任期 no-op 已实现”，实际
  `becomeLeader` **并未**追加。`advanceCommitIndex` 只提交“当前任期且多数派匹配”的条目，
  因此从当选到第一条客户端写入之间 `commitIndex` 无法前进，已复制到多数派却尚未提交的条目
  也不施加——该窗口内的读会返回旧状态。现已在 `becomeLeader` 中追加本任期 no-op；回归用例
  `tests/engine_raft_core_unit.cpp` 的 `testRaftLeaderAppendsNoopOnElection`（选举后无客户端写入即提交）
  与 `testRaftLeaderUnlocksOldTermEntries`（预置旧任期未提交条目，选举后必须被提交并施加）
  覆盖。临时移除该 no-op 时这两组断言恰好失败 6 项，判别力已实测。
  **2026-10-11 再修复（Fix-6 + 方案 1）**：Leader 分支的 `readIndex` 已补齐两重前置条件——
  先要求"当前任期已有已提交条目"（未满足时驱动本任期 no-op 提交并设读取期限，见上"方案 1"），
  再要求状态机已应用到读取边界；`m_nRoundAck` 共享计数已换成独立 `ReplicationRound`。
  至此 `ensureFreshRead` 的 Leader 分支与 Follower 分支一样不会返回陈旧读。回归用例：
  `testRaftReadIndexRequiresCurrentTermCommit`、`testRaftReadIndexWaitsForApplyBoundary`。
  **集群级已实测（2026-10-11）**：仓库自带预构建 gRPC（`~/opt/sp-grpc`，
  `PKG_CONFIG_PATH`/`LD_LIBRARY_PATH` 指向它 + `-DCMAKE_PREFIX_PATH`）即可启用节点 RPC。
  本机以该配置实跑了 `cluster_smoke.py`（选主/复制/三副本/回退/修复/scrubber/故障转移/GC
  全绿）与 `cluster_tls_smoke.py` / `cluster_tls_negative_smoke.py`（双向 TLS 全绿），
  以及快照安装协议的端到端注入用例。方案 1 的"旧 Leader 已确认 X、候选只收到 X 日志"这一
  精确交错仍由 Raft 层单测（`testRaftReadIndexRequiresCurrentTermCommit`）确定性覆盖，
  集群级未单独构造该交错，但不是"未装 gRPC 无法验证"。
- **大消息上限（已过时，2026-10-11 核实）**：`rpc.cpp` 客户端通道与服务端 `ServerBuilder` 均
  已显式设置接收上限为 `k_u64MaxChunkBytes + 1 MiB`（块上限 + 冗余），不再是 gRPC 默认 4 MiB；
  >4 MiB 的 `ReplicateChunk` 与 `InstallSnapshot` 不会被该上限拒绝（评审方以 8 MiB 块实测通过）。
- **`InstallSnapshot` 截止时间（已过时，2026-10-11 核实）**：快照 RPC 与分片 RPC 使用独立的
  `k_nSnapshotRpcTimeoutMs` / `k_nChunkRpcTimeoutMs`（`configureContext` 显式传入），不再共用
  100 ms 常规 Raft 截止（评审方以耗时 >350 ms 的快照 RPC 实测通过）。
 - **WARN_FREE_RATIO 的边界**：分布式引擎写入拒绝只使用 `MIN_FREE_RATIO`。
- **故障注入用例的命中点**：`raft_apply_before_last_applied` 的 `_exit(86)` 命中**该进程的首个**
  apply；单节点进程在客户端命令施加前先施加选举 no-op，因此 `python/tests/test_failpoints.py` 的
  `test_failpoint_apply_before_last_applied` 实际砸在 no-op 上，并未重放 `create_upload`（代际
  重放幂等改由 `tests/engine_chunk_meta_unit.cpp::testChunkGenerationReplayIdempotent` 覆盖）。真实重放
  需多节点或定向命中（“第 N 次 apply”）的注入方式。
- **`applyDeleteChunks` 的两步写**：回收墓碑写入与块记录删除分两次调用（非同一 WriteBatch）；
  重放时“记录已删则跳过”自愈、不产生代际分叉，但该非原子对值得复核。
## 12. 验收与测试

覆盖状态机、Raft 恢复、两副本 durable ack、幂等重试、节点/磁盘/网络故障、摘要损坏修复、GC/维护、API/SDK 回归。

验收指标与现状（“待量化”表示指标尚无可执行的判定标准）：

| 指标 | 判定方式 | 现有对应用例 |
|---|---|---|
| RPO=0 | 写确认（≥2 副本 durable + Raft 多数派提交 + 同步落盘）后，任一单节点永久丢失不丢；**场景：成功应答后 kill -9 一个节点/清空其数据目录，读取对象字节一致** | 单节点重启持久性：`python/tests/test_crash_recovery.py::test_committed_part_survives_restart`、`::test_complete_is_idempotent_after_restart`；“节点永久丢失”场景**尚无对应用例** |
| 单节点故障 RTO≤15 分钟 | 起点：故障注入（停止一个节点）；终点：`/health/ready` 恢复 200 且创建上传/读取成功。**待量化**：需定义是否含故障节点重建与补齐三副本及数据规模 | `python/tests/cluster_smoke.py` 覆盖“停 Leader 后重新选主并继续写入”，**不计时**；无 15 分钟判定 |
| 已提交对象读取成功率 100% | **待量化**：需指定观察窗口与故障注入场景（建议：单节点停止期间、副本被删/被改坏期间，对全部已提交对象循环读取并统计非 2xx） | `python/tests/cluster_smoke.py`（副本被删/被改坏后读取与自动修复）；无窗口化的成功率统计 |
| Raft 参数（选举超时、心跳、快照阈值） | 选举超时按排名错开、故障转移收敛、`SNAPSHOT_THRESHOLD` 触发快照并截断日志、落后节点经 `InstallSnapshot` 追赶、新 Leader 当选即追加本任期 no-op 使旧任期条目得以提交 | 日志/快照边界持久化与快照导出恢复：`tests/engine_core_unit.cpp` 的 `testRaftLog`、`testMetaState`（`engine-core-unit`）；选举 no-op 与旧任期条目解锁：`testRaftLeaderAppendsNoopOnElection`、`testRaftLeaderUnlocksOldTermEntries`（同上）；故障转移：`python/tests/cluster_smoke.py`；**选举超时参数、快照触发阈值、`InstallSnapshot` 追赶尚无对应用例** |
| 节点间 TLS | 非 CA 证书无法参与复制 | `python/tests/cluster_tls_smoke.py`、`python/tests/cluster_tls_negative_smoke.py`；“同 CA 节点冒充 `node_id`”防护**已实现**（证书 SAN/CN 必须等于 `node_id`，默认强制，§5.1），但**该冒充场景尚无对应用例** |
| 容量 507 | 创建上传预检；分片/装配/副本因容量不足未达写门槛时拒绝，未提交对象不可见 | `test_crash_recovery.py::test_upload_rejected_when_demand_exceeds_capacity`；`engine-service-unit` 的分片、装配、同盘共享预算及副本容量回归；真实磁盘满载尚未演练 |
| GC / 维护 | 过期上传回收、版本保留期后清除 | `python/tests/test_gc_maintenance.py::test_stale_upload_expires_and_releases_chunks`、`::test_deleted_version_respects_retention_then_purges`；孤儿块不误删：`python/tests/cluster_smoke.py`（四节点 GC 回归） |
| 幂等 | 并发幂等键只产生一个结果 | `python/tests/test_distributed_smoke.py::test_distributed_idempotency_is_atomic_under_concurrency` |
| API/SDK 回归 | 全部通过 | `python3 -m pytest python/tests/ worker/tests/`、`ctest`（`storage-unit`） |

注：`cluster_smoke.py`、`cluster_tls_smoke.py`、`cluster_tls_negative_smoke.py` 是独立脚本
（需已编译 `build/storage-server`），不由 pytest 自动收集。

**验收口径（2026-10-11 复核）**：`RTO ≤ 15 分钟` 作为**验收目标**，须先明确故障场景、数据规模、
恢复计时起止条件，再用实测结果支撑；**回环网络上的集群用例不能证明跨机恢复指标**。MSan、
长时并发压测与跨机验证列为后续推进项，生产验收按预定标准完成对应检查后判定。

## 运行期一致性补充（2026-10-19）

### 快照文件保护与装配恢复

文件式快照在描述符落盘后必须取得根保护。保护失败会使发布或安装返回失败，不能只记录日志继续
使用一个没有回收保护的路径；没有注入 `SnapshotFileRegistry` 的嵌入式/单元测试模式明确视为
“无回收设施”，不把它误判为保护失败。启动、安装收尾和本地重试均复用同一保护判定，失败时
保持 fail-closed。装配恢复在维护循环之外的专用线程执行，生命周期由 `stop()` join；需要同步
语义的测试或停机流程显式等待恢复线程结束。

### Blob 引用索引失效

Blob 引用索引只作为 GC 候选过滤，不能替代 apply 时的主记录复核。任何改变
`package/<package>/version/` 的状态机命令（创建、发布、删除、清理及快照恢复）都使索引失效；
下一次扫描在错误信号完整的版本列表上重建。扫描失败返回数据库不可用/跳过本轮 GC，禁止把部分
列表解释为空列表或“无人引用”。

### 维护与质量门禁

`LISTEN_ADDRESS` 必须是可解析的字面 IP；`localhost` 等主机名在配置阶段拒绝。构建门禁对
`sp_core`、`storage-server` 和 `storage-unit` 统一使用 `-Wall -Wextra -Wpedantic -Wshadow
-Wconversion -Werror`；CI 另有 Web `npm test`/`npm run build`、ASan/TSan/UBSan 和 clang-tidy
作业。冲突幂等请求写入 `admin_audit_conflict`，不改写首次 `admin_audit`。

## 维护采样与装配边界（v2.53，未验证）

上传/GC/会话/修复/快照五域独立周期调度，同域保持顺序。孤儿 chunk 候选有界分页
（每轮≤512，通常256）并内存续扫，引用安全集合仍全量枚举。引擎目录/pending 指标与
HTTP tmp/磁盘指标在各自后台周期采样；`/metrics` 只读缓存与计数器，不进行目录/DB 扫描。
首次、失败或超过三倍 METRICS_REFRESH_SECONDS 的样本为未知；staging 有有效性与
sample_age_ms 指标。Raft 运行水位走独立刷新，不等待目录扫描。

Gateway 可直接注入 Fake StorageEngine，协议异常在 handle 统一映射 Response；认证后端
接口的异常契约保留。EngineComponents 通过工厂注入 ChunkStore/MetaState/Placement，
不改变 StorageEngine 方法签名，也不把协作实现改成虚接口。后台指标可在测试装配时关闭，
避免争抢确定性扫描故障注入；这是测试装配开关，没有对应生产环境变量。

## 变更记录

| 日期 | 版本 | 内容 |
|---|---|---|
| 2026-10-24 | v2.65 | **质量工作流四项工程加固（评审方案 A→B→C→D+E）**。A（list 鉴权提升）：`workflowRequest` 把 quality.review/annotation.edit 两次角色判定提升为每请求一次（`WorkflowActorContext` 内联），认领人权限按请求记忆化；新增指标 `sp_workflow_actor_checks_total`，回归断言 list 判定次数为常数（≤4）。B（路由→权限显式声明）：`Route` 增末位字段 `m_strRequiredPermission`（缺省 data.manage；`engine` 哨兵=引擎逐操作判定），handlers.cpp 注册处显式声明 35 条（admin/engine/conversions/annotation 族），网关删除路径子串猜测、仅保留两条按**精确路由名**的请求体特判（QC 转换器/领取用途）；文本契约测试 `test_route_permissions.py` 校验每条 /v1/ 写路由的声明与家族规则一致。C（质检配置记录化）：`quality/config/v1`（enable 幂等补写缺省=旧硬编码，提交时解析、缺失 fail-closed），`POST /v1/admin/quality/config` 按字段合并更新（qc_config_version 仅允许 Worker 已实现集合），任务参数回归锁定。D+E（证据与引用生命周期）：冻结主记录只存 `files_index` 摘要索引，正文独立键 `training/snapshot-evidence/`；export 按摘要逐文件校验后交付（缺失/不符 409 snapshot_evidence_unavailable/inconsistent）；pin 改 `referenced_by` 引用集合（旧布尔形态保守永不释放），withdraw 记 `withdrawn_at_ms`，新增 `snapshot-purge`（管理员，停用+保留期门控，保留期入配置缺省 30 天）删除主记录与证据键并释放归零 pin；`training/split|source-split` 永不释放（防评估泄漏不变量）。证据上限（单文件/合计）入配置，请求侧与 apply 侧同源复检。回归：`test_quality_workflow.py` 新增 2 用例（配置驱动任务参数/purge 全生命周期/上限 413）并适配 export 新形状；ctest 30/30。**未做**：在线 export 的证据重建路径（purge 与证据同生共死后仅剩损坏兜底场景，离线 export-training 已具确定性重建）；purge 的 Web/CLI 入口；`sp_training_evidence_bytes_total` 指标。 |
| 2026-10-24 | v2.64 | **标注预览索引按集读取**：新增两个只读端点 `GET …/annotation/preview`（轻量摘要，去掉每集 `frame_timestamps_us`）与 `GET …/annotation/episodes/{episode}/preview`（单集完整元数据）。引擎复用既有 `previews/index.json` Blob 与工作区 `source_version` 校验，不改变索引格式、生成流程或存储布局；HTTP 层只做协议翻译。前端工作台先取摘要，切集时只请求当前集；旧服务端缺端点时回退整包 Blob。回归：`tests/api_gateway_unit.cpp` 路由表、`python/tests/test_annotation_smoke.py` 摘要/单集/越界与版本不匹配、`web/test_client.mjs` 路径编码与 404 回退、`smoke_batch5_a11y.mjs` 相机焦点；C++ 全量 ctest 30/30，Python 标注冒烟 3 passed，Web `npm test` 25/25。 |
| 2026-10-24 | v2.63 | **日志实现切换到 log4cplus 3.0.0**（`third_party/log4cplus`，静态构建）：`src/common/log.cpp` 由自研 `FILE*` 写 JSON 行改为 log4cplus `Logger` + `FileAppender`/`ConsoleAppender` + 自定义 JSON Layout。**对外契约不变**：每行一个 JSON 对象、字段 `ts`/`level`/`event` + 业务字段，级别名为小写，环境变量 `LOG_PATH` / `AUDIT_LOG_PATH` / `LOG_LEVEL` 语义不变，日志文件仍追加打开（重配置与重启都不截断）。级别过滤与 Appender 生命周期交给 log4cplus；审计走独立 logger（`additivity=false`、级别 `ALL`），因此不受 `LOG_LEVEL` 过滤；打开失败告警后回退 stderr（与旧实现一致）。`CMakeLists.txt` 用 `add_subdirectory(... EXCLUDE_FROM_ALL)` 接入（自带测试/logging server 关闭，其 `install()` 不进入本仓库安装目标），并补齐上游 `threadpool` 子模块——树内副本原先缺它，`src/global-init.cxx` 无条件包含 `ThreadPool.h`，因此副本根本无法编译；`third_party/VERSION` 的 `referenced` 改为 `yes`。回归：新增 `tests/log_unit.cpp`（ctest 目标 `log-unit`），覆盖 JSON 字段与级别名、递归脱敏、级别过滤、审计分流、追加打开、重配置与 stderr 回退。**范围边界**：离线引导审计文件 `bootstrap-audit.jsonl` 是独立 schema 的审计产物（非日志框架），Python SDK/Worker/`sp_admin` 使用语言自带 logging，均不在本次替换内。 |
| 2026-10-23 | v2.62 | 新增 cv=7 权限集合、单集标注提交原子入队、人工四种去向、返工复检与历史、训练证据、固定清单和引用保护。Gateway 保持领域接口翻译，状态变化在 Raft apply 内确定性提交。规则准确性、训练执行和跨机现场验收不由本机流程回归替代。详见 [流程契约](annotation-quality-delivery-workflow.md)。 |
| 2026-10-23 | v2.61 | **转换任务界面刷新**：Web 直接合并创建响应，不依赖随机任务 ID 是否位于首页；自动轮询不重叠、不因慢于 3 秒而永久作废；手动/自动刷新跟踪首页外活跃任务，后台用独立游标逐页发现任务并去重。创建后立即 GET 当前状态，避免幂等 POST 重放的旧排队状态误导用户；顶部当前任务与列表同步展示状态、进度、结果和错误。新增中文状态、最近刷新时间、成功结果入口与可展开失败详情，50% 正确标记转换阶段，取消中/已取消明确显示且不会自动重跑。终态任务支持显式重新转换，沿用原输入与参数并分配新幂等键，同一页面会话重复点击旧任务复用该键。回归入口：`cd web && npm test && npm run build && npm run test:conversions:browser`；浏览器使用真实 Chromium + API 契约桩，不执行真实 Worker。只涉及前端及说明文档，不改变 HTTP/引擎/Worker 协议；本机界面验证不能替代现场 HDF5 转换与部署验收。 |
| 2026-10-22 | v2.60 | **全量复评修复**：①派生 Blob 携带按同项目实际 PUBLISHED 输入版本清单授权，支持 A→B→C，发布 apply 再检查，首次归属不变；新增 `publish_version_v3` 固定 cv=6，旧 v1/v2 重放规则保持原样，全 voter/learner 门控及成员准入跟随持久化协议水位。②浏览器目录下载取得最终句柄后核对内容、请求排他写锁、关闭前复核文件身份/修改时刻，失败只 abort，保留目标路径；浏览器 API 无法保证与系统外部程序写入之间的原子不覆盖，须使用专用下载目录。③新建包的发布响应丢失后，按实际 PUBLISHED 状态及完整清单一致性恢复。④QC 从已验证相对时间轴推导时长，末帧非有限值输出 episode REJECT；R03/R04 按臂覆盖范围判定。⑤演练上传依据实际会话状态与已存分片恢复，避免重发分片到 COMPLETE 会话。代码、边界回归与契约同步；本机验证：RPC ON 串行 CTest 29/29、Python/Worker 742 通过/3 跳过/0 失败（745 用例）、Web 23/23 与构建、真实 Chromium 传输冒烟均 exit 0，C++ 无警告；详见复评修复验证记录。 |
| 2026-10-22 | v2.59 | **ReadIndex 新鲜性屏障（全量复评 2026-10-22 第1项）**。根因：合并复制应答时按本机 `nowMs()` 写 `m_mapLastAckMs`，ReadIndex 只要求该时刻不早于读取起点；但应答在**读取开始前**就已经在对端产生，发送线程合并前的本地调度延迟不受 100ms RPC 截止约束，合并时刻于是晚于读取起点并被误当成本次读取的多数派确认。修复：派发复制作业时（持 `m_mtxRaft`）单调分配序号，随作业带到合并端写入 `m_mapLastAckSeq`；ReadIndex 在进入 quorum 轮前捕获"当前作业序号"作为屏障，只统计**序号严格大于屏障**的应答（即请求确实在读取开始后才派发），并把生效成员配置 `conf_index` 一并绑定到本次读取（配置变更即拒绝本次读取、由调用方重试）。`check-quorum` 仍按 `m_mapLastAckMs` 的墙钟窗口判定，两者口径分离。回归：`testRaftReadIndexRejectsStalePreReadAck`（受控传输挂起读取开始前派发的应答，读取期间新派发全部无应答，读取必须失败）、`testRaftReadIndexRejectsStaleClusterAck`（进程内三节点真实 RaftNode：旧 `term=1` Leader 的应答合并前滞留，`node-2/3` 选出 `term=2` Leader 并提交 `value=1`，旧 Leader 必须拒读且状态仍为 `value=0`）。判据：`engine-raft_core-unit` 162 项检查、0 失败，零警告构建。未做：真实网络/HTTP 跨机演练。 |
| 2026-10-22 | v2.58 | **本机加固与验证**：Placement 新增游标提交后及旧副本退休后确认前两个注入点，覆盖换任、原根重启、128 块最终副本与读回；故障注入全量 14 通过、0 跳过。演练发现并修复落后候选人的高任期拒票仍续期、阻止较新节点竞选的 Raft 活性缺陷，旧实现永久回归稳定失败 2 条断言；不放宽日志新旧、quorum 或 readiness。另固定 propose 身份测试的目标 RPC 交错。QC 默认改为合成 HDF5 并实际执行真实 Worker 整链；补 legacy/可续装配容量 507 与不可见性回归；新增三节点 mTLS 同 CA 换证、双 CA 过渡、旧 CA 拒绝与恢复演练。生产与覆盖率 CTest 均 29/29；覆盖率按 A/B 分开重测。命令、完整结果及失败轮次限制见 本机验证记录 与 [覆盖率第四轮](release-acceptance.md#第四轮placementrepair-合入后的重测2026-10-22)。以上均为 b3bbdc9 后的工作区修改与本机证据；跨机、目标部署、混合版本与真实 CI 验收仍未完成。 |
| 2026-10-21 | v2.57 | **learner 升票等待分类修复**：管理队列将 `membership_learner_not_caught_up` 归为尚未提交的可重试等待，保留 pending 并退避、不越序，不再持久化成永久 blocked。Raft 追平判据、readiness、cv≤4 多数派与 cv≥5 全 voter/learner 门控均不放宽。新增确定性队列回归覆盖未追平、重复消费、重启与后续条目隔离。验证：零警告构建，串行 ctest 29/29；指定 build-grpc/storage-server 并显式配置运维动态库路径后，Python/Worker 全量 676 项中 666 通过、10 跳过、0 失败（7 项缺 pandas，其余为构建/部署条件）；三到四节点回归独立及全量各通过一次，覆盖 128 块迁移、每块恰有三份在线文件、摘要和逐节点读回。首次独立复跑在上传阶段遇 503，首次跨套件并发验证触发容量测试波动，均不作为通过证据；上述全量结果来自修正环境及分开运行后的最终验证。旧 blocked 诊断仍须停机确认归档并换新操作 ID；跨机与混跑现场未验收。 |
| 2026-10-21 | v2.56 | **修复成功后的检查点收尾（工作区，未编译、未测试）**：SUCCEEDED 已持久化但检查点尚未删除时，维护循环核对任务身份、完成偏移与本地块 SHA 后幂等清理；仅有残留文件时才进入校验路径。永久三节点回归补“成功任务重启后清理残留”；Placement 接收端回归补缺失标记、记录代际冲突、重复退休与保留更新代际文件。读探针停止超时会中止采样，写吞吐不计停止等待，baseline 成功/失败计数分列。审核队列翻页替换游标历史，补刷新后返回页面的行为回归。所有新增回归及采集均未执行。 |
| 2026-10-21 | v2.55 | **P1-5 取证脚本并发窗口修正（工作区，未重新压测）**：`bench_write_path.py --read-probe` 现在保存探针线程句柄，在纯读基线切换到写负载、以及负载结束时显式设置停止事件并有界 `join`，避免请求尚未退出时两个采样窗口重叠。本次未重新采集数据；v2.52 的锁等待数值仍是此前记录，不能用本次静态修正替代新的压测证据。 |
| 2026-10-21 | v2.54 | **Placement 退休判据收口（工作区，未编译、未测试）**：`DeleteChunkRequest.placement_epoch` 的本地接收路径改用 `ChunkStore::retireChunkGeneration`，在同一块锁内复核退休授权、文件代际标记与 committed 记录；`DELETED`、`ALREADY_ABSENT`、`NEWER_PRESERVED` 均作为“旧在线副本已确认不再保留”回报，`RETRY`/未知结果保留任务。兼容的 `DeleteChunkResponse.ok` 只表达确认语义，不改变既有 GC 的 `RetireChunkGeneration` 枚举协议。具体实现与限制见本节 Placement 说明；本轮仍未做构建、单测或三到四节点演练。 |
| 2026-10-21 | v2.53 | **工作区整改，未编译、未测试**：P1-4 手动 Placement epoch/逐块 CAS/专用退休与成员互锁；P1-8 修复扫描接入租约代次、分段检查点、补报与停机 CLI；cv=5 全 voter/learner 门控与不可原地降级；P1-13 五域维护、候选分页、引擎与 HTTP 指标后台缓存；P1-11/P2-5 Gateway 响应收口和组件工厂注入。回归代码与契约同时写入；所有性能、故障、兼容与上线验收仍待执行。具体范围见 §6.3、维护采样说明和本轮整改 §8.5。 |
| 2026-10-21 | v2.52 | **P1-5 评估：MetaState 单全局锁不是瓶颈（证伪）**。为量化 `MetaState::Impl::m_mtx` 争用，36 处持锁点统一改为 `MetastateMutexLock`（**只记录等待时间，持锁区与旧实现逐字一致**），新增直方图 `sp_metastate_mutex_wait_seconds`；压测脚本新增 `--read-probe N`（每档位先跑纯读基线，再与写并发压 1 KiB Range 读）与该指标的 mean/sum/count 汇总。实测（3 节点本机，2026-10-21）：C1 5.0 ops/s 时读探针 p99 47→62 ms、C4 8.3 ops/s 时 48→68 ms；C64 过载档读 p99 866–1084 ms（伴随 503 与 term 波动）——但 **MetaState 锁等待 mean 0.002–0.004 ms**（各轮 1.6–6.3 万次锁获取），读路径争用不来自这把锁。结论：**不实施分片锁/读写锁**，保留指标与触发条件（wait mean >1 ms 或 p99 >10 ms 时重新评估）。附带观测：64 写并发在本机单机三节点上处于/超过容量上限，20 s 单档内偶发 `sp_raft_term` 1→3 或 `apply_lag` 抬升（C1/C4/C16 稳定，与 MetaState 锁无关）——按已知边界登记，不据此宣称"任何并发下均不选举"。 |
| 2026-10-21 | v2.51 | **异步快照发送按 learner 并行（P1-6）**。快照发送从"单工作线程串行消费"改为 **dispatcher + 每 peer 一个发送线程**：dispatcher 只负责出队、回收已结束的发送线程；发送线程各自执行 `installSnapshot`/format:3 分块流，并在锁内合并结果。同一 peer 的并发仍由 `m_setSnapshotInFlight` 去重（入队前检查），发送线程数有界（≤ 投票成员 + 驱逐目标数）；新增 gauge `sp_raft_snapshot_send_active`。停机语义不变：先停 dispatcher，再统一 join 在途发送线程（各自受 transport 60s 截止约束）。判别性用例 `tests/engine_raft_snapshot_unit.cpp::testRaftSnapshotMultiplePeersSendInParallel`：受控传输只阻塞 node-2 的快照，断言 node-3 在 node-2 阻塞期间完成安装、仅 node-2 在途、解阻塞后完成；把发送临时改回串行后该用例 2 项断言失败（实测），恢复并行后通过。计划原验收的"双 learner 注入 200ms 延迟、送达时间 ≈2×T→≈T"因本机非 root 不能用 `tc netem`，改用确定性并发用例证明（不依赖延迟数值，判别性更强）。 |
| 2026-10-21 | v2.50 | **P1-12 冷块读放大与装配内存实测（评估结论）**。① 冷块首读：256 MiB 块 + 1 KiB Range，逐出页缓存并重启进程后首读 p50 **195.9 ms** / max 216.4 ms（5 轮），同进程第二次读 1.36–2.05 ms；机制为 `readObjectCached` 首次访问每块都会 `openVerifiedResult` 对**整块**做 SHA-256（进程内已校验缓存命中后才免除），1 KiB 请求实际读取 256 MiB（字节放大 262,144×）。② 装配内存：4 路 1 GiB 并发上传（64 MiB 分片）时服务端 RSS 峰值 **1,339.6 MiB**（基线 20.8 MiB，增量 1,318.7 MiB；18.46 s 完成、无错误），与评审推断 ~1.6 GB **同量级**（实测约低 18%）。结论：**冷块分段校验立项**（独立设计：per-segment hash 索引/块格式演进，冷首读只校验命中段，scrub 仍校验整块）与**装配背压立项**（以 `sp_upload_assembly_bytes` 限制并发在途装配字节）。取证：`scripts/measure_p1_12_chunk_paths.py --mode range|assembly`（可重复；本机普通用户用 `posix_fadvise(DONTNEED)` 逐出页缓存替代 drop_caches）。 |
| 2026-10-21 | v2.49 | **写路径解耦 步骤 3：apply 移出全局锁（P0-1）**。`applyCommitted` 不再在 `m_mtxRaft` 内做状态机施加：新增 `m_mtxApply` 串行化 apply 批次（状态机确定性要求同一时刻只有一条在施加），`m_fnApply` 与 `setLastApplied` 的 fsync 全部在锁外，只在"取条目 / 发布边界"时短暂持锁；调用方（启动重放、复制应答合并、tick、`handleAppendEntries`、`propose`、`ReadIndex`）全部改为锁外调用。`propose` 用条件变量等待自己的索引被施加（20ms 上限 `wait_for`，不自旋；1s 超时返回可重试失败，**绝不返回空结果冒充成功**），`ReadIndex` 同样等待读取边界。快照导出/安装引入静止点：`quiesceApplyLocked` 持 `m_mtxRaft` 等"在飞 apply 条目数"归零；安装递增状态机代次，跨代次的条目不再发布边界（其施加减会被恢复整体覆盖）；快照边界取 `max(lastApplied, 已落盘完成边界)`，避免"已施加、未发布"的条目进入快照内容却不在记录边界（恢复时被重复施加）。锁序：apply 内部为 `m_mtxApply → m_mtxRaft`；快照/安装**不取** `m_mtxApply`（改用原子计数做静止点），因此不存在"持 `m_mtxRaft` 等 `m_mtxApply`"的反向路径。判据与证据：ctest 29/29；故障注入 12/12（含 `raft_apply_before_last_applied`、快照安装两崩溃点、装配四点）；崩溃恢复 + 分布式冒烟 12/12；四个集群冒烟与成员变更冒烟全 PASS；64 并发压测 `sp_raft_term` 增量 0（改前 1→3）、`sp_raft_apply_lag` 峰值 2；C64 仍有 `503 database_unavailable`（append fsync 串行化下的 300ms 提交窗口，属步骤 4 组提交范围）。 |
| 2026-10-21 | v2.48 | **写路径解耦 步骤 2：复制并行化 + 多数派早返回（P0-1）**。日志复制从"逐 peer 串行同步 RPC，全部应答后合并"改为：每个 peer 一个常驻发送线程（惰性创建），锁外发 `AppendEntries`、锁内**逐条**校验任期/领导代际/身份后合并；调用方不再等待"自己那一轮"的应答——`propose` 等提交边界（`m_u64CommitIndexPublished`）越过自己的索引，`ReadIndex` 等"读取屏障之后**派发**的多数派有效应答"（v2.48 当时按 `mapLastAckMs` 时间戳计数、任何一轮的应答都算数；该口径已被 v2.59 判定为不充分：合并时刻不能证明请求在读取开始后发出）。合并规则：成功按单调 `max` 更新 `matchIndex/nextIndex`（迟到应答不回退进度），冲突回退按方向单调（低于 prev 的提示只降不升、压缩区前进提示只升不降），因此并发轮次与迟到应答都不会造成复制停滞或反复。每个 peer 的作业队列只保留最新参数（覆盖式合并）；派发按 20ms/新条目节流。副本块写入（`replicateChunk`）改为并行发起，**仍等待全部副本**——`pData` 所有权在调用方，提前返回会让在途线程读已释放缓冲；要做到"达到门槛即返回"需先把块数据交给共享所有权（P1-12 待办）。语义不变量：投票集仍取已提交配置、提交判定仍是多数派、单节点路径不变（无 peer 时不投递）、`m_bCapacityRejected` 仍只在确有容量拒绝时为真。回归：`engine-raft_core-unit::testRaftParallelReplicationEarlyQuorum`（400ms 慢 peer 下多数派早返回、慢 peer 迟到应答仍追平）、`testRaftParallelReplicationSingleNode`、`testRaftParallelReplicationRequiresMajority`、`testRaftParallelReplicationStaleReplyIgnored`；受控传输夹具改为线程安全。压测（本地 3 节点、200ms 单 peer 注入）：P99 3867ms→657ms（−83%）、吞吐 0.3→1.7 ops/s；无注入 P99 ~468ms→205ms、吞吐 2.2→5.8 ops/s。**已知边界**：16 并发下仍有代际预约竞争与副本块 RPC 截止导致的失败（P1-12/P2-2 压测条目），不在本步范围。 |
| 2026-10-21 | v2.47 | **写路径可观测性补齐（P0-2）**。新增 13 项指标：`sp_raft_replicate_duration_seconds`/`sp_raft_replicate_failed_total`（per-peer 复制耗时与失败，`reason` 为 `unreachable`/`stale`/`rejected` 有界枚举）、`sp_raft_replica_write_duration_seconds`/`sp_raft_replica_write_failed_total`（三副本写入，`reason` 含 `capacity`）、`sp_raft_lock_hold_seconds`/`sp_raft_lock_wait_seconds`（`site` 固定为 `tick`/`propose`/`readindex`/`apply`/`snapshot`/`rpc`；RAII 统一采集，`snapshot` 只计持锁段）、`sp_raft_propose_to_commit_seconds`（`op` 取命令表算子名，基数 < 50）、`sp_raft_apply_duration_seconds`、`sp_raft_last_applied_sync_seconds`、`sp_raft_snapshot_send_queue_depth`、`sp_raft_snapshot_send_inflight`、`sp_upload_assembly_inflight`、`sp_upload_assembly_bytes`（口径为在途会话声明大小之和，是内存占用上界而非 RSS）。**刷新频率变更**：term/commit/applied/apply_lag/role/staging 从维护循环（`EXPIRE_SWEEP_SECONDS`，默认 300s）移到独立的只读刷新循环（新增 `METRICS_REFRESH_SECONDS`，默认 5s，范围 1–300），否则告警的 `for:` 窗口没有意义。`Metrics` 增补 `incrementLabeled`（带标签计数器，标签基数约束与直方图相同）；其余沿用既有 API。告警新增 `RaftApplyLagGrowing`（`deriv(apply_lag[10m])>0 and apply_lag>100`）、`RaftReplicationSlowPeer`（per-peer P99>500ms）、`RaftLockContended`（per-site 等待 P99>100ms）。契约文档：`docs/distributed-operations.md` 指标表与配置表已同步。**未做**：P0-1 的写路径改造本身（本条目只补观测，不改复制/apply 的并发形态）。验收：`storage-unit`、`api-gateway-unit`、`python/tests/test_integration_smoke.py` 与单节点 `/metrics` 断言。 |
| 2026-10-21 | v2.46 | **文档一致性校正**（P0-A）。消除 §5/§6.3/§11 与同文档变更记录 v2.40–v2.45 的自相矛盾。① §5 `ControlService`：删“成员变更与任务租约均不存在”，改为“成员变更经 Raft 配置变更落地，修复任务租约在 RepairService”；证据：`python/sp_admin/cluster.py` 提供 status/set/add-learner/promote/remove，`src/engine/rpc.cpp:1535` `builder.RegisterService(m_upRepair.get())`。② §5 `RepairService`：删“服务端未注册，属目标（未实现）”，改为“已注册，三方法已实现并挂载”；证据：`src/engine/rpc.cpp:1379-1470` 实现，`command.h:186-187` cv=3，`engine_apply.cpp:570-678` 持久化租约+fencing。③ §5 服务端校验：成员身份以已提交 Raft 配置为权威来源，静态 `CLUSTER_NODES` 仅兜底；证据：`rpc.cpp:1474-1497` `rpcHeaderNodeAccepted` 优先调 `onIsMember`。④ §6.3 目标：由“未实现”改为“部分实现”——任务租约/幂等重试已落地，断点续传/自动调度器/`sp-admin repair` 未实现；证据：`engine_rpc_backend.cpp:551-629` 后端闭环，无生产调用方。⑤ §6.3 现状：补充本地扫描路径与 RepairService 租约机制的关系；证据：`engine_maintenance.cpp:1819-1900` 无 `claim_repair_task` 调用。⑥ §11 修复为本地扫描：删“无修复任务租约”“没有持久化的修复任务”，改为“有持久化任务与租约，但缺闭环”；证据同②。本次只改文档，未跑测试。 |
| 2026-10-20 | v2.45 | **Raft 成员变更：有界驱逐窗口（设计 §4.8/Q6）**（分支 `feature/w-evict`）。根因：配置提交后 Leader 从 `m_vPeers` 移除被移除者，不再向它发送任何 AppendEntries，它永远学不到自己已被移除（仍按投票成员计票/竞选，集群侧「幽灵成员」）。实现：提交含「移除投票成员」的配置后，Leader 记录待送达集合（节点 → `conf_index` + 到期时刻），窗口内继续发送至少包含该配置条目的 AppendEntries；收到成功应答且 `matchIndex >= conf_index` 即移出并计 `sp_raft_eviction_window_delivered_total`，到期未送达则移出并计 `sp_raft_eviction_window_expired_total`，日志 `engine.raft_eviction_window_delivered` / `engine.raft_eviction_window_expired` 区分送达与放弃。窗口默认 **30 s**，运行期配置 `SP_RAFT_EVICTION_WINDOW_MS`（100 ms–1 h，非法值回落默认并告警）。**语义不变**：投票集仍是已提交配置，被移除者的应答不进入 quorum/ReadIndex/check-quorum，也不因它更高 term 退位；未发生移除时复制路径与原实现一致。回归：`storage-unit::testRaftEvictionWindow`（a 窗口内向被移除节点发送携带配置条目的 AppendEntries；b ACK 后停止发送且 delivered +1；c 丢弃应答至到期 expired +1 且其余两个投票节点复制正常）。判别性：把收尾复制整段禁用后 a/b 失败、恢复后全绿。 |
| 2026-10-20 | v2.44 | **复制层：压缩区回退导致「发快照 → 过期 ACK → 改发日志」循环**（分支 `feature/w-a1fix`）。根因三处：①`RaftNode::handleAppendEntries` 对 `prevLogIndex < snapshotIndex`（落在本端已压缩的日志区）回 `conflict_index = prevLogIndex`，Leader 的 `conflict_term=0` 兼容回退 `min(prev, hint)` 只能原地不动；②Leader 于是只能重发自己较旧的快照，Follower 已越过该边界只回过期成功 ACK，`nextIndex` 被抬到 `snapshotIndex+1` 仍在压缩区，改发日志又在同一 prev 上失败——每轮最多 +1，`applied` 停在快照边界；③快照工作线程对安装应答直接赋值 `nextIndex/matchIndex`，在途快照的迟到/过期确认会把已确认复制进度回拉。修复：压缩区回 `lastIndex+1` 作为前进提示、Leader 兼容回退在提示大于 prev 时前进、安装应答对 next/match 取 max。回归：`storage-unit::testRaftReplicationAdvancesPastFollowerSnapshotBoundary`（进程内回环：Leader 快照 10/日志 1..50，Follower 本地快照 15；撤销任一改动后 `nextIndex` 卡在 11、快照重发 25 次、Follower applied 停在 15）；A5 `test_failpoint_membership_install_conf_before_restore` 恢复「重启后读到全部安装前对象」断言（成员变更后按 `distributed-operations` 的运维步骤同步 `CLUSTER_NODES` 再重启，使读屏障 RPC 不被静态鉴权表拒绝，断言只测复制/安装语义）。 |
| 2026-10-19 | v2.43 | **P3-1 W5 运维入口**：新增 `storage-server bootstrap-cluster-membership --voters --learners` 与 `sp-admin cluster status/set`（离线入队；入队成功 ≠ 已生效，须重启节点由 Leader 经 Raft 提交后用 `cluster status` 复查）。队列消费器把成员变更当作 Raft 配置操作：committed 配置与目标一致才删除队列项；在途/非 Leader/cv 门控按可重试保留，业务拒绝落 blocked 诊断。**未做**：被移除节点的 RPC 身份先于任期（A9）、有界驱逐窗口、三节点变更 smoke/故障注入（A1/A2/A8），不得宣称节点替换流程已验证。回归：`test_cluster_membership_admin.py`。 |
| 2026-10-19 | v2.42 | **P3-1 W3/W4 单步成员变更**：新 `raft_conf` 日志条目（追加即生效、一次只允许一条在途、截断回滚、提交后持久化 `conf_state`）；learner 只复制不计 quorum，promote/remove 与移除自身后退位；`kCurrentCommandVersion` 升为 4，`changeMembership` 要求全体 voters 已上报 cv≥4；readiness 与写入口对非投票节点返回 `node_not_member`。启动时按日志尾部未提交配置恢复 active 配置；安装快照时同步切换 active/committed。**未做**：`sp-admin cluster` 组/在线管理入口（W5），被移除节点的有界驱逐窗口与 RPC 身份先于任期。回归：`testRaftMembershipChange`、`testEngineMembershipChangeReporting`。 |
| 2026-10-19 | v2.41 | **P3-1 W2 快照携带成员配置**：format:3 快照描述符与安装标记新增 `conf`（voters/learners/conf_index/committed_index）；分块安装请求每块重复携带并在会话身份中校验；旧 JSON 快照正文以顶层 `membership_conf` 携带（MetaState 恢复忽略额外键）。安装/崩溃重入在恢复成功后采纳 conf；已变更节点拒绝缺 conf 的旧快照（A6）；`rebuild-snapshot` 携带 conf，`conf_index` 越过重建边界时拒绝（A18）。**未做**：成员变更命令本身（W3–W5），投票集运行期仍不可变。回归：`testMembershipSnapshotCarriesConf`、`test_rebuild_snapshot.py` 的 membership_conf 断言。 |
| 2026-10-19 | v2.40 | **P3-3 RepairService 实施**：`src/engine/rpc.cpp` 注册 `RepairService`（`ExchangeDigest`/`ClaimRepairTask`/`ReportRepairProgress`），`DistributedEngine` 实现三个 RPC。摘要交换只读（存在性/长度/内容寻址摘要），任务状态复用 `tasks` CF 的 `task/repair/<chunk>/<generation>`，经 cv=3 的 `claim_repair_task`/`report_repair_task` 由 Raft apply 推进：租约 60s、到期可接管、迟到回报被 fencing、重复 DONE 幂等、连续失败 3 次转 `FAILED`（不删除任何副本）。`TaskRecord` 增 `source_node`/`attempts`/`last_error`（旧记录缺字段按默认值解码）；proto `RepairTaskResponse`/`RepairProgressResponse` 只增字段。**P3-1 W1 成员读路径**：`raft/conf_state` 首次启动由 `CLUSTER_NODES` 播种（`conf_index=0`），之后 `Membership` 上报持久化 voters/learners，`sp_membership_conf_index`/`committed_conf_index`/`drift` 指标与 `inspect-state` 的 `membership` 分项（`source`/`drift`/`downgrade_blocked`）生效；`CLUSTER_NODES` 与 conf 不一致只报漂移与退出码 2，投票仍按配置（行为不变）。**未做**：成员变更命令/learner promote/被移除节点拒服务（W3–W5），RepairService 自动调度器。回归：`testRepairTaskApply`、`testRepairServiceRpcRoundTrip`、`testRaftConfStateSeedAndDrift`。 |
| 2026-10-15 | 文档口径修订 | 统一离线管理队列、在线管理接口、v2/v3 快照与幂等回收说明；补齐 v2.15–v2.23 的实施登记（批次四 §10 注记原先登记为"暂缓"），并把"投票成员永久缺席阻塞队列"由已知未解决问题改记为已关闭（`4589611`）。本次口径修订与登记只改文档，未随本轮重新运行测试；所引测试结论来自各实施分支及其后的独立验证。 |
| 2026-10-16 | v2.29 | **批次 5：HTTP/API 审计四条**（分支 `feature/b5b-k-http-audit`，合并 8e821d6）。补溢写容量预约用例（1 GiB > 800 MiB 预算 → 507 且不留 `body-*.tmp`；并发预约只放行一个；清理只删严格命名普通文件）；停止/宽限/fd 复用用例 + **TSan 判别**（去掉注册表锁即报 `data race in shutdownIdleConnections`）；TLS 错误队列与禁重协商的直接用例（**本机 OpenSSL 3.0.13 上撤销实现无行为差异，已用最小 C 程序确认队列语义后排除了误判**）；**服务端补 `lease_remaining_ms`**（`src/api/gateway.cpp` 的 `attachLeaseRemaining`，未动引擎），并跨层核对 Web 已走「服务端剩余」分支（`bExact=true`）。契约见 `api.md`（e29b82c）。 |
| 2026-10-19 | v2.40 | **Raft 成员变更（配置变更）落地**：投票成员持久化在 `raft/conf_state`（`{schema, voters, learners, conf_index, committed_index, change_id}`），`raft_conf_change` 经日志复制，**一次只允许一条未完成变更**；加入走「非投票加入 → 追平 → promote」；**配置随快照携带**（描述符 conf 字段，三条安装路径同批落盘）；被移除节点在 **RPC 身份层**被拒且**不因更高 term 退位**（身份判定先于任期比较，避免被移除节点用自增 term 逼退在位 Leader）。运维入口 `sp-admin cluster`（status / set 及入队语义）；`Membership` RPC 按已提交配置上报角色。**边界**：只改投票集、**不改 Placement**（扩容/迁移/`placement_epoch` 仍未提供）；复合变更（一次多台）与驱逐窗口未做；**不可原地降级**。同期落地：`sp-admin backup/restore` 停机备份恢复 CLI（见 docs/backup-restore-procedure.md）、`RepairService` 注册并接线。设计与验收矩阵见 `docs/superpowers/specs/2026-10-17-raft-membership-change-design.md`。 |
| 2026-10-17 | v2.39 | **HTTP 早拒答后的 RST 丢响应修复**（分支 `feature/x-rst`，合并 c3d7690）。服务端在读正文之前就拒答（401/403/429）时，原先写完响应即 close，而客户端仍在写正文 → 内核回 **RST** → **响应在客户端侧丢失**（表现为 ConnectionResetError，尽管服务端确实返回了 401）。修复：`Transport::drainBeforeClose` —— 明文连接先 `shutdown(SHUT_WR)` 半关写（发 FIN），再在**有界**（≤64 KiB、≤2 s）内 poll 排空剩余正文，然后 close；**不设 `SO_LINGER=0`**；关停路径的 `SHUT_RDWR` 保持原样；fd 仍只在注册表锁内 close（排空在锁外且期间保持登记，无 ABA）。取证：100 轮原始 socket 分批写 48 KiB 正文，**修复前写正文被中断 100/100、响应未完整收到 21/100；修复后 0/100、0/100**；既有 `test_admin_authorization_gate` 由 9/10 提升为 10/10。**头部阶段与 TLS 已由本分支补齐**（同分支后续改动，未随 c3d7690 合并）：(1) 431 与头解析失败（请求行/头语法错误、`Content-Length` 非法、414）这两条头部阶段早退改为**无条件**调用统一入口 `drainBeforeEarlyClose()`（`src/http/server.cpp`）；(2) `TlsTransport::drainBeforeClose` 不再为空实现：先 `SSL_shutdown` 发 close_notify（非阻塞 fd + poll 绝对截止续做 WANT_READ/WANT_WRITE），`SSL_SENT_SHUTDOWN` 置位后继续 `SSL_read` 在 ≤64 KiB / ≤2 s 内丢弃应用数据，失败只记日志不抛；析构在 close_notify 已发出时不再二次 `SSL_shutdown`（否则会转去等对端 close_notify，在阻塞 fd 上等到 `SO_RCVTIMEO`，把有界收尾变成无界等待）。同一族修法此前在 `feature/p-httptail`（`a93a314`）实现过、仍未合入（`git merge-base --is-ancestor a93a314 HEAD` 为否），本分支按同一语义另行实现，不是 cherry-pick。**取证范围**：上面的 30 轮字节级取证只覆盖**明文 + 早拒答（正文阶段）**这条入口；头部阶段与 TLS 两条入口本轮实施后**未重新运行**该取证脚本，故不为其引用复现率数字。剩余边界与 Slowloris 取舍（头部阶段无条件排空每连接最长 2 s；CORS 预检与"未写出响应"的路径不排空）见 `docs/distributed-operations.md`（§8 早拒答的收尾）。 |
| 2026-10-16 | v2.38 | **批次 4 §5.9.4 遗留：`adminop/` 按日志压缩边界回收、`admin_audit/` 按显式保留期回收**（合并 1059cc4）。`adminop/` 记录新增 `apply_index`，**仅当 `apply_index + 64 ≤ 快照 lastIncludedIndex`** 才回收——论证：重放区间只有 `(snapshotIndex, lastApplied]`、落后节点改发 `InstallSnapshot`，故越界条目不可能再进 apply；**时间不参与判定**（停机队列可任意长后重试同键）。`admin_audit/` 用 `ADMIN_AUDIT_RETENTION_DAYS`（默认 0=不回收）；删除留痕写独立族 `admin_reclaim/<kind>/<apply_index>`（不与被回收族递归、按索引定位故重放幂等）。有界批（≤nLimit 删、≤4×nLimit 续扫）。**默认关闭的运维闸门 `ADMIN_RETENTION_ENABLED=1`**：两条回收 op 是 cv=3 而旧二进制同样上报 cv=3，提交侧门控分辨不出，滚动升级期间提交会让未升级节点 fail-stop——必须全量升级后再显式打开。指标含 eligible/失败计数与审计保留天数，查询失败输出 NaN。 |
| 2026-10-16 | v2.37 | **批次 4 R05：批量撤销按 Raft 顺序裁决（`credential_order_v1`）**（分支 `feature/b4-r05-order`+`-entry`，合并 56141bc）。令牌记录加 `issued_index`、会话记录加 `created_index`（由 apply 的 `u64Index` 在**所有创建路径**填入），项目令牌与用户会话水位加 `revoked_through_index`（max 单调）；**任一凭据索引不大于对应非零水位即拒绝**；撤销只写水位（O(1)，不扫全表）。幂等签发**不刷新**旧索引；禁用用户同批推进会话水位、**重启用不复活**会话；`issued_at`/`created_at` 只用于展示/TTL/审计，**不再定义因果顺序**（修「签发时间 2000、撤销 apply 时间 1000 却仍有效」）。新标记 `feature/credential_order_v1` + `enable_credential_order_v1`（cv=3），并接进在线管理 API（`POST /v1/admin/features/credential-order-v1`、`GET` 带**脱敏影响计数**）、`bootstrap-enable-credential-order-v1` 与 `sp-admin feature enable-credential-order-v1`。legacy 迁移：缺索引按 0 处理，范围**已有旧墙钟水位时保守拒绝**该范围内的 legacy 凭据（要求重新登录/签发），无旧水位时可用但被下次顺序撤销覆盖。启用后禁止旧版原地降级。 |
| 2026-10-16 | v2.36 | **批次 4 R10：v3 历史快照文件的在线回收**（分支 `feature/b4-r10-snapshot`，合并 09ffa87）。`SnapshotFileRegistry` 增加**根持有**（当前持久化描述符）、锁外回收队列与指数退避：换代时先持久化新描述符再 `protectRoot` 新路径、旧根 `release(true)` 转待删除，**引用归零且无根保护**才入队；`drainReclaimQueue` 锁内只标记 `draining`、**锁外** `fs::remove`、再锁内记账，失败保留记账并退避 `min(50ms×2^(n-1),5s)`；保留集合 = 当前描述符 + pending 安装 + 在途分块发送那一代 + 未发布导出。Raft 侧 5 个锁外驱动点（发布后 unlock、安装释放锁后、重试安装释放锁后、释放 staging、tick 取锁前）。效果：连续多代快照**运行中即收敛**，不依赖重启；不再出现「三个文件都被保留」。判别性 D1–D4 覆盖根持有、迟到导出不误删、引用未归零不回收、退避。 |
| 2026-10-16 | v2.35 | **B5-6.3-07 / D4 第三波（收口）：回填分页与核对、快照携带、8 个崩溃交错、cv 混跑、不可规范化墓碑处置**（分支 `feature/b5c-gc-w3`，合并 f08f048）。回填按复制墓碑键序分页（**每页 ≤128**）、换 Leader 或重启可从头续做、同值 CAS 保留 `deleted_at_ms` 与副本集合，全量扫描后由 `countChunkGcMigration` 核对**未迁移=0**（结论缓存后由 gauge 发布）。**快照携带**标记、旧墓碑与全部 pending（不升格式号、不加 CF；安装后继续回填/确认，不把历史文件当新 RPC 写入）。**8 个崩溃交错**各有确定性用例（删除批次前后、回填预读后新 put、rename 后同步前失败、副本确认后离线与迟到旧写、收齐确认后完成前 veto、完成批次后重放、同块 g1/g2 迟到完成、回填中快照导出安装）。**cv=2/3 混跑**：对端仅 cv=2 时提交侧 `cluster_version_too_old` 拒绝且不落半状态，水位=3 禁止直接降级。**不可规范化墓碑的退出路径**：新增 cv=3 `dispose_chunk_gc_tombstone`（完整值 CAS、只接受不可规范化墓碑、同批写只读记录 `chunkgc_disposed/<id>` + 删墓碑、**不动任何块文件**、重放幂等），离线盘点为 `inspect-state` 的 `chunk_gc_v2` 分项（脱敏样本），入口 `bootstrap-dispose-chunk-gc-tombstone` 与 `sp-admin gc dispose-tombstone --confirm`；**不自动清理的理由**（无代际与副本集合即无可确认的删除范围）已写入代码与用例。新增两个观测 gauge：`sp_chunk_gc_backfill_remaining_tombstones`、`sp_chunk_gc_unrepresentable_tombstones`（从未核对输出 NaN）。 |
| 2026-10-16 | v2.34 | **B5-6.3-07 / D4 第二波：RPC、逐副本物理清理、消费切换与观测**（分支 `feature/b5c-gc-w2`，合并 1b81982）。proto 新增 `ChunkService.RetireChunkGeneration`（`ChunkRetireResult`：UNKNOWN/DELETED/ALREADY_ABSENT/NEWER_PRESERVED/RETRY，RETRY 带 `not_applied/state_conflict/io_error/bad_marker`）；接收端**必须读到同 digest 的 pending、自身属于目标副本、且 `max_gc ≥ generation`** 才可删，自称 Leader 不构成授权；清理在单把块锁内 gate→判定→rename 到 trash→fsync 块目录与 trash→删旧标记→fsync 标记目录→失效校验缓存→才应答，任何 syscall/同步失败一律 RETRY；提取 `writeChunkFileLocked`/`deleteChunkLocked` 使公共入口只取一次块锁。**消费切换**：启用后旧 purge 不再认领墓碑、回收一律走 pending、`generation=0` 的副本写入被拒（无运行期旁路）。指标 `sp_chunk_gc_pending_tasks`、`sp_chunk_gc_oldest_pending_age_seconds`（全未知时刻输出 NaN）、`sp_chunk_gc_pending_unknown_time_tasks`、`sp_chunk_gc_pending_query_failures_total`（查询失败置 NaN 不报 0），`deploy/prometheus-rules.yml` 新增 4 条告警。**未做**：回填分页与 8 个崩溃交错测试（第三波）。 |
| 2026-10-16 | v2.33 | **批次 1–3 R03/R08：可恢复且有期限的上传装配**（分支 `feature/b5d-upload-assembly`，合并 309ae60）。会话状态机按 §6.1 表逐行实现（claim 原子进 ASSEMBLING 并分配 epoch 与租约、`expected_epoch` CAS 接管、对象已提交则**只补完成**、超总期限置 EXPIRED、COMPLETE 幂等、EXPIRED 不可回退）；§6.2 **迟到写入在 `put_chunk`/`put_object` 的 apply 就被挡住**（不只在 complete 比较 epoch），`merge_upload_session` 不再改 owner/epoch/装配起点/租约；§6.3 OPEN 到期裁决移入 claim/begin 的 apply（用命令 now_ms，不等维护循环、不读本机时钟），新语义由 **cv=3 的 `enable_resumable_upload_assembly`**（复制标记 `feature/resumable_upload_assembly`，缺失=未启用=历史语义）建立边界；新增 op `claim/renew/renew/complete_v3/migrate/put_chunk_v3/put_object_v3` 与 `expire_upload{force,reason}` 可选字段；SDK 新增 `SpAssemblyInProgressError`（**唯一可自动重试的 409**，30 s 截止）与可注入单调时钟的重试策略；配置 `UPLOAD_ASSEMBLY_LEASE_SECONDS`(30)/`UPLOAD_ASSEMBLY_RENEW_SECONDS`(10，夹到租约/3)。**四个崩溃注入点**（claim 后 / 部分块后 / 对象提交后 / complete 已 apply 响应丢失）在 build-fp 下各 `_exit(86)`，同根重启后有限时间接管或补完成、返回同一 Blob、重复 complete 幂等。 |
| 2026-10-16 | v2.32 | **B5-6.3-07 / D4 全量跨节点 GC 协议（第一波：持久状态 + 四条 cv=3 命令 + 保留辅助）**（分支 `feature/b5c-gc-w1`，合并 dd99a97）。新增 `chunkgc_pending/<chunk_id>/<be64 generation>` 键族（与 `chunkgc/` 同 CF、不升快照格式号；代际 8 字节大端使字典序等于数值序）、`feature/chunk_gc_v2` 标记、四字段 canonical 任务值（`schema=1`、`replica_nodes` 去重排序非空、`task_digest`=SHA-256 且不含确认进度）；四条 cv=3 命令 `enable_chunk_gc_v2`（单向幂等）/ `delete_chunks_v2`（完整记录值 CAS + 引用复核 + 墓碑与任务与 max_gc 同批）/ `backfill_chunk_gc_pending`（完整值 CAS、保留原 deleted_at_ms）/ `complete_chunk_gc_pending`（完整任务 CAS，仅四字段投影一致才清墓碑）；保留辅助函数接到四个真实清墓碑点。**未做**：RPC 与物理清理、回填分页、指标、消费行为切换（第二、三波）。 |
| 2026-10-16 | v2.31 | **B5-6.8-01 完成：`src/` 与 `tests/` 注释去掉互相冲突的评审编号**（分支 `feature/b5b-m-src-comments`，合并 2d9fd7b）。清理 **1175 处**分布在至少 6 套互不相容编号体系里的引用（评审 P#-#/B#、B123-R##/B4-R##、WP-G##、评审/评审方案 §x.y 与 N.N、裸 P#-#/R##），**只删不换、保留约束与原因**，与既有三个同主题提交一致。**代码零改动**的强判据：剥离注释与字符串内容后按 token 比对，47 个文件全部一致（`differs: []`）；189 处被改字符串均在 `check()`/等待函数的说明串位置（0 处处于比较位置）。保留 `B5-6.x-y` 条目号、`D#` 决策号、`docs/*.md` 章节引用与领域标签（H1/H2、M1/M2、`rule_ids:["R06"]`）。**未做**：把被删编号映射成 `store-design` 变更记录版本号（需逐条核对，留作可选跟进）；裸 `§x.y` 仍跨文档撞号。 |
| 2026-10-16 | v2.30 | **B5-6.1-07：D1 Manifest 路径校验接入入口 + G1 存量审计**（分支 `feature/b5b-l-d1-wiring`，合并 0dd07dc）。`setManifest` 在解析条目后、查询 Blob 引用前调用 `validateManifestPath` / `validateManifestPathSet`：单路径非法 **400 `invalid_path`**、完全重复或文件与后代前缀冲突 **422 `invalid_manifest`**、缺 `entries`/非数组/`path` 非字符串 400 `invalid_request`；拒绝不写 Manifest、不更新摘要。校验**只在入口**——读取、apply（旧日志重放）、快照恢复都不经过（判别性检查：短路入口校验后历史兼容与审计用例仍全绿）。新增离线只读子命令 `audit-manifests`（G1：须停机，脱敏计数；实测现场 `versions_with_manifest=6 / affected_versions=5 / invalid_single_paths=3 / duplicate_paths=1 / prefix_conflicts=1`，服务运行中 exit 2）。契约见 `api.md`（`invalid_path` 由「未触发」改为**已启用**）。**未做**：D1 的「全体接入节点升级后才宣告强制校验生效」只同步了契约，未做滚动升级验证。 |
| 2026-10-16 | v2.28 | **批次 5：引擎审计七条**（分支 `feature/b5b-j-engine-audit`，合并 d76cef8）。校验缓存键含**期望 SHA/长度/代际**且在哈希前后复核文件身份、不一致重试一次；**common 层按文件系统共享 `WriteBudget`**（BlobStore 与 ChunkStore 共同扣减/归还）并把容量不足收敛为稳定错误码 `kInsufficientStorage`（删除中文串匹配）；多副本损坏回退与不可达降级、装配层 422/503 映射用例；`putPart` 无等长副本的峰值内存用例；引擎层不得保留提交索引镜像的防回归；ticker fail-stop 的**真实非零退出码**与「恢复不推进失败命令」；**真实四节点**非 PG 接入不落 committed 块（`python/tests/cluster_nonpg_access_smoke.py`，需 RPC 构建）。 |
| 2026-10-16 | v2.27 | **批次 5：SDK/运维与 Web 侧收尾**（合并 790e00e / f3c9b86 / c34b4a7 / b049bfe / bd916e5）。SDK 实测**真实到期回收返回 410 `upload_expired`**（由后台扫描置态，非按 `expires_at` 判定；404 只表示键不存在），并修掉 **opt-in 重建复用已回收会话的幂等键导致文件永久卡住**的缺陷；`sp_admin` 队列/在线边界逐条核验并钉成「未登记漂移即失败」的契约。Web：`makeEventId` 退化路径改进程内计数（不得碰撞）、QC 严格三标签路径因 Worker 补写 `source_package`/`source_version` 而可达（回退扫描保留）、离开守卫与键盘编辑补真实浏览器断言、释放失败文案统一为「租约可能保留至到期」。AGENTS.md 更正为四组子命令并新增「提交主题与文档配套」。 |
| 2026-10-16 | v2.26 | **批次 5：Worker/QC 五条**（分支 `feature/b5b-c-worker`，合并 90a7ffe）。RELEASE 证据按「窗口内首次显著上升」（`n_lo+v_inc[0]`）实现并附离线金标对照入口，**按门槛 G2 不切换生产规则**（`qc_rule_version` 不变）；抽检比例 `0` 不再被当默认值（NaN/Inf/越界一律 `QcOptionError`）；Manifest 路径统一到下载根口径；严格沙箱 D7（隔离缺失即拒绝、父进程 `PR_SET_DUMPABLE=0`，**门槛 G4 未验收**）；帧边界只用完整键对、分片流式读取一轮共享（去掉 O(E×N)）。 |
| 2026-10-16 | v2.25 | **批次 5：HTTP/鉴权十条**（分支 `feature/b5b-a-auth`，合并 cc40768）。accept 资源耗尽退避与日志限频（判别性数据：无退避 3s 耗 34.5s CPU → 有退避 0.15s）；登录并发许可移到读完正文与校验之后；失败路径统一为 cv=3 `record_login_failure_v2`；旧 Token 命中指标移到认证成功之后；混合凭据分别解析（失效 Cookie 不否决有效程序会话）；媒体请求项目在认证阶段解析授权；readiness 存储判据移入 BlobStore、`sp_tmp_bytes` 覆盖 http+tmp+staging（扫描失败出 NaN 并计 `sp_tmp_bytes_collection_errors_total`）；弃用头移到最终响应整理、`annotationSubmit` 拒绝空身份；`__Host-` Cookie 前缀与同名重复拒绝（**登录路由除外**，见账号设计 D-4）。 |
| 2026-10-16 | v2.24 | **批次 5：引擎元数据与失败边界四条**（分支 `feature/b5b-b-meta`，合并 3b3f286）。标注提交在序列化前绑定草稿快照与请求修订号（请求 rev5 读到 rev4 → 409 `draft_conflict` 且不写 Blob）；租约释放解析 apply 结果（缺 `ok`/非布尔/坏 JSON/未知码 → 503）；三条 cv=3 命令 `delete_package_version` / `publish_version_v2` / `prepare_annotation_v2` 实现字段级墓碑与工作区 raw 冻结。**坏工作区必须用确定性业务码 `workspace_unreadable`**：用 `storage_failure` 会被 Raft 判为未落盘而停在同一日志无限重试，节点后续写入全部 503。 |
| 2026-10-16 | v2.23 | **P0-1 情况 D：离线 `repair-snapshot`**（提交 e9750c6 / 137e71b / 23126cb，合并 c580088）。新增 `src/engine/repairsnapshot.{h,cpp}` 与 `storage-server repair-snapshot`：**容忍重复键**地解析快照文本（restore 会整体拒绝的形态），用值重建四个键族的数值键（`object/<id>/chunk/<index>`、`package/<seg(project)>/version/<n>`、标注 episode 与 review），写回 v2 后正常启动（restore + 日志重放）；**默认 dry-run**，输出与 Raft 日志对照的差异报告；键冲突、损坏键不属于这四个键族、日志不连续一律中止且不写。**残余风险**（工具输出中列为必须业务方确认项）：污染发生到该快照之间针对这些记录的删除/更新可能丢失，已删除记录可能复活。证据：引擎单测 + 损坏现场预置器 + 真实二进制端到端用例。 |
| 2026-10-16 | v2.22 | **P0-1 情况 C：空目录重建节点演练**（提交 1118cf9，合并 5f4aae7）。新增可重复脚本 `scripts/rebuild_empty_node_drill.py` 与真实执行记录 `scripts/rebuild_empty_node_drill.record.md`：被污染节点清空 `meta/` 与 `raft/` 后以相同 `node_id` 重新加入、经 InstallSnapshot 追平的三场景实测；`docs/distributed-operations.md` 原先标注"尚未验证"的该流程据此改记。**边界**：回环环境证据，跨机与跨数据规模未验证。 |
| 2026-10-16 | v2.21 | **B4-R07 管理结果、去重与审计原子落盘（`admin_result_v1`）**（分支 `feature/rv-m-admin-atomic`，提交 427bb93 / 9485455 / 7a4410b，合并 922e754）。统一结果出口 `fnSettle`：业务写入单独累积、**成功才并入批次**，与 `adminop/<id>` 首结果、`admin_audit/<id>` 审计**同一 WriteBatch**；失败不施加业务写入但同批记录失败结果与审计（原 `not_found`/`invalid_state`/`cannot_disable_last_admin` 等提前 return 全部删除）；整批落盘失败返回 `storage_failure` + `database_unavailable`，**不冒充可缓存的业务失败**。新增复制边界 `feature/admin_result_v1` 与 `enable_admin_result_v1`（**字面** cv=3 登记），边界之后才落盘失败首结果并记录历史缺口（`prior_failures_recorded=false`、`history_gap=prior_failures_unrecorded`）。HTTP `POST /v1/admin/features/admin-result-v1`、`GET /v1/admin/features` 增字段。**未做**：R08 的离线队列失败保留与处置（`inspect-admin-queue` / `ack-admin-queue-failure` 仍不存在；消费器对"已提交的确定性业务失败"目前仍删队列项，blocked 族只在读取侧前向兼容）。 |
| 2026-10-16 | v2.20 | **P0-1 情况 A/B：离线 `rebuild-snapshot`**（提交 2de451c，合并 be58617）。新增 `src/engine/rebuildsnapshot.{h,cpp}` 与 `storage-server rebuild-snapshot`：从本节点**完好的 MetaState** 在 `lastApplied` 处重新导出 v2 快照，在一个 sync 批次里替换旧快照并同步 `snapshot_index` / `term`（有安装标记时同批更新其 sha256）。重建后键冲突、或损坏键不属于目标键族，一律中止不写。回归：引擎单测 + `python/tests/test_rebuild_snapshot.py`。**未做**：情况 C 的编排（由 v2.22 的演练脚本覆盖）。 |
| 2026-10-16 | v2.19 | **第三个复制功能标记的管理命令层启用入口 + api.md 契约**（提交 09e02f6 / 7907932 / 4308df4 / 28b5f4a，合并 0c2644b）。`admin_enable_conversion_cancel_resolution`（**字面** `k_u64CancelResolutionCommandVersion`，与无信封 op 同批 cv=3）照 WP-G 同构走 `verifyAdminOperator` → `adminop/` 去重（同键同指纹回放、异载荷 409）→ 标记写入与 `admin_audit/` **同一 WriteBatch**；入口为 `POST /v1/admin/features/conversion-cancel-resolution`、`GET /v1/admin/features` 的第三个字段、`storage-server bootstrap-enable-conversion-cancel-resolution` 与 `bootstrap-feature-status`、`sp-admin feature status` / `sp-admin feature enable-conversion-cancel-resolution`。`docs/api.md` 补三个管理端点的方法/鉴权/字段/状态码（含 503 `cluster_version_too_old` 与 `database_unavailable` 的区分、409 `idempotency_conflict`）、`bootstrap --json` 回执字段、`--include-pending` 语义与 sp-admin 退出码语义（**0 只表示成功入队**）。**未做**：第三个标记的三节点混跑端到端验证（需 build-grpc-fp）；R08 的 blocked 诊断（见 v2.21 的未做）。 |
| 2026-10-15 | v2.18 | **B4-R01/R09 完整引用回填与可推进审计（`chunkref_index_v2`）**（分支 `feature/rv-h-chunkref`，提交 2c181d3 / f932c09 / 808d034 / 9ed4c14，合并 40afcd7）。**统一权威引用枚举**覆盖四类来源（独立 `object/<id>/chunk/<index>` 记录、对象内嵌引用含未 purge 的 DELETED 墓碑、上传会话分片与装配引用、重叠 owner 按键去重取并集），回填、审计与 GC 兜底共用；新标记 `feature/chunkref_index_v2`（enabled + generation + backfill_complete）与 cv=3 命令 `enable_chunkref_index_v2` / `repair_chunk_refs_v2` / `complete_chunkref_backfill_v2`（**字面常量**登记），apply 复核预期代次与主引用，缺失优先补、多余仅诊断。**点查只信任"当前 schema + 该代次"的完成证明**：旧的 `chunkRefIndexReady()` / `backfill_complete=true` 不再作为点查依据，未激活 / 回填中 / 审计失败一律用权威引用兜底。**可推进审计**：阶段 + 本地游标 + `scanPrefixBounded` 真 Seek 分页（条目 / 累计字节 / 错误三设界，字节上限命中时用前瞻 Seek 保证前进），每页补偿 apply 成功才推进游标，角色变化、重启、装快照、代次变化即废弃游标从头重扫。**未做**：批次五 `delete_chunks_v2` 尚不存在（头文件/实现注释登记"新协议 GC 入口必须复用同一门控"）；新命令暂无 HTTP/CLI 入口；v1 标记仍维护但不再作为点查门控，彻底退役需另立迁移；未跑 build-fp（本波无新增崩溃点）。 |
| 2026-10-15 | v2.17 | **cv=3 功能标记的管理命令层启用入口 + B123-R07 CLI 入队/生效语义**（分支 `feature/rv-g-admin`，提交 7c61f0c / d9f6bbf，合并 8efeb1a）。新增 `admin_enable_safe_blob_gc` / `admin_enable_chunkref_index`（cv 与各自边界 op 同批，照 §5.9.2"管理封装用独立 op 名"约定）与对应管理端点；bootstrap 子命令增可选 `--json` 回执（`status=QUEUED`、`admin_op_id`、`queue_seq`、全部目标），sp-admin 改结构化结果、改状态类命令一律显示"已入队"而**不**声称已吊销/已禁用/已撤销、**退出码 0 只表示成功入队**；同一停机窗口内 `--include-pending` 允许引用更早的 pending 创建（存在性/授权/唯一性仍由 apply 按 Raft 顺序裁决），同名冲突、损坏队列与更早的 blocked 条目明确失败。**未做**：`adminop/` / `admin_audit/` 失败结果原子落盘（见 v2.21）；R08 的 blocked 诊断；第三个标记的三节点混跑。 |
| 2026-10-15 | v2.16 | **B123-R06 取消终态裁决（`conversion_cancel_resolution`）**（分支 `feature/rv-i-cancel`，提交 a14d4fb，合并 8e8230c）。新增复制标记 `feature/conversion_cancel_resolution`（meta CF、`feature/` 前缀、**键缺失/损坏=未启用**、随 v2/format:3 快照往返）与 cv=3 启用命令（**字面** `k_u64CancelResolutionCommandVersion`）；标记之后以**当前记录的 `cancel_requested`** 裁决：RUNNING→FAILED 若已请求取消则实际写 CANCELED（清空 error、保留完成时间），租约回收在当前租约 CAS / 时间检查通过后推进 CANCELED，心跳只合并 progress/lease、不撤销取消、不改写终态，SUCCEEDED 等终态不被迟到 fail/cancel 覆盖，worker 归属/租约/结果包校验**先于**改写；`failConversion` 的响应与指标按 apply 实际终态分类；`inspect-state` 增只读分项 `cancel_resolution`。**未做**：显式 CANCELED 路径（`cancelConversion` 的 QUEUED→CANCELED、Leader 预读已见取消的回收分支）不强制清空 `error`，两条路径口径待统一。 |
| 2026-10-15 | v2.15 | **提交侧命令版本门控改按投票成员多数派（引导门缺陷关闭）**（分支 `feature/rv-f-quorum-gate`，提交 aa7dba2，合并 4589611；方向裁决见 `docs/batch4-review-remediation-plan.md` §10 注记）。`commandVersionAcceptedByPeers` 的判定集合改为**投票成员**（`m_raft->peers()` ∪ 本节点；`m_raft==nullptr` 的纯门控测试缝沿用 `CLUSTER_NODES`），需票 N/2+1，已上报且 ≥ 命令 cv 计 1 票、**未上报计 0 票**；**cv ≤ 1 的基线命令短路放行**——cv=1 是定义上的下界，若对它也套用"未上报 0 票"，新 Leader 上任、peer 版本表尚未收敛的窗口里普通业务写入会被误拒。apply 侧 fail-stop 未改。回归 `testCommitGateQuorumAllowsWithAbsentVoter`、`testCommitGateQuorumBaselineAndMajority`（判别性：临时改回"全体 + 未上报按基线"→ **恰好 2 项**多数派断言失败）；端到端 `cluster_tls_negative_smoke.py`（node-2 持 rogue 证书、永不上报版本）由**必然失败**转 **ALL PASS**，首个断言即"永久缺席投票成员不阻塞引导"，`cluster_smoke.py` / `cluster_tls_smoke.py` 仍 ALL PASS；`storage-unit` **2099 + 230 全绿**、构建零警告。**未做**：方向 ③（成员表与投票成员解耦，牵动"成员变更未进入 Raft"，见批次四 §11）留作独立议题。 |
| 2026-10-15 | v2.14 | **P0-4 / B123-R01 Blob 回收闭环 + cv=3 协议基础**（分支 `feature/rv-e-p04-blob-gc`，提交 c9ca3fd + 5e7ef39；设计与逐条验收见 `docs/batch1-3-review-remediation-plan.md` §3.1 与 §4 的"实施状态"块）。**cv=3 基础**：`k_u64CurrentCommandVersion` 升为 3，只表示"本节点可理解的最高版本"；`minimumCommandVersionForOp` 改为字面常量（历史管理/索引 op 固定 2、旧业务 op 保持 1、新 op `enable_safe_blob_gc`/`delete_object_if_unreferenced`/`purge_object_if_unreferenced` 为 3），**禁止再引用当前版本常量**；`feature/safe_blob_gc` 存 meta CF、键缺失=未启用、随 v2/format:3 快照往返；提交侧门控语义未改；不新增 CF、不改快照格式。**回收闭环**：两条新回收命令在 apply 内复核来源版本仍为 DELETED、来源清单确实引用该 Blob、目标属来源项目，再按**当前主记录**重扫（`scanBlobProtection`，覆盖 DRAFT/PUBLISHED 与未 PURGED 墓碑，不依赖 chunkrefs 索引），返回 `deleted`/`already_deleted`/`still_referenced(protected_by=live_version 或 tombstone)`/`source_changed`；扫描错误、记录不可解析、落盘失败一律不判"无引用"。`purgeDeletedVersions` 改以 apply 结果为准：只有 deleted/already_deleted 才 purge 与推进 PURGED；被存活版本保护时不推进（保留重试来源），被另一未 PURGED 墓碑保护时推进（多墓碑互保不死循环）；`safe_blob_gc` 启用后迟到的旧 `delete_object`/`purge_object` 无来源上下文一律保守跳过，不保留可绕过新判据的无条件删除路径。`put_package_version(require_state)` 与发布 apply 在**任何写入之前**复核每个 Blob（存在、属本项目、COMMITTED）并映射 422 `invalid_manifest`（**以 safe_blob_gc 启用为边界**，§3.7 的历史重放语义）。`inspect-state` 新增 `blob_gc` 只读分项（脱敏 problems、`action=preserve_metadata_and_files`、异常计入退出码 2、不自动修复）。**验证**：`storage-unit` 2094 + 230 全绿；三节点 `cluster_smoke.py` ALL PASS（128 KiB 非空 Blob 三节点逐字节一致、保留期内共享 Blob 不被先过期墓碑回收、全部墓碑过期后回收完成）；`test_gc_maintenance` + `test_inspect_state` 5 passed。**未做**：`chunkrefs` 点查切换与 B4-R01/R09 索引 schema/回填（须与本节一起验收）、`releaseChunks` 未改、`enable_safe_blob_gc` 的运行入口（属 P0-2/§5.9 管理层）、build-fp 故障注入。 |
| 2026-10-15 | v2.13 | **复评波次 1 实施：B123-R02/R04/R05 + B4-R02/R03/R04/R06**（四路独立 worktree 并行开发后合并；设计与逐条验收见 `docs/batch1-3-review-remediation-plan.md`、`docs/batch4-review-remediation-plan.md` 对应节的"实施状态"块。主树重建零警告，`storage-unit` 1976 + 230 全绿，并行 Python 全套 53 文件全绿，故障注入 5/5——其中 `snapshot_install_after_raft_record_before_restore` 在机器负载下曾 1 次超出 20 秒追平窗口而失败、空载复跑通过，属时间敏感既有用例，**未决**。**本波验收另发现一处与本波无关、波次 1 之前即存在的发布门缺陷**：`cluster_tls_negative_smoke.py` 必然失败——成员表里存在一个永远无法加入的投票成员（rogue 证书）时，它永不上报 `command_version`，§5.8 的提交侧门控按 fail-closed 拒绝离线引导队列条目（`engine.admin_queue_version_gated` 固定退避无限重试），项目与令牌永不建立、`/health/ready` 永不 200；已用 2026-10-15 01:12、不含波次 1 改动的二进制复现。修复方向与回归要求见 `docs/batch4-review-remediation-plan.md` §10 的注记。**B123-R02 副本删除授权收紧**：`DeleteChunkResponse` 增 `retryable`/`detail`；接收端**只**以本节点已 apply、且代际与请求精确相等的 `chunkgc/<id>` 墓碑授权删除；墓碑尚未 apply → 可重试失败（发送侧保留墓碑、下轮重试，不因一次被拒就删墓碑或宣告副本已清除）；墓碑不可解析/缺 `generation`、代际不等、活跃块记录代际更高、本地文件标记更高 → 拒绝；不再回退到活跃块记录、本地文件标签、缺省 0 或 UINT64_MAX。**B123-R04 Worker 会话来源统一**：SDK `Transport`/`StorageClient` 增可选 token provider 与 refresher（每请求现取令牌；401 按失败请求实际使用的令牌续期一次，重放经 `opt_data` 工厂重建正文），Worker 新增 `SessionManager` 作为任务面与数据面的唯一会话来源（并发 401 只登录一次、登录在会话锁外、项目绑定成功后才发布令牌、刷新失败保留旧令牌）。**B123-R05 inspect-state**：新增 `src/engine/inspect.{h,cpp}` 与按偏移键解码，`MetaState::openReadOnly`/`RaftLog::openReadOnly` 不建目录与 CF、不迁移，MetaState 与快照健康分开报告，v3 快照流式体检，退出码 0/2/1；只读检测不写 `bootstrap-audit.jsonl`。**B4-R02 快照导出**：打断"安装线程持 Raft 锁等导出门 / 导出线程持句柄等 Raft 锁"的等待环，失效判据改为"无 pending 安装、无更新的安装或发布、快照 index 不倒退"，新增 `SnapshotFileRegistry`/`SnapshotFileLease` 文件保留引用（R10 在线回收延后到波次 4）。**B4-R03/R04 分块接收**：任期裁决与选举续期、两阶段（锁内校验→锁外 IO→回锁复核）、pending 优先于过期成功、`matchIndex` 只在安装成功后才推进、接收/恢复/完成标记三类失败指标分开。**B4-R06 恢复完整性**：package 与 conversion 索引完整性分别维护，恢复期间由主记录确定性重建派生索引（分批 WriteBatch、锁外），未完成不 ready，消费者回退主记录。另：`storage-unit` 引擎测试根可经 `SP_ENGINE_UNIT_ROOT` 覆盖，避免并行 worktree 因固定 `/tmp/sp-engine-unit` 互相污染。 |
| 2026-10-15 | v2.12 | **复评 B123-R09 实施：并行测试入口收集可信**。`scripts/run_pytest_parallel.sh` 重写：收集先经新增的 `scripts/_pytest_collect.py` **独立执行**并输出机器可读清单（`SPPFILE/SPSKIP/SPNODES`，键 path 归一到仓库相对路径），**显式校验收集退出码**（2 导入错误 / 4 用法错误 / 5 无测试 → 立即非零并打印 `collect.err`），不再从 `pytest --collect-only` 的人类可读输出 `grep` 文件名、不再丢弃收集退出码；模块级 skip 的文件（普通构建下的 `test_failpoints.py`）单独统计展示、不被静默排除；核对"每个预期文件有且仅有一条退出码记录"，缺记录/重复记录/清单为空/文件越界/测试根缺失/执行失败/xargs 基础设施失败一律非零；默认禁用 pytest 插件自动加载（`PYTEST_DISABLE_PLUGIN_AUTOLOAD=1`，`SP_PYTEST_PLUGINS=a,b` 可显式加载），拒绝 `-k`/`-m`/文件路径等无法等价处理的选择参数。回归：`python/tests/test_parallel_runner_contract.py`（10 项契约用例，受控 stub 驱动，不依赖真实套件）。判别性：恢复"忽略收集退出码"的旧实现后 4 项精确失败。**顺带修正** `python/tests/test_http_b5a_lifecycle.py` 的 Date 断言——原用 `"T" not in date`，而周名缩写 `Thu/Tue/Sat` 与 `GMT` 都含字母 T，属**依赖当天是星期几**的假阳性（周三通过、周四失败）；改为匹配 RFC3339 的 `\dT\d` 分隔形态。全量套件经新脚本 51 文件 / 415 节点全绿。 |
| 2026-10-14 | v2.11 | **批次 5 §6.1（HTTP / common）实施**（分支 `feature/b5-a-http`，覆盖 B5-6.1-01～11；C++ 单测 1523+ 项引擎与 common/HTTP 全绿、并行 Python 全套通过）。**§2.1 响应总预算**：新增 `RESPONSE_TIMEOUT_SECONDS`（默认 900，1–86400），`Transport::writeAll` 改为**带绝对截止**的接口（明文/TLS 内部循环各自用非阻塞 fd + poll，每次进展/EINTR/WANT_READ/WANT_WRITE 后重算剩余时间，过期抛 `ETIMEDOUT`），响应头与全部正文从发送前取一次截止、部分进展不重置；100 Continue/CORS/解析失败等直接发送路径同样受截止（单次临时响应不超过 `HEADER_TIMEOUT_SECONDS`），发送阶段失败记录 `http.response_failed`（category=send_deadline_or_io、bytes_sent）不再发第二个 JSON 错误。**§2.2 流水线与头校验**：连接级待消费缓冲跨请求保留，头部只消费头长度、正文按 Content-Length 消费后把余量（下一条流水线请求）显式交回（`BodyStream::takeLeftover`，不靠析构丢弃）；头值在 trim 前逐字节校验，裸 CR/LF/NUL/DEL 及其它 CTL 返回 400，保留 SP/HTAB/可见/obs-text；重复 query 维持取首值并修正头注释。**§2.3 accept/关停/fd 所有权**：监听 fd 改非阻塞、accept 用 poll 监听"监听 fd + 关停唤醒管道"；`stop()` 只发布停止并唤醒、空闲连接立即 shutdown、已开始请求在 `SHUTDOWN_GRACE_SECONDS` 内完成、到期强制 shutdown，重复 stop 幂等，监听/唤醒 fd 由 `run()` 在所有连接线程 join 后关闭（防 ABA）；EMFILE/ENFILE/ENOBUFS/ENOMEM 统一 100ms 可中断退避 + 同类日志 5s 限频（附 suppressed）；活动连接注册表与停止检查同锁，注册与 close 同锁；signal handler 只写自管道，常规线程调用 stop。**§2.4 溢写与启动清理**：请求体溢写前经 `BlobStore::reserveForWrite(Content-Length)` 取容量预约（RAII 覆盖成功/拒绝/取消/断连），ENOSPC/EDQUOT/预约失败映射 507、其余 I/O 失败 500；持有实例锁后、监听前调用 `BlobStore::cleanupHttpOrphans()`，只删 http 目录内严格 `body-[0-9a-f]{32}.tmp` 普通文件，不跟随符号链接、不递归。**§2.5 局部修复**：`Date` 改用 IMF-fixdate（`formatImfFixdate`，固定英文周/月名、UTC，不依赖 locale）；TLS 在每次 SSL_read/write/accept 前 `ERR_clear_error()`，上下文设 `SSL_OP_NO_RENEGOTIATION`（保留 TLS 1.2 起与证书策略）；审计字段 `token` 更名 `token_fingerprint`（`token` 键命中脱敏表，指纹查不到）。**D1（算法部分，未接线）**：`validateManifestPathSet` 改为不依赖相邻——先查完全重复、再枚举每条路径祖先目录与文件路径集合求交，修正 `{"a","a-b","a/c"}` 漏检；按 D1 遗留边界，本波不改 `setManifest` 接入（正式启用需存量审计与全体节点升级）。回归：`tests/unit.cpp`（testTime/testPaths/testHttpRequest/testConfig）与 `python/tests/test_http_b5a_lifecycle.py`。 |
| 2026-10-14 | v2.10 | **批次 5 §4/§5 引擎数据路径与核心失败边界的本地修复**（不含 D4 GC 协议）。**校验缓存（§4.1，B5-6.3-02）**：`ChunkStore` 新增进程级有界 LRU 已校验缓存（键含 `chunk_id` 与打开 fd 的 `dev/ino/size/mtime/ctime`，`CHUNK_VERIFY_CACHE_TTL_SECONDS`/`CHUNK_VERIFY_CACHE_ENTRIES`），读路径命中即跳过整块 SHA（小 Range 不再放大成整块读+哈希），写/删/隔离即失效，同键校验 single-flight（等待者不持块锁）。**周期 scrub（B5-6.3-01）**：新增 `DistributedEngine::scrubLoop` 独立线程，按 `chunk_id` 分页（每页 ≤128、内存游标、重启从头）强制整块校验本地副本，独立带宽 `SCRUB_BANDWIDTH_BYTES_PER_SEC`（默认 16 MiB/s）；`repairMissingReplicas` 退化为只做存在性/长度检查（不再整块哈希拖住维护主循环）。**读块三态分类（§4.2，B5-6.3-03）**：装配读取区分"真损坏"（已取得声明长度内容但摘要不符且无未决不可达副本 → 422 `checksum_mismatch`）与"副本不可达/未就绪/IO"（→ 可重试 503 `service_unavailable`）；`putPart` 直接对 `pData/length` 哈希，不再复制等长字符串（B5-6.3-04）。**非 PG 接入与容量（§4.3，B5-6.3-05/06/08、B5-6.5-01）**：接入节点不在对象 PG 副本集时不写本地 committed 块（避免游离副本）、durable 只计真实 PG 目标；副本/修复写入前在 `ChunkStore` 统一做在途容量预约（复用完整同内容文件免预约），失败分类为 `kInsufficientStorage`（本地或副本），最终 HTTP 未达写门槛时区分 507 与 503；`ReplicateChunkResponse` 增兼容字段 `insufficient_storage`（旧节点缺省 false → 保守 503）；删除冗余成员 `DistributedEngine::m_u64CommitIndex`（无读取）。**fail-stop 与持久化（§5.2，B5-6.5-02/03/04/05）**：ticker 外层捕获 `std::exception`/未知异常，记录 `engine.ticker_fatal` 后 `_Exit(EXIT_FAILURE)`（不递归 stop/join）；`deleteChunk`/`quarantineChunk` 在 rename 后 fsync 源目录与 trash 目录（缺失也补同步，任何 fsync 失败不报 durable）；`commitPutChunk` 只接受结构合法 `ok=true`（`{}`/缺 ok/坏 JSON/未知失败一律失败，仅 `reservation_stale` 走重约），apply 成功结果由裸 `{}` 改为 `applyResult(true,"ok",...)`；`replicateChunk` 删除死参数 `strObjectId`/`u32Index`/`bLastChunk`，proto `ReplicateChunkRequest` 的 field 6/`last_chunk` 以 `reserved` 保留号不复用（不搬迁大文件，D8）。回归：`tests/engine_unit.cpp::testScrubPagedAndSeparatedFromRepair`、`testVerifyCacheAndScrubForcedRecheck`、`testTrashFsyncFailureNotDurable`、`testPutChunkBadResultIsNotSuccess`、`testNonPgAccessNodeDoesNotWriteLocalChunk`、`testReplicaCapacityRejectionClassified`、`testTickerFailStopExplicitExit`、`testReadChunkClassifiesCorruptionVsUnavailable`。**未实施**：B5-6.3-07（按代 GC 持久任务、逐副本确认、迁移/恢复）属 D4 跨节点协议，须 cv=3 全体门控 + 回填，留待后续。 |
| 2026-10-14 | v2.9 | **批次 4 第四层实施：§5.6 + §5.9**（两波独立 worktree 并行开发后合并；C++ 单测 **1523 项引擎 + 202 项全绿**、并行 Python 全套（42 文件）通过、故障注入 **5/5**、集群与双向 TLS 冒烟 ALL PASS）。**§5.6 快照分块传输与规模上限**：新增 `src/engine/snapshotfile.{h,cpp}`（format:3 文件式快照：magic `SPSNAP3\n`、版本 3、固定 CF ID 1..6、末尾 SHA-256、未知 ID/缺必需 CF/重复键/越界/篡改一律拒绝、资源上限），`MetaState` 文件式导出（锁内捕获同一 RocksDB `Snapshot`、锁外逐记录落盘、单实例门控）与**分批可重入恢复**（有界 WriteBatch 重建六 CF，失败保留标记不暴露半份状态）；`RaftLog` 存**文件描述符**（`snapshot_file` 键，path/bytes/sha256/边界）替代整份正文，安装标记与边界/冲突截断同一 sync 批次；`RaftNode` 分块发送/接收（新增 `src/engine/snapshotchunk.{h,cpp}`），每块独立 RPC、每块间核对任期/代次、每 peer 一个在途、中断后从 offset 0 重传、启动清理残留；proto 新增独立 `InstallSnapshotChunked` 方法与 `MembershipResponse` 能力字段（`max_snapshot_format`/`supports_chunked_snapshot`/`cf_schema_version`）；发送侧门控 `SNAPSHOT_SEND_FORMAT`（默认 2，全体确认支持后切 3）与 `SNAPSHOT_CHUNK_BYTES`（默认 2 MiB），接收侧无开关兼容两种形状；v2 读取与旧 `InstallSnapshot` 保留，未知 format fail-closed。**写出 v3/第六 CF 后不可直接降级**（回滚需恢复备份或经验证的逆向迁移）。**§5.9 管理操作在线化**：引擎侧新增 `WebUserRecord::m_bAdmin`、6 条缺失管理命令（`create_project`/`revoke_token`/`revoke_all_tokens`/`set_web_user_disabled`/`revoke_user_sessions`/`revoke_user_project`，均 cv=2）与三条 admin 封装（`admin_create_web_user`/`admin_set_web_user_project`/`admin_put_token`）；`revoke_all_tokens`/`revoke_user_sessions` 用**撤销水位**（不扫描无界令牌/会话集）、`revoke_user_project` **真删**授权键；`adminop/` 去重（同键同指纹回放、异指纹 409 `idempotency_conflict`，初版**不自动过期**）、`admin_audit/`、`verifyAdminOperator`（apply 内按命令携带 `now_ms` 核验当前管理员/未禁用/会话未撤销，**apply 不读本机时钟**）、`source` 区分 `online`/`offline_queue`；P0-2 队列消费器（启动 + 可转 Leader + 无 pending 安装，按序 `commit()`、成功删项、有上限退避、**队列非空时本节点 ready 未就绪**）；`bootstrap-*` 改为**入队**不再直写（过渡门禁 `bootstrapCheckWriteGate` 退役）。HTTP 侧新增 `/v1/admin/*` 12 端点（网关只收管理员用户会话、CSRF、强制 `Idempotency-Key`、`admin_op_id` 由（操作者,方法,资源,键）确定性生成、来源固定 `online`、令牌只存摘要、`m_bAdmin` 鉴权初判 + apply 最终裁决、末位管理员保护）；`docs/api.md` 增"管理接口"一节。回归：`tests/engine_unit.cpp::testSnapshotFileV3*`/`testSnapshotChunked*`/`testSnapshotCapabilityGating`（§5.6）、`testAdmin*`（§5.9）、`python/tests/test_admin_http.py`。**升级顺序**（§5.9.5）：先发布按操作标 cv 编码器与最高 cv 水位键（已实施），再启用队列与管理员引导，最后开放在线路由——**禁止以"旧版本忽略新键、重放无害"为由原地回滚**。 |
| 2026-10-14 | v2.8 | **批次 4 第三层实施：§5.2 + §5.3 + §5.8 补充**（独立 worktree 并行开发后合并；C++ 单测 1231 项引擎 + 202 项全绿、并行 Python 全套（41 文件）通过、故障注入 5/5、集群与双向 TLS 冒烟 ALL PASS）。**§5.2 二级索引与分页**：新增 `pkgidx/<seg(project)>/<seg(pkg)>`、`convidx/<seg(project)>/<seg(task)>`（值为空串，`meta` CF）；`listPackageMetaOnly()` 修 `purgeDeletedVersions` 的 O(V²)（版本键不再被当包）；`listPackages`/`listConversions`/`claimConversion`/`recoverExpiredLeases` 改索引 + Seek + limit+1 分页（含标注工作台 prepare 的隐藏写入点）；`sweepIdempotency` 加扫描上限 + 内存续扫游标；启动全量重建索引 + 读取回退告警。可降级（纯附加物）。**§5.3 按 2026-10-14 裁决返工**：`chunkref/` 反向索引改置于**独立 `chunkrefs` CF（第六个 CF）**；固定 CF ID 1=meta/2=placement/3=chunks/4=tasks/5=idempotency/6=chunkrefs（供 §5.6 format:3）；索引维护由 `cv=2` 功能标记键 `feature/chunkref_index` 门控（标记未提交前所有 apply 不写索引），新增命令 `set_chunkref_index_enabled`（cv=2）与 `repair_chunk_refs`（cv=2）；回填（`collectReferencedChunks()` 全量对账补写）与审计（`auditChunkRefs`，缺失补写、多余仅告警 `engine.chunkref_orphan`）完成后 `delete_chunks` 才用点查，否则维持全量引用复核；快照枚举六个 CF，旧 v2 缺 `chunkrefs` 时恢复清空本地残留索引并标记索引未就绪，**未知 CF 名拒绝恢复**（不再静默跳过）。**新增第六 CF 不可降级**：旧二进制缺该 CF 描述符无法打开本地 RocksDB，回滚需恢复升级前备份。**§5.8 按裁决补充**：`k_u64CurrentCommandVersion` 升至 2 表示"本节点可理解最高版本"，编码器改 `minimumCommandVersionForOp` **按操作注入最低所需版本**（旧业务 op 恒 cv=1，仅 §5.9/§5.3 新命令登记 cv=2，避免常量升级误挡全部写入）；新增状态机内最高 cv 水位键 `state/max_command_version`（随 apply 同批推进、单调、重放幂等，旧 v2 快照缺键按基线）并发布 `sp_commands_max_version` 指标。回归：`testPkgIndex*`/`testConvIndex*`/`testIdempotencySweepCursor`（§5.2）、`testChunkRefs*`/`testChunkRefCommandVersion`（§5.3）、`testCommandVersionPerOpMinimumNotGlobal`/`testCommandVersionWatermarkAdvancesMonotonicAndIdempotent`/`testCommandVersionWatermarkSnapshotCarry`/`testCommandsMaxVersionMetricPublished`（§5.8）。 |
| 2026-10-14 | v2.7 | **设计裁决，未实施**：§5.3 的 `chunkref/` 使用独立 `chunkrefs` CF，经命令版本门控、回填和全量审计后切换点查；§5.6 使用文件式 format:3、固定六 CF ID、独立 `InstallSnapshotChunked` 与分批可重入安装，回滚须考虑新增 CF 和快照格式；§5.9 先补 P0-2 共用管理命令层与队列，再开放双重管理员校验的在线接口，新 op 标 cv=2、旧 op 保持 cv=1。详细迁移、验收与回滚约束见 `docs/code-review-remediation-plan.md` 对应节。 |
| 2026-10-13 | v2.6 | **批次 4 第二批实施：§5.1 + §5.8**（依据 `docs/code-review-remediation-plan.md` 对应节设计，独立 worktree 并行开发后合并）。**§5.1 项目记录键空间分离**：项目记录从 `package/<seg>/meta`（与包元数据同键、会被包写路径覆盖）迁到独立键 `project/<seg(project_id)>`（值 JSON 不变，CF 仍 `meta`）；新增 `MetaState::putProject/getProject/listProjects/migrateProjectKeys` 与 `keyProject`；`bootstrapCreateProject` 改写新键，`bootstrapIssueToken`/`bootstrapCreateUser`/`webSessionJson` 经 `getProjectRecord` 双读（新键优先、旧键回退且校验"含 project_name 无 package_id"），`bootstrapListProjects` 扫新键并入旧键。迁移在引擎启动时（Raft 恢复后、对外服务前）本地执行、全部记录同一 WriteBatch（要么全搬完要么一条不动）、幂等（第二遍扫描为空零写入）；新增离线子命令 `storage-server migrate-state [--dry-run]`；`inspect-state` 报告 `project` 族计数与 `legacy_project_records`。**不可降级**：迁移删旧键后旧二进制读不到项目记录，回滚需恢复冷备份（写入 `docs/distributed-operations.md` 升级检查清单）。顺带修 `bootstrapGrantUserProject` 不校验项目的既有缺口。回归：`tests/engine_unit.cpp::testProjectKeyspaceMigration`、`testBootstrapProjectKeyspace`，`python/tests/test_project_keyspace_migration.py`。**§5.8 命令版本与滚动升级（fail-stop）**：`applyCommand` 两个静默终点（入口解析失败、链尾未知 op）由 `return "{}"` 改为结构化 `{"apply_halted":true,...}` 并置 `m_bApplyHalted`，`applyCommandChecked` 对其抛异常、`applyCommitted` 短路、`ready()` 返回 false + `sp_apply_halted` 指标 + WARN 日志；`{"op":"noop"}` 显式豁免。命令载荷新增 `cv`（命令版本，`cmd::k_u64CurrentCommandVersion=1`，`command.cpp` 统一 `encodeCommand()` 注入 + `commit()` 入口幂等包裹）；apply 侧 `cv > 本节点版本` 或"版本够但 op 不认识"均 fail-stop；无 cv 存量日志按 cv=1 处理（升级重放历史不 halt）。提交侧门控：`MembershipResponse` 新增 `command_version`，Leader（及 Follower 的 `onPropose` 入口）在 `cv > min(peer 版本)` 时拒绝提交（`cluster_version_too_old`），未上报 peer 按最低处理（fail-closed）。回归：`testCommandVersionLegacyReplayDoesNotHalt`、`testUnknownOpFailStop`、`testHighCommandVersionFailStop`、`testNoopExemptFromFailStop`、`testCommitGateRejectsWhenPeerVersionOld`、`testFailStopSurvivesRestart`。验证：C++ 单测 1044 项引擎 + 202 项全绿；并行 Python 全套（41 文件）通过；故障注入 5/5；`cluster_smoke.py`/`cluster_tls_smoke.py`/`cluster_tls_negative_smoke.py` ALL PASS。 |
| 2026-10-13 | v2.5 | **批次 4 首批实施：§5.7 + §5.5**（依据 `docs/code-review-remediation-plan.md` 对应节设计，独立 worktree 并行开发后合并）。**§5.7 代际预约判据以 maxGcGeneration 为界**：`chunkgen/<chunk_id>` 水位值新增 `max_gc` 字段（本块已被实际回收的最大代际，旧键缺省 0 上转换），仅由 `delete_chunk`/`delete_chunks` 的 apply 在删除真正发生时与墓碑写入同一 WriteBatch 推进（新增 `MetaState::deleteChunkLeavingTombstone`，`chunkMaxGcGeneration` 读取）；三处预约复核（写文件前 `revalidateChunkGeneration`、提交时 `putChunkAllocatingGeneration`、副本侧 `onStoreReplicaChunk`）判据由 `floor > reservation` 改为 `reservation != 0 && reservation <= max_gc`——普通 alloc 不再使在途预约失效（修并发同内容上传的整块重写重试性能根因），`reservation_stale` 三态与有界重试保留。快照 v2 格式不变（字段级上转换）。回归：`tests/engine_unit.cpp::testChunkMaxGcWatermark`、`testLeaderRevalidateChunkGeneration`（§5.7 核心：预约高于 max_gc 不被普通 alloc 抬高水位而失效）、改造后的 `testReplicaIngressRejectsStaleReservation`/`testPutChunkRejectsStaleReservation`（改用真实 GC 构造过期预约）。**§5.5 Raft 协议增强**：①check-quorum——Leader 内存记录每 peer 最近有效应答时刻（`m_mapLastAckMs`，不持久化），超过 2×选举超时无多数派应答即同任期退位；在途快照 peer 从多数派分母剔除、InstallSnapshot 应答也刷新时间戳；单节点恒不退位。②冲突快速回退——`AppendEntriesResponse` 新增 `conflict_term=4`/`conflict_first_index=5`，Follower 拒绝时回填、Leader 一轮跳过整个冲突任期；旧 Follower 回 conflict_term=0 时自动退化现行回退。③Follower 提交边界改为 `min(leaderCommit, prevLogIndex + entries.size())`（只增不减），与②同一二进制内绑定。④`entriesFrom` 增加 1 MiB 字节预算（条数上限 64 保留，至少携带 1 条防复制死锁）。⑤`setTermAndVote` 合并（单次 persistMeta）。回归：`testRaftCheckQuorumLeaderStepsDown`、`testRaftCheckQuorumSnapshotInFlightExcluded`、`testRaftCheckQuorumSingleNodeNeverStepsDown`、`testRaftConflictBackoffConvergesInOneRound`、`testRaftAppendEntriesCommitBoundary`、`testRaftAppendEntriesByteBudget`、`testRaftSetTermAndVotePersistsTogether`、`testRaftRpcConflictFieldsRoundTrip`（真实回环 gRPC 往返）。验证：C++ 单测 941 项引擎 + 202 项全绿；并行 Python 全套通过；故障注入 5/5；`cluster_smoke.py`/`cluster_tls_smoke.py`/`cluster_tls_negative_smoke.py` ALL PASS。 |
| 2026-10-13 | v2.4 | **批次 4 剩余 8 节设计方案成文**（待评审、未实施）：`docs/code-review-remediation-plan.md` §5.1–5.3、5.5–5.9 由 3-7 行方向性描述扩为可评审设计（现状与问题带代码证据、键布局/proto 变更、迁移与回滚、Raft 交互、能失败的测试要点、未决问题），依据当日 `dev/store` 代码侦察，两处方案原文假设按代码事实修正（5.5 的回退非逐格退一、setTermAndVote 已原子；5.7 的重试有 revalidate 快路径）。§11「待修复缺口」同步登记 8 项结构性缺口条目（含指向方案对应节）。依赖顺序建议：5.8 → 5.1 → 5.2 → 5.3/5.7 → 5.5 → 5.6 → 5.9。 |
| 2026-10-12 | v2.3 | **批次 2（服务端 P1）落地**，依据 `docs/code-review-remediation-plan.md` §3：**HTTP** ③.11 HEAD 错误响应不再带正文（按请求方法判 `bHead`，修 keep-alive 响应流错位）；③.12 新增 `HEADER_TIMEOUT_SECONDS`（默认 10s，请求头阶段总截止）与 `MAX_CONNECTIONS_PER_IP`（默认 48，单 IP 并发上限，须 < `CONNECTION_LIMIT`），空闲等待复用头阶段预算；③.13 多条 `X-Forwarded-For` 按序合并（`joinedHeader`）后再解析，修追加式代理下的来源伪造。**API/鉴权**：③.14 审计里的用户名指纹改为摘要（`usernameFingerprint`，无现成服务端密钥故用 SHA-256；字典反推风险已在注释登记），不再泄漏用户名/误填口令前缀；③.15 登录强制 `Content-Type: application/json`、拒绝 `Sec-Fetch-Site: cross-site` 与非白名单 `Origin`（无 Origin 头放行），修跨站表单登录。**引擎**：③.1 节点 RPC 身份——请求体 `candidate_id`/`leader_id` 必须等于请求头 `node_id`（始终强制）、对端证书身份两段式（默认告警，`SP_RPC_REQUIRE_CERT_IDENTITY=1` 开启强制）、`onDeleteReplicaChunk` 要求代际**精确等于**墓碑（`UINT64_MAX` 被拒）；③.2 `packageFromJson` 读出后校验 `package_id` 与请求路径一致（用项目 ID 当包 ID 不再能覆盖项目记录），共 27 处读取点经 `readPackageMetaStrict`；③.3 标注 claim 去掉"快照新鲜度"判断、一律以当前记录为底，`review_seq` 不再回退；③.4 转换任务 apply 改字段级合并，`cancel_requested` 单调置真、心跳取较大值；③.5 租约回收要求 `lease_expires_ms <= now_ms`（命令携带 Leader 时间）+ Leader 门控。**存储**：③.7 读路径改用三态打开——只有 `digest_mismatch` 才隔离，`io_error`（EMFILE/EIO）保留副本；`reclaimTrash` 跳过 `trash/corrupt`；③.9 trash 按**文件**年龄回收（删除时间编码进文件名），目录 mtime 不再导致空间永不释放。回归用例见 `tests/engine_unit.cpp`（§3.x 各条）与 `python/tests/test_http_p1_hardening.py`、`test_auth_audit_fingerprint.py`、`test_login_cross_site.py`。另新增 `scripts/run_pytest_parallel.sh`（按文件并行跑 Python 套件，≈100s vs ≈7min）。 |
| 2026-10-12 | v2.2 | **批次 1（P0）落地**，依据 `docs/code-review-remediation-plan.md`：①**P0-1 快照格式 v2**：键值一律 base64（URL 安全变体）并写入 `format:2`；导出改用 strict 编码（`canonicalJson`，失败即失败，不再静默替换）。根因是 RocksDB 原始键含大端整数，≥128 时出现非 UTF-8 字节被替换成 U+FFFD——会让版本 128/129 撞键（恢复时重复键 → 节点拒绝启动）或把键静默写错。恢复策略：v2 正常；**旧格式仅在文本不含 U+FFFD 时接受**（此时本身无损，恢复后下次快照自然转 v2），含 U+FFFD 则拒绝（fail-closed）；未知 `format` 值拒绝。新增只读检测 `storage-server inspect-state`（各键族计数、后缀不合法键数、含 U+FFFD 键数、Raft 边界与安装标记）。回归：`testSnapshotV2BinaryKeysRoundTrip`、`testSnapshotLegacyFormatPolicy`（撤销 base64 即失败）。②**P0-3 apply 幂等**：`deleteObjectTombstone`/`deleteObjectRaw` 改三态（已写入/不存在或已删/落盘失败），对象不存在的删除与清理返回**成功**（旧实现报 `database_unavailable` → `applyCommandChecked` 抛异常 → 全集群 apply 永久卡死）；`applyCommandChecked` 改结构化 `storage_failure` 标志，不再子串匹配。会提交 Raft 命令的维护入口（`purgeDeletedVersions`/`reclaimOrphans`/`expireStaleUploads`/`recoverExpiredLeases`）加 Leader 门控；**`repairMissingReplicas` 有意不加**——它只改本节点副本、不提交 Raft 命令，加了会让被改坏的副本只能等该节点当选才修（集群冒烟实测回归，已回退）。③**P0-6 HTTP fd 双关闭**：删 `connectionLoop` catch 中的 `::close`（fd 归 Transport 唯一所有），431 响应写入包 try/catch，`serveConnection` 加兜底 catch。④**P0-2 过渡措施**：有快照时**改状态**的引导命令直接拒绝并给出应急办法，无快照但日志非空时放行加警告（完整"管理命令队列"属后续版本，已在 RaftLog 预留 `admin_queue/` 键 API）。⑤**P0-5 HDF5 外部链接**：新增 `assert_no_external_links`（用 `get(..., getlink=True)` 判链接类型，避免透明解引用；拒 ExternalLink/SoftLink/external/VDS），接入 Worker 与 tools 的打开点。 |
| 2026-10-11 | v2.1 | 复核 P3 收尾：①**navGuard 冻结订阅 hook 去重**（评审 P3-10）：新建 `web/src/annotation/useNavGuardState.ts` 导出 `useNavGuardState(fnRead)`，App/ProjectSwitcher/标注工作台三处共用（此前两份完全相同、一份仅读取函数不同）；hook 不放进 `navGuard.ts`，保持后者不依赖 React 以便 node 回归。②P3-6/7/8/9 已随 v2.0 统一入口与 `writeSnapshotLocked` 的 seek 收敛一并处理（三处恢复逻辑合并、commitIndex 不回退、误导性注释消失、日志扫描限定在 `log/` 前缀）。 |
| 2026-10-11 | v2.0 | 复核 P2 修复：①**统一快照安装恢复入口**（评审 P2-6）：`start`/`handleInstallSnapshot` 的 pending 分支/tick 本地重试三处原本各写一份、且 handleInstallSnapshot 那份**漏了 sha256 校验**（P2-4）——合并为 `resumePendingInstallLocked`（读标记→读快照→校验 sha256→restore→failpoint→complete→推进边界），三处共用；回归 `testRaftPendingInstallRejectsCorruptSnapshot`（正文损坏必须拒绝 ACK、保持 pending，撤销校验即失败）。②**commitIndex 安装完成时不回退**（评审 P2-7）：`resumePendingInstallLocked` 与 `RaftLog::completeSnapshotInstall` 均取 `max(已持久化值, 安装索引)`，pending 期间 AppendEntries 推高的 commit 不再被写回低位。③标注工作台**播放/定位统一走 CameraGrid 句柄**（评审 P2-5）：CameraGrid 改 `forwardRef`+`useImperativeHandle` 暴露 `toggle/seek`，工作台不再直接用 querySelector 操作 `<video>`（原实现未按 `availableUs` 钳制、且与网格播放语义相反）。④**加载失败的相机按"已终结"处理**（评审 P2-3）：`allCamerasFinished` 纯函数（`model.ts`）把 `error`/元素缺失都算终结，修复"某路加载失败后 rAF 空转、播放永不结束"。回归：`test_annotation_model.mjs` 相机终结判定组。 |
| 2026-10-11 | v1.9 | 复核 P1 修复：①**并发上传同一块的预约误判**（评审 P1-2）：`chunkGenerationFloor` 会被普通 alloc 抬高（非 GC），旧实现使交错上传必有一方被误报 `503 database_unavailable`。三条主写入路径（`writeObjectChunks`/`assembleUploadToObject`/`putPart`）改为共用 `writeChunkWithReservationRetry`：预约过期时"重新分配→重写文件→重提交"有界重试（≤3），用尽返回可区分的 `503 chunk_generation_conflict`；`commitPutChunk` 区分业务拒绝（stale）与落盘/多数派失败。回归：`testChunkGenerationConcurrentAllocRetry`（含"复核后、提交前"窗口的测试缝，撤销重试即失败）。②标注工作台快捷键判定由纯函数 `resolveAnnotationKey`（`model.ts`）统一：修复删除/空格因条件组合写反而完全失效；`web/test_annotation_model.mjs` 覆盖。 |
| 2026-10-11 | v1.8 | 原型收口（P1 快照恢复状态 + 前端隔离 + 证据）：①**快照安装 pending 作为明确恢复状态**（评审 P1-A）：pending 期间 `tick` 不竞选/不心跳、`becomeCandidate` 二次防护、由 ticker 按固定间隔（200ms）从 Raft 库读取持久化快照**本地重入恢复**（不依赖 Leader 重发），恢复依据不可用/损坏则持续拒绝服务不清标记；`ready()` 在 pending 时返回"快照安装恢复中"（readiness 失败、liveness 不受影响）。回归：`testRaftSnapshotInstallPendingRecoveryState`、`testRaftSnapshotInstallPendingUnavailableKeepsRefusing`（撤销 tick 的 pending 处理即失败）。②前端：导航事务冻结标注编辑（同步判据，不只靠 state）、提交在途离开先等提交、认证回调绑定客户端身份+会话代际、认证读不覆盖写、列表游标/项目隔离、hash 导航三值一致。详见 `docs/release-acceptance.md`。 |
| 2026-10-11 | v1.7 | 发布前一致性加固（评审方案 1–4 后端项）：①`readIndex` 进入时在锁内绑定 (任期, 领导代际)，(a) 提交检查、no-op 驱动、最终 quorum 与边界任期核对全部属于同一次领导身份，任一次身份变化即返回可重试失败（新增 `setTestReadAfterCommitCheck` 测试缝确定复现 (a)→quorum 窗口内的退位+重选）；②`propose` 绑定追加时的 (索引, 任期, 领导代际)，复制返回后核验身份与（未被压缩时）该索引的命令未被替换，否则返回失败；③`handleInstallSnapshot` 在恢复未完成的旧安装后**不再直接 ACK**，继续用本次请求边界判定（过期则确认、更新则完整安装、失败则失败）；④`replicateToFollowers` 在单次持锁内成组捕获快照正文/索引/任期与 nextIndex。新增回归：`testRaftReadIndexFailsIfLeadershipChangesMidRead`、`testRaftProposeFailsIfLeadershipChangesMidReplication`。前端会话/认证隔离、标注提交冻结与发布验收见 `docs/release-acceptance.md`。 |
| 2026-10-11 | v1.6 | 复核落地核对（方案 1–5 补全）：①方案 3 补齐第三个注入点 `snapshot_install_complete_persist_failed`（`failpointTriggered`：收尾落盘失败但不崩溃），并修复**重发快照提前 ACK** 的缺陷（安装未完成时 Leader 重发同一快照，节点必须重入恢复收尾再 ACK，否则 MetaState 永久停在旧状态）；②方案 5 补齐**卸载时失效会话代际**（独立 `[]` 依赖 effect，避免随令牌轮换误作废在途保存）；③新增回归：`testRaftPendingInstallResumesOnReinstall`、`testRaftSnapshotInstallCompletePersistFailureKeepsPending`、`test_draft_autosave.mjs` 卸载场景。 |
| 2026-10-11 | v1.5 | 复核第二轮按评审方案 1–5 落地：①ReadIndex 增加"当前任期已有已提交条目"前置条件，未满足时驱动本任期 no-op 提交并设读取期限，未达即失败；②删除共享 `m_nRoundAck`，`replicateToFollowers` 返回独立 `ReplicationRound`（任期/领导代际/响应集合/quorum），过期结果整体作废，领导确认与提交推进分开计算；③InstallSnapshot 改为持久化安装标记 + 可重入恢复（`saveSnapshotForInstall`/`completeSnapshotInstall`/启动重入），新增两个故障注入点并退役旧注入点；④前端导航合并为 `runNavigationTransaction` 事务（页面代际 + 串行排队 + 重检查 + 核验后同步动作）；⑤自动保存增加会话代际，`reset` 后旧任务/旧响应/旧 finally 不影响新会话。回归用例：`tests/engine_unit.cpp` 新增 3 项、`web/test_nav_guard.mjs` 扩事务、新增 `web/test_draft_autosave.mjs`。 |
| 2026-10-11 | v1.4 | 复核第二轮修复（评审 P1-1/P1-2/P1-3/P1-4/P2）：①**Fix-5** 安装快照时丢弃与快照冲突的本地日志后缀（任期不一致或本地无该条目且边界不符时整体删后缀，`RaftLog::saveSnapshot`）；②**Fix-6** `readIndex` 多数派确认后要求状态机已应用到读取边界，追平前拒绝读；③**Fix-4** `put_chunk` 携带写文件预约，apply 用下界复核、过期即拒交（`ChunkRecord::m_u64Reservation` + `putChunkAllocatingGeneration` 的 `pbReservationStale`），闭合 Fix-3 残余窗口；④前端草稿冲突后重新领取前 `confirm`、只读加载不再覆盖未保存编辑（P1-3）；⑤连接设置切换端点前过导航守卫（P2）。同步更新 §11 疑似问题与回归用例。 |
| 2026-10-11 | v1.3 | 三项 P1 引擎修复：①重启重放起点＝快照边界 `snapshotIndex`，并对日志缺口失败启动（拒绝以陈旧状态服务）；②快照恢复改为纯函数、不再合并本地水位，保证同一快照重放同一命令得到同一代际；③写入前复核代际预约（三条主写入路径）且 `ChunkStore::writeChunk` 拒绝过期预约上报 durable（§11 副本删除竞态窗口）。同步更新 §2 水位/快照说明、§11 缺口与残余窗口、对应回归用例与"变更记录"。 |
| 2026-10-11 | v1.2 | 复核修复：§2/§11 记录块代际分配的重放幂等（水位含 `last_index`，Raft 索引传入 apply）；`writeChunk` 核对与代际标记移入删除同临界区；媒体路由可选 `project_id`（方案 A）落地；标注基准摘要改为命令携带路径、apply 不再读部署常量；§11 新增修复项与“疑似问题”（故障注入命中点、`applyDeleteChunks` 两步写）。待修复仅剩“跳过提前分配代际的历史日志边界”。 |
| 2026-10-08 | v1.1 | 评审修订：补 §10（容量水位与 507）使章节编号连续；§2 补全键空间与“经 Raft、进快照、回收现状”；§3 区分对象/会话/版本/块状态，补幂等无保留期与快照说明；§4 拆分 `chunk_id` 与 `request_id` 校验规则并补 `trash/corrupt/`、`fsync`；§5 对齐 `engine.proto`（删除“任务租约”、`Membership` 仅查询、`RepairService` 未注册）、补 TLS 目标/现状与 Raft 参数；§6.2/§6.3/§6.4 补回退读内存、修复现状、trash 固定 7 天；§9 限速与资源上限改为目标值/未实现；§11 补全缺口与疑似问题；§12 验收补场景与用例引用。 |
| — | v1.0 | 初稿。 |
