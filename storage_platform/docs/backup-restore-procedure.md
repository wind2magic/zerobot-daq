# 冷备份与恢复流程

> 适用版本：三节点分布式引擎（Raft + RocksDB + 三副本 ChunkStore）。
> 本文只覆盖**停机冷备份**；热备份、增量备份与跨地域复制尚未提供。
> 工具：`sp-admin backup` / `sp-admin backup --verify` / `sp-admin restore`
> （须停机，取与服务同一把 `STORAGE_ROOT/instance.lock`）。
> 三节点整体演练的可复跑脚本：`python/tests/cluster_backup_restore_drill.py`（§6）。
> 关联文档：[distributed-operations.md](distributed-operations.md) §8、[release-acceptance.md](release-acceptance.md)。

## 1. 适用场景与边界

- 升级前回滚点、配置变更前保护点、节点替换/重建、灾难恢复演练。
- 冷备份要求**写入完全停止**：Raft 日志、RocksDB、ChunkStore 三者在运行期持续变化，
  运行中拷贝得到的副本不保证互相一致。
- 三节点集群的**最小可恢复单元是整个集群**：只备份一个节点无法恢复多数派语义。
  单节点备份仅用于该节点的离线诊断或节点替换，不能单独作为灾备。
- 备份目录与数据目录必须位于不同故障域（不同磁盘/主机/存储设备）。

## 2. 停机

1. 在每台节点上停止服务并确认进程退出：

```bash
sudo systemctl stop storage-server
systemctl is-active storage-server   # 期望 inactive
pgrep -a storage-server              # 期望无输出
```

2. 确认数据目录锁已释放（服务退出后 `instance.lock` 不再被持有）。若使用自定义部署，
   确认没有其它进程打开 `STORAGE_ROOT` 下的文件：

```bash
sudo lsof +D "$STORAGE_ROOT" 2>/dev/null | head
```

3. 记录停机时刻、各节点 `NODE_ID`、`CLUSTER_ID`、`CLUSTER_NODES` 与当前版本
   （用于恢复后核对）：

```bash
storage-server --version 2>/dev/null || true
git -C <repo> rev-parse HEAD
```

4. 备份前的停机自检：服务仍在运行时 `sp-admin backup` 会被实例锁挡住（退出码 **2**、
   stderr 提示"服务可能仍在运行"），不会留下半成品目录。演练实测见 §6（A6/A7）。

## 3. 备份

### 3.1 用 CLI（推荐）

对每个节点执行（`STORAGE_ROOT` 以实际部署为准，默认 `/var/lib/storage-platform`）。
**必须导出该节点的身份变量**——manifest 会记录它们，恢复时按它们核对：

```bash
export STORAGE_ROOT=/var/lib/storage-platform
export NODE_ID=node-1
export CLUSTER_ID=sp-cluster
# 三节点拓扑（备份本身不读它；整套变量一致导出，见 §7 约束 4）
export CLUSTER_NODES=node-1,node-2,node-3

str_stamp="$(date -u +%Y%m%dT%H%M%SZ)"
str_dst="/backup/storage-platform/${str_stamp}/${NODE_ID}"

sp-admin backup --output "$str_dst"                    # 退出 0，输出 OK backup=... files=N
sp-admin backup --verify "$str_dst"                    # 退出 0，输出 OK files=N bytes=M
```

判据：

- 两条命令退出码都是 0；
- `$str_dst/manifest.json` 存在，`format=sp-backup-v1`，`node_id` / `cluster_id`
  与本次导出的一致，`files` 非空，`total_bytes` 与 `du -sb` 同量级；
- `$str_dst/SHA256SUMS` 与 `FILES.tsv` 随备份一起保存（CLI 自动生成）；
- 备份目录**不在** `STORAGE_ROOT` 之内（CLI 直接拒绝，退出 2）。

备份内容：`meta/`（RocksDB 元数据）、`raft/`（Raft 日志与快照）、`chunks/`、
`trash/`、`bootstrap-audit.jsonl` 等；默认**不含** `staging/`（未完成装配），
需要保留时加 `--include-staging`。

### 3.2 无 CLI 时的等价手工流程

