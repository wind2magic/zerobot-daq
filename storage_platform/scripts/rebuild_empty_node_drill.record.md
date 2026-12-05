# 空目录重建节点演练记录（节点本地数据不可用后以空目录重建）

> **历史记录（仅作证据，不描述当前推荐做法）。** 本记录是回环环境、**同一 `NODE_ID` 空目录重建**
> 的历史演练结论，基线与提交号见下；它**不**证明当前"以新身份替换节点"的流程，也不代表
> 可以在任意主机上改写 `NODE_ID` 后"重建"一个既有成员。
>
> - 当前批准方向是**新身份替换**（新 `NODE_ID` + 新证书）：旧节点先 `remove`，新节点以
>   `RAFT_SEED_MODE=join-learner`（全新空 Raft 目录、`CLUSTER_NODES` = 当前 voter + 新自身）
>   加入，追平后再 promote；步骤见
>   `docs/distributed-operations.md`「P5 已批准：以新身份替换节点」，该流程**尚未**在真实多机演练。
> - 已播种节点重启以磁盘持久化成员配置为准：沿用原 `NODE_ID` 与原数据目录，不得用空白
>   `bootstrap` 环境"重新组建"。若沿用同 ID 空目录重建，必须先停旧实例、保护旧数据与凭据，
>   并确认该 ID 仍是集群成员，否则会出现同一 ID 的两份状态。
> - 停机做离线队列/重启前，须确认**剩余节点仍满足多数派**；旧二进制消费到新的 P5 队列 op
>   可能 fail-stop（未验证），混跑/回退不支持。
> - 本节以下内容保持原样，均为**历史证据**，未按当前流程重跑。

- 任务：把「节点本地数据不可用 → 用原本应有的数据来源把节点重新拉起来」从
  「未验证」变成「已演练并有可重复脚本」。
- 分支 / 基线：`feature/rv-o-rebuild-drill`，基线 `dev/store` = `be58617`。
- 二进制：本工作树 `build-grpc/storage-server`（cmake 配置输出
  `节点 RPC: 启用（grpc++ 1.86.0-dev）`）。
- 演练脚本：[`scripts/rebuild_empty_node_drill.py`](rebuild_empty_node_drill.py)。
- 环境隔离：所有节点数据目录与日志都在 `/tmp/sp-rebuild-drill/` 下，脚本结束时删除；
  脚本按数据根路径精确清点并结束自己起的 `storage-server`（不触碰别人的进程）。

判据与结论：**53 条 PASS / 0 FAIL**，三个场景全通过（`--case all`，退出码 0）。脚本任一条
FAIL 即以非零退出；缺三节点能力时以 2 退出并说明原因，不静默跳过（见"失败路径"一节）。

## 结论（每条都对应下面的原文证据）

1. **流程可用、可自愈，不需要人工放快照。** 三种情形都恢复成功：
   - `snapshot`（Leader 已有快照、日志已压缩）：空目录节点经 **InstallSnapshot** 拿到
     Leader 在 index 108 的快照（Leader 日志 `engine.raft_snapshot_installed_remote`
     peer=node-2、snapshot_index=108、chunked=false），再追日志；启动→`/health/ready`
     200 实测 **1.02 s**，追平耗时 **7.06 s**（读数受 2 s 指标刷新粒度限制）。
   - `log-only`（Leader 无快照、日志完整）：Leader 侧**没有**任何 InstallSnapshot 事件，
     空目录节点仍从 index 1 的日志复制追平（本地 `snapshot_index=0`，就绪 1.02 s）。
   - `rebootstrap`（按文档先重新引导）：同样自愈；重新引导的两条命令经本节点
     `admin_queue` 由引擎经 Raft 提交（Leader `commit_index` 40→42，队列
     `sp_admin_queue_pending` 排空到 0），不产生重复项目，1.22 s 就绪。
