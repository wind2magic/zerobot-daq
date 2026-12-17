# 分布式存储引擎架构设计

- 分支：`dev/store`
- 文档版本：v1.2（2026-10-21 工作区整改，未验证）

> **口径修订（2026-10-15）**：更新当前快照能力，保留历史版本与未验证限制；本次仅修改文档，未重新运行测试。

> **口径修订（2026-10-21）**：校正 §5/§8 中“RepairService 服务端未注册”“静态节点集”等与代码不符的陈述（成员变更与修复任务租约已实现，证据见 store-design 变更记录 v2.40–v2.46）；本次仅修改文档，未重新运行测试。
- 状态：设计基线；**实现范围以 §8 的“已实现 / 未实现”对照表为准**
- 范围：对象、包、版本及大文件块的分布式存储引擎

> **工作区更新（2026-10-21）**：手动 Placement、可续传修复、维护分域与指标缓存源码已写入，
> 本轮未编译、未测试、未演练；以下新增行为不表示上线验收。见 store-design v2.53 与整改 §8.5。

## 1. 目标与边界

本分支提供三节点、单地域的分布式存储引擎：Raft 驱动的 RocksDB 元数据状态机、
三副本 ChunkStore 与节点间 gRPC。设计目标规模为 10–100 TB，日写入约 1 TB（目标值，
**尚未做容量压测**）；单节点故障时集群继续提供服务。

可靠性目标（均为**设计目标，尚未演练验证**，见 §8）：

- **RPO=0**：前提是写确认同时满足三点——(1) 块至少 2 个副本完成校验、`fsync` 与原子
  改名；(2) 对象/块元数据命令经 Raft 多数派提交；(3) Raft 日志与状态机均同步落盘
  （RocksDB `sync=true`）。即“客户端收到成功应答”的写入，在任一单节点永久丢失后
  不丢。未收到成功应答的写入不在 RPO 承诺内。
- **RTO≤15 分钟**：起点为单节点故障（进程退出或主机不可达）发生的时刻；终点为
  `/health/ready` 在剩余节点上恢复 200 且写入恢复。其中 Leader 重新选举的超时参数为
  数百毫秒量级（见 store-design §5 的 Raft 参数；端到端恢复时间无实测）；“故障节点重建并补齐三副本”的耗时取决于数据量与
  `REPAIR_BANDWIDTH_BYTES_PER_SEC`，**不在该目标内承诺**，也尚无实测。

保留既有 HTTP API、SDK 和管理页面调用语义；分布式引擎是**唯一存储后端**
（早期 PostgreSQL 实现与其迁移/回退路径已移除，见 §7）。

## 2. 已确定的架构决策

| 领域 | 决策 |
|---|---|
| 拓扑 | 单地域 3 节点；多数派继续服务，少数派停止写入；成员可在线变更（Raft 配置变更：一次一条未完成变更，加入走 learner→追平→promote） |
| 元数据 | 嵌入式 Raft + RocksDB，不使用外部数据库 |
| 状态机 | Raft 日志驱动 RocksDB 状态机 |
| 数据布局 | 固定 Placement Group + Rendezvous Hash；PG 数量固定 4096，不可配置，不落库（编译期常量 `k_u32PlacementGroupCount`） |
| 副本 | 每个 PG 固定 3 个完整副本（副本列表由节点集合即时派生，不是持久状态） |
| 写确认 | 至少 2 个副本完成持久化后返回成功 |
| 块大小 | 固定 256 MiB；尾块按实际长度保存 |
| 一致性 | 元数据线性一致（ReadIndex）；对象数据读取本地已应用副本 |
| 节点协议 | Protobuf 消息 + 长连接 gRPC |
| 节点安全 | 节点间双向 TLS，且对端客户端证书的 **SAN/CN 必须等于请求头 `node_id`**（默认强制；`SP_RPC_CERT_IDENTITY_MODE=warn` 仅作滚动升级过渡），应用层另校验请求头 `cluster_id`/`node_id∈CLUSTER_NODES`（见 §3、store-design §5.1/§11） |
| 本地状态 | RocksDB；对象块由 ChunkStore 管理并落在本地文件系统（部署建议 XFS） |
| 迁移 | 无。分布式引擎是唯一后端，不提供旧后端迁移、影子集群或回退路径（见 §7） |

## 3. 总体架构

```mermaid
flowchart LR
  C[HTTP API / SDK / UI] --> G[Gateway]
  G --> L[Raft Leader / 元数据状态机]
  L <--> N1[Node 1]
  L <--> N2[Node 2]
  L <--> N3[Node 3]
  N1 --> K1[RocksDB + ChunkStore]
  N2 --> K2[RocksDB + ChunkStore]
  N3 --> K3[RocksDB + ChunkStore]
```

Gateway 负责兼容 API、认证、限流和路由。节点承载 Raft、元数据状态机、ChunkStore、
修复巡检，并经 `/metrics` 指标端点暴露运行指标。控制面用 Raft 保证元数据提交顺序；
数据面完成块校验、复制和持久化。

**节点身份**