```bash
str_stamp="$(date -u +%Y%m%dT%H%M%SZ)"
str_dst="/backup/storage-platform/${str_stamp}/${NODE_ID}"
sudo mkdir -p "$str_dst"

# 优先 reflink（同文件系统、支持 CoW 时几乎零拷贝）；否则用 rsync。
sudo cp -a --reflink=auto "$STORAGE_ROOT/." "$str_dst/" 2>/dev/null || \
  sudo rsync -aHAX --numeric-ids "$STORAGE_ROOT/" "$str_dst/"

# 记录清单与校验和（在备份目录内生成，随备份一起保存）。
sudo sh -c "cd '$str_dst' && find . -type f -print0 | sort -z | xargs -0 sha256sum" \
  | sudo tee "$str_dst/SHA256SUMS" >/dev/null
sudo sh -c "cd '$str_dst' && find . -type f -printf '%P\t%s\n' | sort" \
  | sudo tee "$str_dst/FILES.tsv" >/dev/null
```

手工备份没有 manifest，因此**没有身份记录**；恢复前必须人工核对"这份备份来自哪个
节点、哪个 `CLUSTER_ID`"（CLI 的身份门禁只对带 `node_id`/`cluster_id` 的 manifest 生效）。

建议同时保存：

- `STORAGE_ROOT` 的 `df -h`、`du -sh` 输出；
- `/etc/sp/storage-server.env`（**脱敏后**；令牌/口令不得写入备份说明）；
- 当前部署的 `storage-server` 二进制与 `web-dist/`（或记录发布包版本）。

## 4. 备份一致性校验

在**备份目录**上执行，不触碰原数据：

```bash
cd "$str_dst"
sudo sha256sum -c SHA256SUMS          # 手工备份
sp-admin backup --verify "$str_dst"   # CLI 备份（退出 0 = 全部条目大小与摘要一致）
sudo wc -l FILES.tsv
```

判定标准：

- 校验和全部 `OK`，`FILES.tsv` 行数与 `SHA256SUMS` 行数一致；
- 备份期间服务确实处于停止状态（停机记录与备份开始/结束时间可对账）；
- 若任一文件读取失败或校验和不符，整份备份作废，重新停机备份。
  CLI 对篡改/截断的备份一律退出 **4**，且 `restore` 在写任何文件**之前**就失败
  （不创建目标目录；演练实测见 §6 B6/B7）。

## 5. 恢复

### 5.1 三节点集群整体恢复

1. 停止全部节点（同 §2），并确认没有节点仍在运行。
2. 将现有数据目录移开保留（不要直接删除，便于失败回退）：

```bash
sudo mv "$STORAGE_ROOT" "${STORAGE_ROOT}.failed.$(date -u +%Y%m%dT%H%M%SZ)"
sudo mkdir -p "$STORAGE_ROOT"
```

3. 从**该节点自己的**备份恢复（CLI 版本；`--force` 会自行把现场移开：**根目录与
   `instance.lock` 原地保留**，只把业务子项移到 `<STORAGE_ROOT>.failed.<stamp>`——
   恢复全程持有同一把实例锁，第二个进程/服务在此期间仍会被拒绝）：

```bash
export STORAGE_ROOT=/var/lib/storage-platform NODE_ID=node-1 CLUSTER_ID=sp-cluster
sp-admin restore --input "/backup/storage-platform/${str_stamp}/${NODE_ID}"
#   退出 0，输出 OK restored=<root> files=N bytes=M
#   身份错配 → 退出 2（跨节点/跨集群恢复被拒，见 §7 约束 3）
#   目标非空且未加 --force → 退出 3
```

   手工恢复（无 CLI）时按下式复制，并恢复属主/权限：

```bash
sudo cp -a --reflink=auto "$str_dst/." "$STORAGE_ROOT/"
sudo chown -R sp-storage:sp-storage "$STORAGE_ROOT"
sudo chmod 0750 "$STORAGE_ROOT"
```

4. 先启动**一个**节点，确认进程存活后再启动其余节点（单节点此时**必然**不就绪：
   三节点配置下凑不出多数派，`/health/ready` 持续非 200、无 Leader——这是预期行为，
   不是恢复失败；演练实测见 §6 C6）：