2. **与文档不一致（以实现为准）**：`docs/distributed-operations.md`「节点替换」一节写着
   "引导写入的项目/令牌/用户不在 Raft 日志里，重建节点启动前需按 §2.1 用相同显式值重新引导
   （推导，待验证）"。在本基线 **已不成立**：`bootstrap-*` 只把命令写入本节点
   `admin_queue/<seq>`（与 Raft 同库、独立键空间、**不进快照**），由运行中的引擎经 Raft
   提交生效（`src/engine/bootstrap.cpp:56-85`、
   `src/engine/distributed_engine.cpp:1480-1570`）。
   证据：`log-only` 场景里空目录节点**没有**做任何重新引导，仍能用项目令牌在**本节点**
   读到对象正文（200、102400 B 逐字节一致），且停服后 `bootstrap-list-projects --json`
   显示项目记录已在本地。
   附带两点语义变化：① `bootstrap-*` 的语义变成"已受理/入队"（`--json` 返回
   `status=QUEUED`），不再是"已写入本地状态机"；② `ready()` 有队列门控——本节点队列非空
   时 `/health/ready` 不会 200，所以"先引导、再启动"仍然安全且幂等（`rebootstrap` 场景
   验证），但运维上更简单的是**不重新引导**、直接空目录启动。
3. **块数据与元数据是两条独立时间线**：空目录节点的元数据经 InstallSnapshot/日志复制回来，
   本地块文件则靠修复巡检从其它副本拉回（日志 `engine.repair_chunk_restored`
   source=node-3，`sp_chunks_repaired_total=1`），演练在
   `EXPIRE_SWEEP_SECONDS=2`/`GC_GRACE_SECONDS=2` 下约 2 s 内完成；恢复期间该节点读对象
   仍然成功（副本回退读）。
4. **判据要用 Leader 侧证据**：空目录节点追平后会**自行导出一份新快照**（`inspect-state`
   里重建节点 `snapshot_index=180`，比 Leader 的 108 大；其日志有自己的
   `engine.raft_snapshot index=180`），因此"重建节点 snapshot_index > 0"不能证明它安装过
   快照。路径判定必须取 **Leader** 日志的 `engine.raft_snapshot_installed_remote`
   （含 peer 与 snapshot_index）。
5. **启动瞬态告警**：三节点启动时每个节点各出现若干条
   `engine.admin_queue_version_gated`（cv=2 能力协商尚未收敛），约 1 s 内消失，不影响就绪
   （三节点都在 1 s 左右 `/health/ready` 200）。不是重建流程的缺陷，但运维读日志时会看到。
6. **指标粒度**：`sp_raft_*` 由维护循环刷新（默认最长滞后 `EXPIRE_SWEEP_SECONDS`，演练里
   2 s），所以"恢复耗时/追平耗时"有 ±2 s 粒度；`inspect-state`（停服后离线读）无此滞后。

## 未覆盖 / 存疑

- 清空的是**整个数据目录**（更彻底，覆盖"目录被清空/为空"的最坏情形）；文档写的
  "清空 `meta/` + `raft/`、保留 `chunks/`"没有单独演练。代码分析：孤儿块回收只遍历
  `meta` CF 的 `chunk/` 记录（`reclaimOrphans`），空 meta 不会把本地块文件判成孤儿，
  但**未实测**。
- 未演练"被重建的正是 Leader"（本次固定重建一个 Follower，避免选举噪声）。
- 未演练大快照：本构建 `SNAPSHOT_SEND_FORMAT=2`，走整份 JSON 的旧 InstallSnapshot
  （日志 `chunked=false`）；分块 v3（format:3）路径未覆盖。
- 未演练真实磁盘坏道（"目录被清空"与"块文件损坏"是两种故障；后者由 scrubber 覆盖，
  见 `python/tests/cluster_smoke.py`）。

## 建议补进 docs/distributed-operations.md 的要点（本任务不改 docs/，交给文档负责人）