- 已实现（默认强制）：节点证书由集群 CA 签发，证书的 **SAN 或 CN 必须等于**对端请求头里的
  `node_id`，服务端比对不一致即拒绝（store-design §5.1）；应用层另校验请求头
  `cluster_id` 与 `node_id∈CLUSTER_NODES`，且请求体的 `candidate_id`/`leader_id` 必须等于
  请求头 `node_id`。因此持有同一 CA 签发证书的节点不能冒充任意 `node_id`。
- 过渡开关：`SP_RPC_CERT_IDENTITY_MODE=warn` 把"非回环自动强制"降级为告警放行，只用于
  存量证书 SAN≠node_id 的滚动升级期（先换证书再切回默认 `enforce`）。默认必须 fail-closed：
  未配置、空值或非法值一律按 `enforce` 处理并告警。只有回环明文（回环地址且未配节点证书/
  集群 CA）免检，`SP_RPC_REQUIRE_CERT_IDENTITY=1` 可把它也收紧。详见 store-design §5.1。

## 4. 数据与控制面

控制面保存对象、块、版本、节点记录、幂等键和任务状态。影响对象可见性、块元数据的
变更必须经 Raft 提交。**PG 目标按持久化节点集合做 Rendezvous 派生**，每块的权威副本与 placement_epoch
持久化在 ChunkRecord；迁移进度及旧副本退休授权经 Raft 持久化。未初始化时兼容使用
CLUSTER_NODES，PG 总数仍为固定常量。数据面保存
块内容及摘要，块满足副本持久化条件并完成元数据提交后才可读。

每个请求带租户、请求 ID 和幂等键。Gateway 不直接访问本地路径，只调用
`StorageEngine` 接口（见 store-design §7）。

## 5. 一致性、故障与恢复

- 写成功：主副本和任一从副本完成校验、临时文件 `fsync`、原子改名后，Raft 提交块状态
  （代码使用 `fsync`，不是 `fdatasync`）。
- 线性一致元数据：最新元数据请求通过 Leader 的 ReadIndex 或当前任期确认。
- 读取：优先选择本地已应用且校验通过的副本，失败时按副本列表回退。
- 分区：多数派继续读写；少数派拒绝写入，恢复后追日志并补齐副本。
- 修复：后台扫描以 ChunkRecord.replica_nodes 判定本节点责任，缺失或长度不符时经
  ExchangeDigest → claim → 分段检查点 → 整块校验/durable → report。任务含目标节点与
  lease_epoch，可重启续传；完整性巡检由独立 scrub 执行。此闭环本轮未做端到端验证。

## 6. 容量与放置

固定 4096 个 Placement Group（不可配置，不落库）。对象 ID 经 Rendezvous Hash 映射到
PG，再由 PG 固定副本列表决定节点。

**目标（P3 已实现容量入口，其余仍为目标）**：自动 Placement 由已提交 voter 的容量样本
选择目标集合并复用迁移 worker；限速与内存压力/磁盘健康/维护状态仍未闭环。

**工作区行为**：成员变更仍不自动迁移副本。`sp-admin placement migrate` 手动入队，
RUNNING 暂停块登记，每批先复制全部三个目标再经 Raft CAS 切换；RETIRING 恢复写入并
按专用授权退休旧副本，全部确认后 COMPLETE。迁移期间禁止成员变更；缩容先迁移再移除。
P3 自动 Placement 默认关闭（预算=0）；开启后只依据全部已提交 voter 的容量采样（严格
<80% 已用）选目标，经 CV44 的 PLANNING 写暂停 + 完整块扫描 + 重采样校验后启动，自动
限速器独立于修复限速器。主机 CPU 比例只用于 70% 持续超阈告警，不参与放置决策。
复制与修复受 REPAIR_BANDWIDTH_BYTES_PER_SEC 控制（0=不限速）；实际容量和3→4演练待验证。

## 7. 兼容与后续

分布式引擎是唯一后端，HTTP 契约（路径、状态码、鉴权头、分页、幂等语义）由
`EngineGateway` 从引擎结果翻译而来，SDK/UI/Worker 不感知存储细节。早期
PostgreSQL 后端、影子迁移与回退路径已移除。

备份与恢复：**已提供停机冷备份 CLI**（sp-admin backup / restore，三节点停机演练已通过，见 docs/backup-restore-procedure.md）；**仍未提供**热备、自动调度与跨地域复制——只有与数据同故障域的 Raft 快照不足以做灾备。

## 8. 实施回顾

1. 抽象存储后端和对象/块模型，保持现有 API 行为。（已完成）
2. 引入 RocksDB 状态机、Raft（选举、日志复制、快照）和单节点 ChunkStore。
   （已完成；Raft 成员管理（配置变更）已随 W1–W5 落地，见下「已实现/未实现对照」表）
3. 实现三节点复制、修复、校验、限速和故障转移。（部分完成：复制、本地扫描修复、
   摘要校验、故障转移已有；限速仅覆盖修复路径）
4. 收敛为单一引擎后端，移除 PostgreSQL 路径与迁移工具。（已完成）
5. 容量压测、升级演练与上线验收。（**未完成**）