```bash
sudo systemctl start storage-server
curl -fsS http://127.0.0.1:8080/health/live    # 立即 200
curl -fsS http://127.0.0.1:8080/health/ready   # 多数派起来后才 200
```

5. 三节点全部启动后，核对：

   - `/health/ready` 在多数派恢复后返回 200；
   - `sp_raft_is_leader` 恰有一个节点为 1
     （`curl -s 127.0.0.1:8080/metrics | grep sp_raft_is_leader`）；
   - 抽样读取最近写入的对象/版本，确认数据可见且摘要一致；刚启动的 follower 在追平
     日志前读路径会返回 **503**（线性一致读依赖已应用的日志），等 `apply_lag` 归零后
     复查，不要把启动期 503 当成数据丢失；
   - 运行离线只读巡检（需停机，或对备份副本执行）。**三节点现场必须导出完整集群环境**，
     否则 `membership` 分项会拿单节点默认值比三节点 conf，误判 `drift`：

```bash
STORAGE_ROOT="$STORAGE_ROOT" NODE_ID=node-1 CLUSTER_ID=sp-cluster \
CLUSTER_NODES=node-1,node-2,node-3 \
CLUSTER_NODE_ENDPOINTS="node-1=10.0.0.11:7101,node-2=10.0.0.12:7101,node-3=10.0.0.13:7101" \
storage-server inspect-state
#  判据：退出 0；overall.status=healthy；membership.drift=false、voters 为三节点
```

6. 保留 `<STORAGE_ROOT>.failed.*` 至少一个维护周期，确认无异常后再清理。

### 5.2 单节点替换/重建

1. **先确认可用性，再停节点。** 在停止待替换节点之前，先确认其余节点仍满足多数派，且该节点
   承载的分片副本已通过 Placement 迁移/修复在他处可用——旧进程一旦停止就不再可达，不能指望
   它继续提供数据。确认完成后只停止待替换节点，其余节点保持运行。
2. 按 §3 备份待替换节点（用于诊断），但**不要**把该备份直接恢复到新节点后
   期望加入集群。新节点必须使用完整的 `CLUSTER_NODES` 配置并从集群重新同步。
3. **下面是历史同 ID 口径，不是 P5 推荐做法。** 早期流程让新节点使用空数据目录启动、由 Raft
   快照/日志追平；那只适用于原盘同 ID 场景（旧实例已停、ID 仍未被移除），且已列为历史演练。
   当前推荐的替换走**新身份**（见下方说明与 distributed-operations 的 P5 章节）；P5 流程**不允许**
   同 ID 空目录重建。
4. 若整集群不可用且只能依赖单节点备份，恢复后必须确认该节点能选出 Leader
   （三节点配置下需要至少两个节点有相同数据），否则按三节点整体恢复处理。

> **与"同 ID 空目录重建"的关系（历史口径澄清）。** 上方第 2 步早先写成"新节点必须使用**相同**的
> `NODE_ID` 与空数据目录重建"。那描述的是**历史演练**（`scripts/rebuild_empty_node_drill.record.md`，
> 回环三节点、基线与提交号见该记录）里的情形：本地数据损坏、节点以原 ID 回到原位置，靠 Raft
> 日志/快照追平。该记录仍是**历史证据**，不代表当前推荐的替换方式。
> 当前批准的方向是**以新身份替换**（新 `NODE_ID` + 新证书，旧节点先 `remove`、新节点以
> `RAFT_SEED_MODE=join-learner` 加入后再 promote），步骤见
> [distributed-operations「P5 已批准：以新身份替换节点」](distributed-operations.md)；该流程
> 已有**本机回环**门禁证据，但**尚**未做真实多机演练/生产上线，也不代表"同一主机可随意改写 ID"。
>
> **一旦旧 ID 已被移除（`remove`）或旧磁盘已清空，不得再用它启动任何服务实例**，也不得把旧备份
> 恢复到该 ID 名下期待"重新加入"。旧 ID 只作为历史记录保留；要回来只能走**新身份**流程
> （新 ID + 新证书）。P5 流程**不允许**同 ID 空目录重建；唯一允许的同 ID 用法是停机后以
> **原盘与原 `NODE_ID`** 重启既有实例（且该 ID 仍在集群中、旧实例确实已停、旧数据/凭据受控）。
> 这些前提缺一，同一 ID 就会出现两份状态。