1. 「节点替换」一节把"**未经演练**"改为"已演练"，并指向
   `scripts/rebuild_empty_node_drill.py` 与本记录。
2. 修正/删除"引导写入的项目、令牌、用户不在 Raft 日志里，重建节点启动前需重新引导"：
   本基线 `bootstrap-*` 经 `admin_queue` + Raft 生效，空目录节点无需人工重新引导；
   若要按老经验预先重新引导，用相同显式 `--id/--token` 仍安全且幂等，且
   `/health/ready` 会一直 503 到队列排空（写进"预期现象"，避免误判故障）。
3. 补"判据"：路径证据看 **Leader** 日志 `engine.raft_snapshot_installed_remote`
   （peer、snapshot_index、chunked），不要用重建节点自身的 `engine.raft_snapshot` 或
   `inspect-state.snapshot_index`——那可能是它追平后自行导出的快照。
4. 补"两条时间线"：元数据（Raft 快照/日志）与块副本（修复巡检）分别恢复，验收要同时看
   `sp_raft_applied_index == Leader commit_index` 与本地块文件 /
   `sp_chunks_repaired_total`。
5. 补"验收清单"：① 重建节点 `applied_index` 追平 Leader `commit_index`；② 经**该节点**
   用项目令牌读一个对象、逐字节一致；③ 停服后 `bootstrap-list-projects --json` 与其它
   节点一致；④ 其它节点全程就绪、Leader 未变；⑤ 重建后新写入的对象三节点可读。
6. 保留"以相同 node_id、空数据目录重建"的操作步骤（停机 → 清空目录 → 相同 node_id/端点
   启动），并注明 `chunks/` 是否清空未实测、`GC_GRACE_SECONDS` 较大时块恢复更慢。

## 复现步骤

```bash
export PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig:$HOME/opt/sp-grpc/lib/pkgconfig
export LD_LIBRARY_PATH=$HOME/opt/sp-grpc/lib:$LD_LIBRARY_PATH
cmake -S . -B build-grpc -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
  -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h \
  -DSP_PROTOC=$HOME/opt/sp-grpc/bin/protoc \
  -DSP_GRPC_CPP_PLUGIN=$HOME/opt/sp-grpc/bin/grpc_cpp_plugin \
  -DProtobuf_INCLUDE_DIR=$HOME/opt/sp-grpc/include \
  -DProtobuf_LIBRARY_RELEASE=$HOME/opt/sp-grpc/lib/libprotobuf.so \
  -DProtobuf_PROTOC_LIBRARY_RELEASE=$HOME/opt/sp-grpc/lib/libprotoc.so \
  -DProtobuf_PROTOC_EXECUTABLE=$HOME/opt/sp-grpc/bin/protoc \
  -Dprotobuf_MODULE_COMPATIBLE=ON          # 配置输出应有「节点 RPC: 启用」
cmake --build build-grpc -j8

env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
  python3 scripts/rebuild_empty_node_drill.py --case all    # 退出码 0 = 全部 PASS
```

## 失败路径（缺三节点能力时明确失败，不静默跳过）

- 无效 `SP_TEST_SERVER_BIN`：`FATAL SP_TEST_SERVER_BIN 指向不可用路径：...`，exit=2。
- 仓库里没有 `build-grpc/storage-server` 且未设置 `SP_TEST_SERVER_BIN`：`FATAL 未找到
  storage-server：请显式设置 SP_TEST_SERVER_BIN=<abs>/build-grpc/storage-server
  （三节点演练需要启用节点 RPC 的构建）。`，exit=2。
- 非 gRPC 构建（只读借用主工作树 `build/storage-server` 验证，未改动主工作树）：节点以
  `engine.multi_node_requires_rpc` 拒绝启动，脚本打印
  `FATAL 本构建未启用节点 RPC（engine.multi_node_requires_rpc）...`，exit=2。原文：