### 已实现 / 未实现对照

| 能力 | 状态 | 说明 / 指向 |
|---|---|---|
| Raft 选举、日志复制、InstallSnapshot 追赶、自动快照 | 已实现 | store-design §5、§3 |
| 三副本放置（固定4096 PG + Rendezvous） | 原有路径已实现；手动迁移未验证 | 持久节点集合、逐块 epoch/CAS、专用退休见 §6、store-design §6.3；成员变更不自动迁移 |
| 写确认：≥2 副本 durable + Raft 多数派提交 | 已实现 | §1、§5 |
| 摘要校验、副本回退读、本地扫描修复 | 原有路径已实现；新闭环未验证 | cv=5 可续传任务、60s租约、代次 fencing、三次失败、停机 repair CLI；见 store-design §6.3 |
| 节点间双向 TLS（证书链校验） | 已实现 | 非回环 `NODE_RPC_ADDRESS` 必须配置，否则拒绝启动 |
| 成员变更（Raft 配置变更） | 已实现 | 单节点变更、一次一条未完成变更；加入走 learner→追平→promote；配置持久化并随快照携带；被移除节点在 RPC 身份层被拒（不抬 term）。成员变更不自动迁移副本；工作区可另行触发手动 Placement 迁移（未验证，见 store-design §6.3） |
| 手动副本迁移 / placement epoch | **工作区实现，未验证** | 写暂停方案；自动重平衡/无写暂停迁移未实现，store-design §6.3 |
| 证书绑定节点 ID（防同 CA 节点冒充） | 已实现（默认强制；`SP_RPC_CERT_IDENTITY_MODE=warn` 可过渡） | 证书 SAN/CN 必须等于 `node_id`，见 store-design §5.1、§11 |
| 容量水位调度（空间/磁盘健康/维护状态） | **未实现** | store-design §9.2、§11 |
| 写前空间检查 | 部分实现 | 仅“创建上传”与“修复写盘前”两处，见 store-design §10 |
| 后台限速器 | 部分实现 | 仅修复路径；Raft 日志 / compaction / 前台 IO 限速与 CPU/磁盘/带宽上限均为目标值，见 store-design §9.2 |
| 容量压测、升级演练、上线验收 | **未完成** | store-design §11、§12；distributed-operations §8 |
| 备份 / 恢复 | 停机冷备份已实现 | sp-admin backup / restore（三节点停机演练通过）；热备、自动调度与跨地域复制未实现 |
| v2/v3 快照与 v3 文件式/分块传输 | 已实现 | 默认发送 v2；v3 受配置与全体成员能力门控，接收兼容两种形状；性能、升级回滚及最新整改限制见 store-design §3/§5.6/§11 |
| 指标端点 `/metrics` | 已实现 | 告警规则样例见 `deploy/prometheus-rules.yml` |

## 变更记录

| 日期 | 版本 | 内容 |
|---|---|---|
| 2026-10-21 | 文档一致性校正 | 修正三处与代码不符的陈述（P0-A）：① §5 修复条——本地巡检路径本身仍不走租约，但补充“`RepairService` 已实现租约与摘要交换、仅未接入”；② §8 对照表“三副本放置”——删“静态节点集”（与本文件 §6 现状“节点集合可由 Raft 配置变更在线调整”自相矛盾），改为“节点集可调整、Placement 仍是派生状态”；③ §8 对照表“本地扫描修复”——删“RepairService 仅有 proto 定义，服务端未注册”“无修复任务租约”。证据：`src/engine/rpc.cpp:1379-1470`（三个方法实现）与 `:1535`（`builder.RegisterService`）、`include/engine/command.h:186-187`（`claim_repair_task`/`report_repair_task`，cv=3）、`src/engine/engine_apply.cpp:570-678`（租约持久化 + owner fencing + 3 次失败转 FAILED）、`src/engine/engine_rpc_backend.cpp:551-629`（后端闭环）、`src/engine/engine_maintenance.cpp:1819` 起（`repairMissingReplicas` 未调 `claim_repair_task`）、`python/sp_admin/cluster.py`（status/set/add-learner/promote/remove）。**仍属真实缺口**：无 `sp-admin repair` 运维入口、无自动调度器、未提供断点续传。本次只改文档，未跑测试。 |
| 2026-10-15 | 文档口径修订 | 同步 v2/v3 快照、默认发送版本与门控条件，保留未验证限制；无代码变更或新增测试结论。 |
| 2026-10-08 | v1.1 | 评审修订：删除决策表中已被 §7 否定的 PostgreSQL 替换与影子迁移；§8 改为如实的完成度并新增“已实现 / 未实现”对照表；证书绑定节点 ID、容量调度标注为目标并写明现状；“监控代理”改为“指标端点”；PG 数量改为“固定 4096、不可配置、不落库”；补充 RPO/RTO 的起止点与前提并注明尚未演练；`fdatasync` 统一为代码实际的 `fsync`。 |
| — | v1.0 | 设计基线。 |

2026-10-21 工作区补记：v1.2 对齐 store-design v2.53，更新手动 Placement 与可续传修复，保留全部未执行验收边界。