## 6. 三节点停机备份/恢复演练（可复跑）

脚本：`python/tests/cluster_backup_restore_drill.py`（真实三节点 + 真实
`storage-server` + 真实 `sp-admin backup/restore`；动态端口、tmp 现场、
退出时清理进程与目录）。它把 §2–§5 的判据一次性跑完，任何一条不成立即以 1 退出。

### 6.1 运行

```bash
# 配置：必须启用节点 RPC（gRPC/Protobuf 可选依赖，缺了引擎按单节点构建）。
PKG_CONFIG_PATH="<rocksdb pc 目录>:<gRPC pc 目录>" \
  cmake -S . -B build-grpc -DCMAKE_PREFIX_PATH="<gRPC 前缀>" -DSP_ENABLE_NODE_RPC=ON
cmake --build build-grpc --target storage-server -j"$(nproc)"
# 配置日志里必须是 "节点 RPC: 启用"；默认 build/ 关闭 gRPC 时三节点直接起不来
# （engine.multi_node_requires_rpc，进程退出 1）。

# 运行（gRPC 装在非系统前缀时导出 LD_LIBRARY_PATH，否则 grpc_cpp_plugin 与运行时库
# 都加载不了）：
env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  LD_LIBRARY_PATH="<gRPC 前缀>/lib" \
  SP_TEST_SERVER_BIN="$PWD/build-grpc/storage-server" \
  python3 python/tests/cluster_backup_restore_drill.py
#   保留现场取证：加 SP_BACKUP_DRILL_KEEP=1（或 SP_BACKUP_DRILL_ROOT=<dir>）
#   显式配置的二进制不可用、或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出，不静默跳过
```

### 6.2 判据（脚本逐条打印 `PASS/FAIL`，末行 `ALL PASS` 才算通过）

| 编号 | 判据 | 观测点 |
| --- | --- | --- |
| A1–A2 | 三节点全部就绪，且 `sp_raft_is_leader=1` 的节点**恰一个** | `/health/ready`、`/metrics` |
| A3–A5 | 写入 96 KiB 对象（记录 SHA-256）+ 建包/版本/清单/发布；三节点读回正文逐字节一致 | HTTP 200 + 正文摘要 |
| A6–A7 | **运行中**的节点上 `sp-admin backup` 必须退出 2，且不留半成品目录 | CLI 退出码 + 目录 |
| B1–B2 | 三节点进程全部退出；没有进程仍把该目录当 `STORAGE_ROOT` | 进程退出 + `/proc/*/environ` 扫描 |
| B3–B5 | 每节点 `backup` 退出 0、manifest 的 `node_id`/`cluster_id` 正确、`--verify` 退出 0 | CLI 输出 |
| B6–B7 | 备份被篡改 → `--verify` 与 `restore` 都退出 4，且**不创建**恢复目标目录 | CLI 退出码 + 目录 |
| C1–C3 | 清空三个数据目录后逐节点恢复退出 0；恢复后每个文件的大小/SHA-256 与清单**逐项**一致 | manifest 对账 |
| C4 | 停机现场 `inspect-state` 退出 0、`overall=healthy`、`membership.drift=false`、voters 为三节点 | 报告分项 |
| C5 | 未导出集群拓扑时 `inspect-state` 判 `membership drift` 并退出 2（**约束**，见 §7 约束 4） | 报告分项 |
| C6 | 只启动一个恢复节点：8 秒内 `/health/ready` 始终非 200、无 Leader（单节点不足多数派） | 探测 |
| D1–D2 | 三节点启动后全部就绪且**恰一个** Leader | 探测 + `/metrics` |
| D3 | 三节点读回对象正文 SHA-256 与停机前一致 | 正文摘要 |
| D4 | 版本详情 `state=PUBLISHED`、清单摘要、清单条目（path/role/blob_id/size/sha256）、时间戳与停机前逐字段一致 | 版本 GET |
| D5 | 包列表（元数据索引）仍包含恢复前的包 | 列表 GET |
| D6 | `sp_raft_apply_lag=0` 且 `applied_index` 不低于停机前（变更记录未丢） | `/metrics` |
| E1–E2 | 恢复节点用**错** `CLUSTER_ID`：该节点不得就绪、多数派仍可读数据；改回正确值后恢复就绪 | 探测 + 读对象 |
| E3–E4 | **恢复身份门禁**：用 node-1 的备份恢复到 node-2 身份、或用其它 `CLUSTER_ID` 恢复，都退出 2 且不建目标目录 | CLI 退出码 + 目录 |