```text
storage-server: /home/user/zerobot/daq/storage_platform/build/storage-server
演练临时根: /tmp/sp-rebuild-drill

=== 场景 log-only（SNAPSHOT_THRESHOLD=10000000）===
FATAL 本构建未启用节点 RPC（engine.multi_node_requires_rpc）：三节点演练需要启用 gRPC 的构建，请用 build-grpc/storage-server
已删除临时目录 /tmp/sp-rebuild-drill
```

## 单场景补充记录（snapshot，最终运行 `--case all` 的现场原文）

空目录重建后的 Leader（node-1）日志：InstallSnapshot 安装成功，peer=node-2、snapshot_index=108、chunked=false。

```
{"chunked":false,"event":"engine.raft_snapshot_installed_remote","level":"info","node_id":"node-1","peer":"node-2","snapshot_index":108,"ts":"2026-10-16T05:13:43Z"}
```

同一轮重建节点（node-2）重启后的关键日志（快照索引从 0 起步 → 收到快照与日志 → 自行导出 index=180 的快照 → 块经修复巡检从 node-3 拉回）：

```
{"commit_index":0,"event":"engine.raftlog_open","last_applied":0,"level":"info","node_id":"node-2","snapshot_index":0,"term":0,"ts":"2026-10-16T05:13:42Z"}
{"chunk_id":"27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0","event":"engine.repair_chunk_restored","level":"info","node_id":"node-2","source":"node-3","ts":"2026-10-16T05:13:44Z"}
{"event":"engine.raft_snapshot","index":180,"level":"info","node_id":"node-2","term":1,"ts":"2026-10-16T05:13:44Z"}
```

## 执行记录原文（`--case all`，53 PASS / 0 FAIL，退出码 0）