### 6.3 本次实测记录

```text
日期（UTC）：        2026-10-19T20:30Z（+08:00 2026-10-20 04:30）
演练/实际：          演练（单机多进程模拟三节点，回环 + 动态端口）
二进制：             build-grpc/storage-server（RelWithDebInfo，节点 RPC 启用，基线 23a2b9d）
停机开始 → 备份结束： 全部停止 0.25s（另两次 0.34/0.68s）；三节点备份 + 自校验 0.52s；
                     三节点各 22 个文件，备份 348 447 / 349 687 / 349 690 字节
                     （合计约 1.05 MB）
数据规模：           1 个对象 98 314 字节（96 KiB，sha256 195823de…7ac7）+
                     1 包 / 1 版本 / 1 清单（digest 5b98c997…9142）+ 发布
恢复范围：           三节点整体（各自从自己的备份恢复；清空后目录已删，未用 --force）
恢复耗时：           开始清空 → 三节点就绪且恰一 Leader 10.69s，其中含 C6 的 8 秒
                     故意等待（纯清空 + 恢复 + 启动约 2.7s）；
                     全流程（含负例）27.58s（另两次 27.05s / 27.99s）
数据核对：           三节点读回正文 sha256 一致；版本详情逐字段一致；包列表命中；
                     apply_lag=0；applied_index 7 → 21；inspect-state 三节点 exit 0、
                     overall=healthy、drift=false、voters=node-1/2/3
备份路径与校验结果： backup --verify 三节点均 exit 0（OK files=22 bytes=…）
异常与处置：         见 §7：三节点演练需 gRPC 构建；恢复后 follower 追平前读 503（加收敛
                     窗口后稳定）；离线巡检需导出完整集群拓扑
结论：               可回滚；三节点整体恢复流程可用（45/45 判据 PASS，exit 0）
```

判别性证据（判据会真的失败，不是摆设）：

- **改动前的失败基线**（`sp_admin/backup.py` 尚未做身份门禁时）同一脚本
  `exit=1`、5 项失败：`B4`×3（manifest 无 `cluster_id`）、`E3`、`E4`
  （用 node-1 的备份恢复到 node-2 身份仍然 `exit=0`——静默接受）。
- **突变体**：把"逐节点恢复"改成故意漏恢复 node-2 → `exit=1`，
  `C3 node-2`（文件缺失）、`C4 node-2`（`exit=1 overall=incomplete`）、
  `D1`（node-2 启动即退出）全部报错。
- 篡改备份的字节后 `backup --verify` 与 `restore` 都退出 4（B6/B7），说明
  "恢复成功"不是只看返回码。

## 7. 约束

以下边界来自实现与本次演练实测；不按约束操作会得到"看起来成功、实际不可用"的结果。

1. **必须全停**：`backup`/`restore` 取 `STORAGE_ROOT/instance.lock` 的同一把 flock，
   服务仍在运行时退出 **2**（实测 A6）。备份期间也必须保持停机，否则拷到的是不一致现场。
2. **恢复以节点为单位，但必须整集群一起恢复**：单节点备份无法提供多数派语义。只恢复
   一个节点就启动，`/health/ready` 会一直是 503、没有 Leader（实测 C6）；三节点都恢复
   后才可能选出 Leader。