```
storage-server: /home/user/zerobot/daq/sp-rv-o-rebuild-drill/build-grpc/storage-server
演练临时根: /tmp/sp-rebuild-drill

=== 场景 snapshot（SNAPSHOT_THRESHOLD=100）===
PASS 阶段1 三节点全部 /health/ready=200
PASS 阶段1 集群选出唯一 Leader
  · Leader=node-1，其它节点为 Follower
  · 三节点 /health/ready 状态码：{'node-1': 200, 'node-2': 200, 'node-3': 200}
PASS 阶段2 经 Leader 写入对象：{'blob_id': 'a1903bb83e2586a3324463d8c628aa3a', 'package_id': '2cd9467d1cddf7ff0b3552585e9b52a3', 'version': 1, 'manifest_digest': 'e8c82edb37c418fc21e3af2cecdcac568b9a34693be8e0a051976d911926646c'}
  · 对象 blob_id=a1903bb83e2586a3324463d8c628aa3a 数据包=2cd9467d1cddf7ff0b3552585e9b52a3 版本=1 内容 sha256=27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0
PASS 阶段2 三节点读回对象逐字节一致（node-1=200/102400B/一致，node-2=200/102400B/一致，node-3=200/102400B/一致）
  · 填充 160 个数据包：commit_index 7→174；各节点 engine.raft_snapshot 次数={'node-1': 1, 'node-2': 1, 'node-3': 1}
PASS 阶段3 三节点均已导出快照（Leader 具备向空目录节点发 InstallSnapshot 的条件）
  · 重建前 Leader commit_index=180
  · 重建节点=node-2（Follower）；清空前目录内容=['bootstrap-audit.jsonl', 'chunks', 'instance.lock', 'meta', 'raft', 'staging', 'trash']；清空后=[]
PASS 阶段4 被重建节点数据目录已清空（空目录启动）
PASS 阶段5 重建节点 node-2 在 --ready-timeout=90s 内就绪（实测 1.02s 首次 200）
  · 恢复耗时：启动→/health/ready 200 = 1.02s（含队列排空与追平窗口）
  · 重建节点 sp_admin_queue_pending=指标未发布（本节点队列为空时消费器不置位）
PASS 阶段6 Leader 未变（重建前 node-1，重建后 node-1）
  · 重建节点 applied_index=180，Leader commit_index=180，追平耗时=7.06s
PASS 阶段6 重建节点 applied_index 追平 Leader 的 commit_index
  · 重建后 Leader commit_index=180（重建前 180）
PASS 阶段7 经重建节点用项目令牌读取对象逐字节一致（200，102400 字节）——证明本地令牌/项目记录与对象元数据均已恢复
PASS 阶段7 其它节点全程就绪：['node-1', 'node-3']
PASS 阶段7 重建后新写入的对象三节点逐字节可读（含重建节点）
  · 重建节点本地块文件 node-2/chunks/27/78/27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0.chunk 存在=True；sp_chunks_repaired_total=1
PASS 阶段8 重建节点经修复巡检重新持有块副本（本地块文件出现）
  · 日志事件计数：{'Leader 侧 InstallSnapshot 安装成功（engine.raft_snapshot_installed_remote）': 1, 'Leader 侧快照导出（engine.raft_snapshot）': 2, '重建节点侧快照恢复失败类事件': 0, '重建节点侧 apply 停止（engine.raft_apply_failed）': 0, '重建节点侧 append 落盘失败（engine.raft_append_persist_failed）': 0}
PASS 阶段9 重建节点无快照恢复失败/apply 停止/append 落盘失败事件
PASS 阶段9 Leader 侧确有 InstallSnapshot 安装成功事件（1 次）
  · inspect-state raft_log（停服后各节点本地状态）：{'node-1': {'snapshot_index': 108, 'last_index': 193, 'last_applied': 193, 'install_pending': False}, 'node-2': {'snapshot_index': 180, 'last_index': 193, 'last_applied': 193, 'install_pending': False}, 'node-3': {'snapshot_index': 108, 'last_index': 193, 'last_applied': 193, 'install_pending': False}}
PASS 阶段10 旁证：重建节点本地 snapshot_index=180 > 0（是否来自安装以阶段9 的 Leader 侧事件为准；空目录节点也可能在追平后自行导出）
  · bootstrap-list-projects（各节点本地已应用状态）：{'node-1': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-2': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-3': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']}
PASS 阶段10 各节点本地项目集合一致且等于 ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']
--- 场景 snapshot 结束：全部 PASS

=== 场景 log-only（SNAPSHOT_THRESHOLD=10000000）===
PASS 阶段1 三节点全部 /health/ready=200
PASS 阶段1 集群选出唯一 Leader
  · Leader=node-1，其它节点为 Follower
  · 三节点 /health/ready 状态码：{'node-1': 200, 'node-2': 200, 'node-3': 200}
PASS 阶段2 经 Leader 写入对象：{'blob_id': '7a2410ac6f1658e848ff8b8fd83192a4', 'package_id': '0b070fcffa0311411ed9d6d2e718dae5', 'version': 1, 'manifest_digest': '7479634940f54c3083433f785396fe6c32750a83938332e6321e4557b9bce1aa'}
  · 对象 blob_id=7a2410ac6f1658e848ff8b8fd83192a4 数据包=0b070fcffa0311411ed9d6d2e718dae5 版本=1 内容 sha256=27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0
PASS 阶段2 三节点读回对象逐字节一致（node-1=200/102400B/一致，node-2=200/102400B/一致，node-3=200/102400B/一致）
  · 填充 20 个数据包：commit_index 7→7；各节点 engine.raft_snapshot 次数={'node-1': 0, 'node-2': 0, 'node-3': 0}
PASS 阶段3 三节点均未导出快照（日志完整，重建节点只能从 index 1 重放）
  · 重建前 Leader commit_index=40
  · 重建节点=node-2（Follower）；清空前目录内容=['bootstrap-audit.jsonl', 'chunks', 'instance.lock', 'meta', 'raft', 'staging', 'trash']；清空后=[]
PASS 阶段4 被重建节点数据目录已清空（空目录启动）
PASS 阶段5 重建节点 node-2 在 --ready-timeout=90s 内就绪（实测 1.02s 首次 200）
  · 恢复耗时：启动→/health/ready 200 = 1.02s（含队列排空与追平窗口）
  · 重建节点 sp_admin_queue_pending=指标未发布（本节点队列为空时消费器不置位）
PASS 阶段6 Leader 未变（重建前 node-1，重建后 node-1）
  · 重建节点 applied_index=40，Leader commit_index=40，追平耗时=7.07s
PASS 阶段6 重建节点 applied_index 追平 Leader 的 commit_index
  · 重建后 Leader commit_index=40（重建前 40）
PASS 阶段7 经重建节点用项目令牌读取对象逐字节一致（200，102400 字节）——证明本地令牌/项目记录与对象元数据均已恢复
PASS 阶段7 其它节点全程就绪：['node-1', 'node-3']
PASS 阶段7 重建后新写入的对象三节点逐字节可读（含重建节点）
  · 重建节点本地块文件 node-2/chunks/27/78/27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0.chunk 存在=True；sp_chunks_repaired_total=1
PASS 阶段8 重建节点经修复巡检重新持有块副本（本地块文件出现）
  · 日志事件计数：{'Leader 侧 InstallSnapshot 安装成功（engine.raft_snapshot_installed_remote）': 0, 'Leader 侧快照导出（engine.raft_snapshot）': 0, '重建节点侧快照恢复失败类事件': 0, '重建节点侧 apply 停止（engine.raft_apply_failed）': 0, '重建节点侧 append 落盘失败（engine.raft_append_persist_failed）': 0}
PASS 阶段9 重建节点无快照恢复失败/apply 停止/append 落盘失败事件
PASS 阶段9 Leader 侧无 InstallSnapshot 事件（Leader 未压缩日志，空目录节点靠从 index 1 的日志复制追平）
  · inspect-state raft_log（停服后各节点本地状态）：{'node-1': {'snapshot_index': 0, 'last_index': 53, 'last_applied': 53, 'install_pending': False}, 'node-2': {'snapshot_index': 0, 'last_index': 53, 'last_applied': 53, 'install_pending': False}, 'node-3': {'snapshot_index': 0, 'last_index': 53, 'last_applied': 53, 'install_pending': False}}
PASS 阶段10 旁证：重建节点本地 snapshot_index=0（阈值已顶到上限，既未安装也未导出过快照，状态全部来自日志复制）
  · bootstrap-list-projects（各节点本地已应用状态）：{'node-1': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-2': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-3': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']}
PASS 阶段10 各节点本地项目集合一致且等于 ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']
--- 场景 log-only 结束：全部 PASS

=== 场景 rebootstrap（SNAPSHOT_THRESHOLD=10000000，先重新引导）===
PASS 阶段1 三节点全部 /health/ready=200
PASS 阶段1 集群选出唯一 Leader
  · Leader=node-1，其它节点为 Follower
  · 三节点 /health/ready 状态码：{'node-1': 200, 'node-2': 200, 'node-3': 200}
PASS 阶段2 经 Leader 写入对象：{'blob_id': '0241fc50463901d89869c93c0df98e33', 'package_id': '7f0cd3f34c808c58d6b5e7453026b9a2', 'version': 1, 'manifest_digest': 'b8f7817e605d5c741728625bee88d457c6b59ec6d36387dec3f85202e29a3446'}
  · 对象 blob_id=0241fc50463901d89869c93c0df98e33 数据包=7f0cd3f34c808c58d6b5e7453026b9a2 版本=1 内容 sha256=27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0
PASS 阶段2 三节点读回对象逐字节一致（node-1=200/102400B/一致，node-2=200/102400B/一致，node-3=200/102400B/一致）
  · 填充 20 个数据包：commit_index 7→7；各节点 engine.raft_snapshot 次数={'node-1': 0, 'node-2': 0, 'node-3': 0}
PASS 阶段3 三节点均未导出快照（日志完整，重建节点只能从 index 1 重放）
  · 重建前 Leader commit_index=40
  · 重建节点=node-2（Follower）；清空前目录内容=['bootstrap-audit.jsonl', 'chunks', 'instance.lock', 'meta', 'raft', 'staging', 'trash']；清空后=[]
PASS 阶段4 被重建节点数据目录已清空（空目录启动）
  · 阶段5 已用相同显式 project_id=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa 与相同令牌重新引导（命令进入本节点 admin_queue，待启动后经 Raft 提交）
PASS 阶段5 重建节点 node-2 在 --ready-timeout=90s 内就绪（实测 1.22s 首次 200）
  · 恢复耗时：启动→/health/ready 200 = 1.22s（含队列排空与追平窗口）
  · 重建节点 sp_admin_queue_pending=0
PASS 阶段5 重新引导入队的命令已经 Raft 提交完毕（队列排空；/health/ready 的队列门控保证队列非空时不会就绪）
PASS 阶段6 Leader 未变（重建前 node-1，重建后 node-1）
  · 重建节点 applied_index=42，Leader commit_index=42，追平耗时=2.25s
PASS 阶段6 重建节点 applied_index 追平 Leader 的 commit_index
  · 重建后 Leader commit_index=42（重建前 40）
PASS 阶段6 重新引导的两条命令（建项目 + 签令牌）确实经 Raft 追加并提交（commit_index 40→42）
PASS 阶段7 经重建节点用项目令牌读取对象逐字节一致（200，102400 字节）——证明本地令牌/项目记录与对象元数据均已恢复
PASS 阶段7 其它节点全程就绪：['node-1', 'node-3']
PASS 阶段7 重建后新写入的对象三节点逐字节可读（含重建节点）
  · 重建节点本地块文件 node-2/chunks/27/78/27783e87963a4efb6829b531c9ba57b44f45797f6770bd637fbf0d807cbdbae0.chunk 存在=True；sp_chunks_repaired_total=1
PASS 阶段8 重建节点经修复巡检重新持有块副本（本地块文件出现）
  · 日志事件计数：{'Leader 侧 InstallSnapshot 安装成功（engine.raft_snapshot_installed_remote）': 0, 'Leader 侧快照导出（engine.raft_snapshot）': 0, '重建节点侧快照恢复失败类事件': 0, '重建节点侧 apply 停止（engine.raft_apply_failed）': 0, '重建节点侧 append 落盘失败（engine.raft_append_persist_failed）': 0}
PASS 阶段9 重建节点无快照恢复失败/apply 停止/append 落盘失败事件
PASS 阶段9 Leader 侧无 InstallSnapshot 事件（Leader 未压缩日志，空目录节点靠从 index 1 的日志复制追平）
  · inspect-state raft_log（停服后各节点本地状态）：{'node-1': {'snapshot_index': 0, 'last_index': 55, 'last_applied': 55, 'install_pending': False}, 'node-2': {'snapshot_index': 0, 'last_index': 55, 'last_applied': 55, 'install_pending': False}, 'node-3': {'snapshot_index': 0, 'last_index': 55, 'last_applied': 55, 'install_pending': False}}
PASS 阶段10 旁证：重建节点本地 snapshot_index=0（阈值已顶到上限，既未安装也未导出过快照，状态全部来自日志复制）
  · bootstrap-list-projects（各节点本地已应用状态）：{'node-1': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-2': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'], 'node-3': ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']}
PASS 阶段10 各节点本地项目集合一致且等于 ['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa']
--- 场景 rebootstrap 结束：全部 PASS
保留临时目录 /tmp/sp-rebuild-drill（SP_DRILL_KEEP=1）

=== 汇总 ===
snapshot: ALL PASS
log-only: ALL PASS
rebootstrap: ALL PASS

ALL PASS
```