3. **同一 `NODE_ID` / 同一 `CLUSTER_ID`**：manifest 记录备份时的 `node_id` /
   `cluster_id`，`restore` 与当前环境比对，不一致退出 **2** 且不创建目标目录
   （实测 E3/E4）。确属节点改名/集群迁移演练时显式设
   `SP_ALLOW_RESTORE_IDENTITY_MISMATCH=1`（降级为警告）。备份时未导出这两个变量的
   旧备份没有身份可核，`restore` 打印提示后继续。
   运行期同样要求全集群 `CLUSTER_ID` 一致：错配的节点永远不就绪（实测 E1），
   其余多数派仍可读数据。
4. **离线子命令要导出完整集群环境**：`inspect-state` 读的是环境配置；三节点现场只给
   `STORAGE_ROOT` 时 `membership` 会拿单节点默认值比三节点 conf，判 `drift` 并退出
   **2**（实测 C5）。必须同时导出 `NODE_ID` / `CLUSTER_ID` / `CLUSTER_NODES` /
   `CLUSTER_NODE_ENDPOINTS`。
5. **三节点演练/生产必须用启用节点 RPC 的二进制**：默认 `build/`（无 gRPC）启动三节点
   直接失败：`engine.multi_node_requires_rpc`、进程退出 1。用 `build-grpc/` 一类构建；
   gRPC 装在非系统前缀时同时导出 `LD_LIBRARY_PATH`（否则 `grpc_cpp_plugin` / 运行时库
   加载失败）。
6. **备份目录位置**：不能位于 `STORAGE_ROOT` 之内，也不能包含 `STORAGE_ROOT`（退出 2）。
7. **恢复目标**：默认拒绝非空目录（退出 **3**）；`--force` 会把业务子项移到
   `<STORAGE_ROOT>.failed.<stamp>` 再恢复（**根目录与 `instance.lock` 原地保留**，整个
   恢复生命周期持有同一把实例锁，复制期间第二个 CLI/服务仍被拒绝），失败时保留现场可
   手工回滚（复制/落盘失败退出 **5**，清单内容校验失败退出 **4**）。
   备份校验按清单**声明的类型**逐条核对：声明普通文件而实际是符号链接、链接目标与清单
   不一致或链接悬空，一律退出 **4**，不再"跳过符号链接、计 0 字节仍报成功"。
8. **`staging/` 默认不进备份**：恢复后未完成的分片装配不会回来（重传即可）；需要保留
   现场时用 `--include-staging`。
9. **启动顺序**：先起一个节点确认 `/health/live`，再起其余；三节点都 `ready` 后核对
   `sp_raft_is_leader` 恰一个。恢复后 follower 追平前读路径返回 503 属正常，判据应看
   `apply_lag` 归零后的抽样读与摘要。
10. **节点端点表**：`CLUSTER_NODE_ENDPOINTS` 来自配置（不在快照里）。整体恢复时整集群
    必须给出同一份节点表；端口可以变，但必须所有节点同时改（源码检查，未单独实测）。

## 8. 恢复演练记录模板

每次演练/实际恢复在 `docs/` 或运维记录中保留以下字段：

```text
日期（UTC）：
演练/实际：
备份时间窗：            停机开始 → 备份结束
节点与版本：
备份路径与校验结果：    sp-admin backup --verify 退出码 / sha256sum -c 通过/失败
恢复范围：              三节点整体 / 单节点
恢复耗时：              开始 → 多数派就绪
数据核对：              抽样对象/版本、apply_lag、inspect-state 退出码与分项
异常与处置：
结论：                  可回滚 / 存在残余风险（写明）
```

## 9. 已知限制

- 备份期间必须停机，RPO 为停机时刻，RTO 取决于数据量与恢复演练结果（本次 96 KiB
  数据规模下全流程约 27s，可作为量级参考，不代表生产规模）；
- `sp-admin backup` / `restore` 只做文件级复制与校验，**没有**自动备份调度与保留策略，
  需由外部备份系统按本文流程调用；
- 备份不含外部原始数据（采集端 MCAP/HDF5/MP4 的源文件），恢复前需确认源数据仍在；
- 成员变更尚未提供在线 RPC，节点替换/扩容流程仍受静态 `CLUSTER_NODES` 约束；
- 身份门禁只覆盖"manifest 里记录了 `node_id` / `cluster_id` 且当前环境导出了对应
  变量"的情形；手工备份（无 manifest）或未导出变量的现场仍需人工核对来源。
