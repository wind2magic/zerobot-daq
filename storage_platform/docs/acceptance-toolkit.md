# 外部条件验收工具与操作规程（acceptance toolkit）

本文把当前**无法在本机闭环、缺的是资源而不是代码**的验收门槛，整理成拿到资源后可直接执行的
工具与操作规程。它**不是验收通过记录**：截至 2026-12-07，下列真实目标环境门槛仍未执行，
本文只描述“怎么执行、看什么、如何留证”。§5.5 的本机证据仍按 2026-10-20 原样保留；
§5.6 只补当前本机模拟配方，不更新本文的状态结论。任何“PASS”都只对当次命令、当次拓扑和
当次 commit 成立；本机通过不能外推为跨机、容量或 RPO/RTO 结论。

## 0. 门槛与当前状态

| 门槛 | 当前状态 | 已有工具/入口 | 缺什么 |
|---|---|---|---|
| G4 目标主机部署探针 | **未执行**（目标机）；本机自检 FAIL=5 / 退出 1（§1.3） | `scripts/probe_deploy_host.sh` | 真实目标主机、服务账号、systemd 单元、证书 |
| 跨机三节点演练 | **未执行**（真实三台机） | 单机多进程脚本（见 §2.1） | 三台主机、真实网络、节点证书、故障注入权限 |
| 容量压测 | **未执行**，无任何吞吐/尾延迟数据 | 本文 §3 的测试矩阵与指标口径 | 压测环境、数据规模、监控采集 |
| RPO/RTO 计时 | **未执行**，RTO 未量化 | 本文 §4 的故障场景与计时点 | 故障注入窗口、稳定负载、可对账的成功写入清单 |
| CI 真跑 | **未执行**（本工作树未 push、未触发 runner）；本机 `ci_local.sh` 历史汇总见 §5.5，当前模拟配方见 §5.6 | `scripts/ci_local.sh` | GitHub Actions runner、仓库权限、真实 CI 日志 |

> 口径纪律：源码检查、受控桩复现、真实后端、跨机验证是四档不同证据（docs/release-acceptance.md
> §五.6）。单机回环上的三节点进程**不是**跨机验证；本机 `ci_local.sh` 通过**不是** CI 真跑；
> 探针的 WARN/SKIP **不是**通过。

---

## 1. G4：目标主机部署预检（`scripts/probe_deploy_host.sh`）

### 1.1 它检查什么

探针只读，不启动/停止/重载服务、不改单元、不写 `/etc`。它按当前 Worker 严格沙箱的**实际实现**
（`worker/sp_worker/sandbox.py`、`sandbox_child.py`）核对：

1. **服务账号**：存在、uid 非 0、附加组不含 root、HOME 存在（WARN 级）。
2. **systemd 单元**：单元文件存在、已 enable、`User=` 非 root、`PrivateNetwork=yes` 必须没有、
   `PrivateTmp=yes`、`NoNewPrivileges=yes`、`ExecStart=` 可执行、`EnvironmentFile=` 存在且
   root:root 0600（组/其他可读为 FAIL；属主/600 偏差为 WARN）。
3. **Python/venv**：`python3 >= 3.10`（pyproject `requires-python`）、`venv+ensurepip` 可用、
   服务账号可 `import sp_worker`（已安装；仅源码树可导入标 WARN）、`requests` 可导入（WARN）、
   `pyarrow/pandas` 可导入（QC 需要，WARN）。
4. **沙箱隔离**：服务账号能执行 `unshare --user --map-root-user --net`；Landlock ABI >= 3；
   `PR_SET_DUMPABLE=0` 可设置并读回；真实运行
   `python3 -m sp_worker.sandbox_child --probe <dir>`（在 user+network namespace 内验证工作目录、
   `/tmp`、`/dev/shm` 可写、`/etc/passwd` 可读、`/etc/sp` 被拒、网卡只剩 `lo`）。
   `bwrap`/`seccomp` 只记录：当前 Worker 不使用它们，不因缺失判失败。
5. **工作目录/磁盘**：目录存在且服务账号可写；工作目录（以及可选的 `--storage-root`）所在文件系统
   可用空间 >= `--min-free-gb`（默认 5 GiB）；inode 低于 5% 为 WARN。
6. **TLS 证书/私钥**（显式参数或单元 `EnvironmentFile` 中的 `TLS_CERT/TLS_KEY`）：服务账号可读、私钥
   组/其他无权限、属主为 root 或服务账号、证书未过期、证书与私钥公钥配对。未提供时只 WARN——
   Worker 主机可以没有服务端 TLS 证书；存储服务主机应显式传入。
7. **/proc/sys**：`kernel.unprivileged_userns_clone=1`（存在时）、`user.max_user_namespaces>0`、
   `apparmor_restrict_unprivileged_userns`（0 为 PASS，1 为 WARN，以实际 unshare 探针为准）、
   `kernel.yama.ptrace_scope>=1`、`fs.protected_hardlinks/symlinks=1`。

### 1.2 怎么跑

Worker 目标机（推荐以 root 运行，探针会用 `runuser` 切到服务账号做实际探测）：

```
sudo env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  scripts/probe_deploy_host.sh \
  --unit sp-worker.service \
  --service-user sp-worker \
  --workdir /var/lib/sp-worker \
  --env-file /etc/sp/sp-worker.env \
  --min-free-gb 5 \
  | tee /var/tmp/g4-probe-$(date +%Y%m%d-%H%M%S).log
```

存储服务主机（额外核对存储根与 TLS；沙箱探测可按主机角色用 `--no-sandbox-probe` 跳过，但跳过项
不算通过）：

```
sudo env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  scripts/probe_deploy_host.sh \
  --unit storage-server.service \
  --service-user sp-storage \
  --workdir /var/lib/storage-platform \
  --storage-root /var/lib/storage-platform \
  --tls-cert /etc/sp/tls/server.crt \
  --tls-key /etc/sp/tls/server.key \
  --min-free-gb 100
```

非 root 用户只有在目标服务账号就是当前用户、或配置了免密 `sudo -n -u <user>` 时才能完成实际沙箱探测；
否则“无法切换到服务账号”本身是 FAIL，不能用当前用户的结果顶替。

### 1.3 判据

- 退出码：`0` = 无 FAIL；`1` = 至少一项 FAIL；`2` = 用法错误。
- 汇总行必须记录 `PASS=/FAIL=/WARN=/SKIP=/INFO=` 与完整逐项输出；WARN/SKIP 必须在验收记录里逐条解释，
  不得只写“探针通过”。
- 本机自检（2026-10-20，Ubuntu 24.04 / WSL2，非 root）：`bash scripts/probe_deploy_host.sh` 退出 **1**，
  `PASS=6 FAIL=5 WARN=2 SKIP=0 INFO=6`；5 个 FAIL 分别是服务账号不存在、单元文件不存在、无法切换服务账号
  导致的 Worker 包导入未验证与沙箱实际探测未验证、工作目录不存在。这证明脚本会报 FAIL 而不是永远通过，
  但**不是** G4 验收证据。
- 同一脚本指向本机真实账号时逐项结论会变化：用
  `--unit nonexistent.service --service-user user --workdir /tmp --min-free-gb 1` 得
  `PASS=17 FAIL=1 WARN=4 SKIP=0 INFO=6`，unshare+Landlock 实际探测、`PR_SET_DUMPABLE=0`、Landlock ABI、
  磁盘余量均 PASS，唯一 FAIL 是虚构的单元文件。说明结论来自实际检查，而不是写死的输出。
- 探针**不覆盖** G4 的现场行为：真实任务下的“转换子进程连不出去、父进程环境不可读、主进程仍可领取与
  传输、取消/超时后无残留进程”。这些必须在目标机用真实 Worker + 真实任务补做，并按 §1.4 留证。

### 1.4 现场补做（探针之外，必须人工执行）

1. 以 systemd 启动真实 Worker，确认 `systemctl is-active sp-worker` = active，且日志没有“严格沙箱不可用”。
2. 用真实转换任务验证：子进程内 `curl`/socket 连外网失败、`/proc/<父 pid>/environ` 读不到、
   `/etc/sp` 不可读、`/tmp` 与 `/dev/shm` 可写；主 Worker 仍能领取任务、下载输入、上传输出。
3. 取消/超时：对一个长任务发停止请求与硬超时，确认转换进程组被终止、没有遗留 `converter_child`，任务终态正确。
4. 记录：主机名、内核、systemd 单元 hash、服务账号 uid、探针完整输出、上述命令与退出码、日志片段。

---

## 2. 跨机演练：从单机多进程扩展到真实三台机

### 2.1 现有覆盖与“不可外推”声明

当前仓库的集群验收全部是**单机多进程、回环地址**：

- `python/tests/cluster_smoke.py`：三节点选主/复制/三副本/故障转移；
- `cluster_tls_smoke.py` / `cluster_tls_negative_smoke.py`：双向 TLS 与 rogue CA；
- `cluster_membership_smoke.py`：A8/A9/A15；
- `cluster_backup_restore_drill.py`：三节点停机备份/恢复；
- `cluster_nonpg_access_smoke.py`：四节点非 PG 接入。

这些脚本在回环上起子进程，**没有**经过真实网卡、真实 DNS/证书校验路径、跨主机时钟差、主机级
丢包/分区、独立磁盘/文件系统、systemd 重启策略与主机重启。因此：**单机模拟结果不可外推到真实
三台机**；即使本机全部 ALL PASS，也只能证明代码路径，不证明跨机部署。真实跨机必须按 §2.3 重新执行并留证。

### 2.2 先替换这些端点/环境变量

| 位置 | 单机脚本里的值 | 真实三台机应替换为 |
|---|---|---|
| `NODE_ID` | node-1/2/3 | 每台不同，且必须在 `CLUSTER_NODES` 内 |
| `CLUSTER_ID` | 脚本内常量 | 全集群同一值 |
| `CLUSTER_NODES` | node-1,node-2,node-3 | 同左（真实节点 ID） |
| `CLUSTER_NODE_ENDPOINTS` | 127.0.0.1:动态端口 | `node-1=10.0.0.11:9090,node-2=10.0.0.12:9090,node-3=10.0.0.13:9090` |
| `NODE_RPC_ADDRESS` / `NODE_RPC_PORT` | 127.0.0.1 / 动态端口 | `0.0.0.0` / 固定 9090（或规划端口） |
| `LISTEN_ADDRESS` / `PORT` | 127.0.0.1 / 动态端口 | `0.0.0.0` / 固定 8080（或规划端口） |
| `STORAGE_ROOT` | mkdtemp | 每台独立数据盘目录（建议 XFS），例如 `/var/lib/storage-platform` |
| `TLS_CERT` / `TLS_KEY` | 脚本生成 | 每台 HTTP 服务证书/私钥 |
| `CLUSTER_CA_CERT` | 脚本生成 | 集群 CA 证书（全节点同一） |
| `NODE_CERT` / `NODE_KEY` | 脚本生成 | 每台节点证书/私钥；证书 SAN/CN 必须等于该机 `NODE_ID` |
| `SP_RPC_CERT_IDENTITY_MODE` | 未设置（enforce） | 生产必须 `enforce`；只有存量证书轮换期才临时 `warn` |
| 客户端 `SP_ENDPOINT` / `SP_API_ORIGIN` | 127.0.0.1:动态端口 | 任一节点 HTTP 地址或前置 LB，例如 `https://10.0.0.11:8080` |
| `SP_TEST_SERVER_BIN` | 本地构建路径 | 真实主机上已安装的 `/usr/local/bin/storage-server`（或包路径） |
| `SP_CLUSTER_IT_ROOT` / `SP_BACKUP_DRILL_ROOT` | 本机临时目录 | 不再适用；跨机脚本应使用各主机自己的数据目录，不能共享 NFS 挂载 |

### 2.3 执行顺序（手工或后续跨机脚本）

1. **前置**：三台同 OS/同二进制的 Linux 主机；时间同步（chrony/systemd-timesyncd）；互相能通
   HTTP 8080 与 RPC 9090；防火墙只放行这些端口；每台独立数据盘，剩余空间满足 §3 的规模；
   节点证书 SAN/CN = 节点 ID；服务账号与 systemd 单元已按 G4 预检。
2. **停机引导**：只在约定节点（node-1）停机执行 `bootstrap-project/token/user`（或 `sp-admin`），
   不要三台各引导一次；引导前确认服务停止、以服务账号执行。
3. **启动并选主**：三台启动；逐台 `GET /health/ready` 直到 200；确认恰好一个
   `sp_raft_is_leader 1`，其余为 0；记录选主耗时。
4. **写读与副本**：经 node-1 上传一个非平凡对象，经 node-1/2/3 分别读回并逐字节比对 SHA-256；
   在三台的数据目录确认同一 chunk 各有一份（三副本）。
5. **故障转移**：kill -9 当前 Leader 进程（或 `systemctl stop`），记录恢复 200 与第一次成功写入的时间；
   确认新 Leader 唯一、剩余两节点继续服务。
6. **TLS 负向**：用一张不由集群 CA 签发的节点证书替换某节点证书（或另起 rogue 节点），确认它不能参与复制，
   且合法两节点仍能选主/写入；随后恢复证书。
7. **成员变更**：按 `docs/distributed-operations.md` 的离线队列流程，真实执行 A8（移除 Leader 自身）、A9（被移除节点
   重连不干扰）、A15（变更前后 QueryPlacement 全量一致）；不要用单机脚本的临时端口结果代替。
8. **备份/恢复**：三台全部停服；对每台执行 `sp-admin backup` 与 `backup --verify`；清空数据目录后逐台
   `sp-admin restore`；再整体启动，验证多数派、对象正文、元数据与 `inspect-state` 一致（判据同
   `cluster_backup_restore_drill.py` 的 A–E，但现场换成真实主机和真实磁盘）。
9. **清理**：停服、删除测试数据、保留日志与证据；不要删除生产数据或 `data/episode_386.hdf5`。

### 2.4 判据与记录

- 每步命令 + 退出码 + 关键输出（ready 状态、leader 视图、SHA-256、副本路径、恢复时间、QueryPlacement 摘要）。
- 跨机演练通过必须同时满足：三节点均从真实主机启动；TLS 正/负向都实际执行；Leader 故障后写入恢复；
  三副本落在三台不同主机；备份/恢复后对象与元数据逐项一致；没有“SKIP 未执行”项。
- 当前状态：**未执行**。本工作树只有单机回环证据，不能据此填写“跨机通过”。

---

## 3. 容量压测

### 3.1 当前状态与目标

**未执行**，没有吞吐、延迟、尾延迟或容量水位数据。设计目标（docs/store-architecture.md §1）是
10–100 TB 规模、日写入约 1 TB；这是目标值，不是实测值。压测报告不得把设计推导值写成实测值。

### 3.2 测什么

| 维度 | 具体项 |
|---|---|
| 写吞吐 | 分片上传（`PUT /v1/uploads/{upload_id}/parts/{number}`）与 `POST /v1/uploads/{id}/complete` 的对象/s、MiB/s；按对象大小分组 |
| 读吞吐 | 整对象 GET 与 Range GET 的 MiB/s；三节点分别读与经 LB 读 |
| 延迟 | 按 route 的 p50/p95/p99/max：创建上传、分片、complete、GET、登录、管理查询 |
| 尾延迟 | 在 1/4/16/64 并发下的 p99 与超时率；重点看 `UPLOAD_CONCURRENCY`/`DOWNLOAD_CONCURRENCY` 打满时的排队 |
| 容量水位 | 写满到 `MIN_FREE_RATIO`（默认 0.10）时是否返回 507；读是否仍可用；`sp_disk_available_ratio` 与告警是否触发 |
| 自愈影响 | 压测期间停一个副本/节点，观察修复与 scrub 对前台吞吐/尾延迟的挤占（`REPAIR_BANDWIDTH_BYTES_PER_SEC`） |
| 资源 | 进程 RSS、CPU、磁盘 await/IOPS/吞吐、网络、RocksDB 大小、apply lag、GC/快照次数 |

### 3.3 建议规模与停止条件

- 环境：真实三节点（不是单机多进程），每节点独立数据盘；压测前记录 `STORAGE_ROOT` 容量与当前占用。
- 数据：先做 5–10 分钟 warmup；对象大小至少覆盖 1 MiB、64 MiB、256 MiB、1 GiB；单轮并发取
  1、4、16、64；每轮 5–10 分钟或直到稳定；总活跃数据建议为单节点可用容量的 10–30%（至少 30 GiB），
  另留出触发 507 的独立一轮（可写小对象逐步填盘）。
- 停止条件（任一命中即停并记录）：错误率超过 1% 持续 1 分钟；p99 超过约定阈值（例如 JSON API 2 s、
  1 GiB 上传 60 s）；出现校验失败/数据不一致；任一节点 `/health/ready` 非 200 超过 30 s；
  `sp_raft_apply_lag` 持续 > 5 s；`sp_disk_available_ratio` 低于 `MIN_FREE_RATIO+0.05`；
  RSS 超过主机内存预算的 80%；磁盘 await 持续 > 100 ms。
- 每轮结束保留：压测客户端配置、对象清单（id/size/sha256）、时间窗、Prometheus 查询表达式与导出 CSV。

### 3.4 必须记录的指标名

HTTP/接入：
`sp_requests_total{route,status}`、`sp_request_errors_total{route}`、
`sp_request_duration_seconds_bucket{route}`、`sp_bytes_received_total`、`sp_bytes_sent_total`、
`sp_active_connections`、`sp_active_uploads`、`sp_active_downloads`。

容量/临时文件：
`sp_disk_available_ratio`、`sp_write_rejected_capacity_total`、`sp_tmp_bytes`、
`sp_staging_files`、`sp_tmp_bytes_collection_errors_total`（NaN 不是 0）。

Raft/数据完整性：
`sp_raft_apply_lag`、`sp_raft_applied_index`、`sp_raft_commit_index`、`sp_raft_term`、
`sp_raft_is_leader`、`sp_blobs_replica_fallback_total`、`sp_blobs_unavailable_total`、
`sp_blobs_inconsistent_total`、`sp_chunks_scrub_corrupt_total`、`sp_chunks_repaired_total`、
`sp_db_unavailable_total`。

回收：
`sp_uploads_expired_total`、`sp_versions_deleted_total`、`sp_chunks_gc_total`、
`sp_objects_gc_total`、`sp_chunk_gc_pending_tasks`、`sp_chunk_gc_oldest_pending_age_seconds`。

主机侧（服务端未暴露内存 gauge，必须由 node_exporter/ps 采集）：RSS、CPU、磁盘 await/IOPS/吞吐、网络收发、
文件系统 inode/可用空间。

### 3.5 记录表

| 字段 | 示例 |
|---|---|
| 日期/commit/二进制 SHA-256 | 2026-xx-xx / <hash> / <sha256> |
| 拓扑 | 3 节点、同地域、主机名/IP、数据盘类型 |
| 配置 | `PART_SIZE`、`UPLOAD_CONCURRENCY`、`DOWNLOAD_CONCURRENCY`、`CONNECTION_LIMIT`、`MIN_FREE_RATIO` |
| 负载 | 对象大小、并发、轮次、持续时间、warmup |
| 吞吐 | 上传/下载的对象/s 与 MiB/s |
| 延迟 | p50/p95/p99/max（按 route） |
| 错误 | 状态码分布、超时数、错误率 |
| 水位 | 开始/结束可用空间、507 首次出现时间、读是否可用 |
| 资源 | RSS/CPU/磁盘/网络峰值 |
| 异常 | 节点故障、GC/修复/快照影响、数据一致性问题 |

当前状态：**未执行**。没有上述表格的任何一行可以填写为实测结果。

---

## 4. RPO/RTO 计时

### 4.1 定义（以 docs/store-architecture.md §1 为准）

- **RPO=0 的前提**：写成功应答时，块至少 2 副本完成校验/fsync/原子改名，对象元数据经 Raft 多数派提交，
  Raft 日志与状态机均同步落盘。满足这些前提的成功写入，在任一单节点永久丢失后不丢；未收到成功应答的
  写入不在承诺内。
- **RTO≤15 分钟**：起点 = 单节点故障（进程退出或主机不可达）发生的时刻；终点 = 剩余节点
  `/health/ready` 恢复 200 **且写入恢复**。故障节点重建并补齐三副本的耗时取决于数据量与修复带宽，
  **不计入 RTO**，单独记录。

### 4.2 故障场景

| 编号 | 场景 | 注入方式（示例） | 预期 |
|---|---|---|---|
| S1 | Follower 进程退出 | `kill -9 <follower-pid>` | 多数派仍在，读写不中断；恢复后追日志 |
| S2 | Leader 进程退出 | `kill -9 <leader-pid>` | 剩余两节点重新选主；短暂 503 后恢复 |
| S3 | 主机不可达 | 关机/断网/iptables DROP 该主机 | 与 S2 类似；区分“进程死”和“网络黑洞” |
| S4 | 两节点不可用 | 停两台（失去多数派） | 写入 503；恢复一台后重新选主；记录恢复时间 |
| S5 | 磁盘写满 | 填盘到 `MIN_FREE_RATIO` 以下 | 新增上传 507；读取仍可用；不得自动删业务数据 |
| S6 | 网络分区 | 隔离一个节点（双向 drop） | 多数派继续；少数派停写；恢复后追平 |
| S7 | 滚动重启 | 逐台 restart | 每次只停一台，集群保持可用 |

每个场景固定同一数据规模、同一稳态写入速率（例如 10 个对象/s，持续 10 分钟）和同一客户端，
避免用不同负载比较时间。

### 4.3 计时点与记录

用同一时钟源（NTP）记录 wall clock，并保留各节点日志/metrics 的时间戳。客户端用
`date +%s.%N` 记录：

| 时间点 | 定义 |
|---|---|
| t0 | 故障注入时刻（发出 kill/关机/断网命令） |
| t_last_ack | t0 前最后一次收到 2xx 的成功写入（记录对象 id+sha256） |
| t_unavailable | 客户端第一次收到非 2xx/超时 |
| t_elected | 新 Leader 出现（`sp_raft_is_leader 1` 或日志） |
| t_ready | 剩余节点 `/health/ready` 首次 200 |
| t_first_write | 恢复后第一次成功写入（2xx） |
| t_verify | 恢复后成功读取并校验全部“已确认写入”清单完成 |
| t_rebuild | 故障节点恢复并补齐三副本完成（**不计入 RTO**，单独记录） |

RPO 核对：把 t0 前所有收到 2xx 的对象 id+sha256 列为“已确认清单”；恢复后逐个读取并比对。
任一缺失/摘要不同 = RPO 违约。未确认的写入可能不存在，不能算丢失。

RTO：`t_ready - t0` 与 `t_first_write - t0` 都要报；只有两者都在 15 分钟内才可声称满足目标。
若超过，如实记录实际值，不得用“设计目标”代替。

### 4.4 当前状态

**未执行**。`cluster_smoke.py` 覆盖“停 Leader 后重新选主并继续写入”，但没有计时、没有数据规模、没有 RPO 清单，
不能作为 RPO/RTO 证据。release-acceptance 已明确“RTO 未做量化验收”。

---

## 5. CI 真跑与 `ci_local.sh`

### 5.1 `ci_local.sh` 覆盖范围

按 `.github/workflows/ci.yml` 的 `build-test` 作业顺序执行：

1. 生产构建配置（强制节点 RPC + Argon2，failpoints 关闭）与构建；
2. 独立 gRPC 构建门禁（`build-grpc`）；
3. Web `npm test` / `npm run build`；
4. `ctest`；
5. Python 测试（默认并行 `scripts/run_pytest_parallel.sh`；`SP_CI_PYTEST_MODE=serial` 时与 CI 一样串行并执行
   `scripts/check_pytest_skips.py`）；
6. 故障注入构建（`build-fp`，failpoints + RPC）与 `test_failpoints.py`（含成员变更注入点）；
7. 管理标记 cv 门控冒烟（用 build-fp 的测试缝）；
8. 三节点集群冒烟、双向 TLS 与负向证书、非 PG 访问、停机备份/恢复、成员变更 A8/A9/A15。

`SP_CI_SKIP_HEAVY=1` 会跳过第 2、4、6、7 与 8 的全部集群项，并在汇总表逐项标 `SKIP`；
默认退出码 `3`（PARTIAL），不是 0；只有显式 `SP_CI_PARTIAL_OK=1` 才接受部分结果。任何 `FAIL` 退出 1。
`SP_CI_PYTEST_MODE=parallel` 时“跳过预算”标 `N/A`，因为并行 runner 不产出单份 JUnit；要核对 CI 的 skip 预算必须用
serial 模式。

### 5.2 与真实 runner 的差异（必须写进报告）

| 项 | `ci_local.sh` | GitHub Actions |
|---|---|---|
| OS/内核 | 本机 WSL/Ubuntu 24.04（当前实测） | 固定 `ubuntu-22.04` |
| 依赖 | 使用本机已装/自建前缀（RocksDB、gRPC、Argon2） | apt 安装固定包 + pip 固定版本 + Node 20 |
| 网络/缓存 | 本机 npm 缓存；无 GitHub cache | `actions/setup-node` 缓存 `web/package-lock.json` |
| 并发 | pytest 默认按文件并行；同机其它 worktree 必须空闲（并发构建/测试会把集群用例压出假 503，见 §5.5） | pytest 串行 + JUnit skip 预算 |
| 权限 | 非 root（构建/测试无需 sudo） | runner 用户 + `sudo apt-get` |
| 故障注入 | 本机 `build-fp` | 同为独立目录 |
| 作业范围 | 只覆盖 `build-test` | 另有 sanitizer/clang-tidy/coverage 作业 |
| 时长 | 受本机负载影响 | job timeout 90 分钟 |
| 退出码 | 有 SKIP 默认 3 | 失败即 job 失败 |

### 5.3 真实 CI 必须提供的东西

- `ubuntu-22.04` runner、CMake >= 3.20、C++20 g++、Node 20；
- 系统包：`cmake g++ libssl-dev libicu-dev librocksdb-dev libgrpc++-dev libprotobuf-dev
  protobuf-compiler protobuf-compiler-grpc libargon2-dev python3 python3-pip`；
- Python 固定版本（CI 当前为 pytest 8.3.4、requests 2.32.3、numpy 2.1.3、h5py 3.12.1、
  pyarrow 17.0.0、pandas 2.2.3）；
- `SP_REQUIRE_SERVER_BIN=1` 与可用的 `build/storage-server`；
- 缓存/产物：npm 缓存、JUnit、日志；build-test 作业不需要业务数据库或外部服务，也不需要业务密钥；
  若后续引入 secrets/服务容器，必须在 workflow 中显式提供，本工具不能替代；
- workflow 权限与触发（push/PR/workflow_dispatch）由仓库管理员提供。

### 5.4 当前状态与证据

- 真实 CI：**未执行**。本工作树未 push、未 merge、未触发 runner；没有 workflow run URL。
- 本机 `ci_local.sh`：见 §5.5 的当次汇总（仅证明本地命令链，不证明 runner 环境）。
- 判据：真实 CI 通过必须给出 workflow run URL、job 结论、完整日志与 commit；不能拿本机汇总表代替。

### 5.5 本机 `ci_local.sh` 当次汇总

执行记录（2026-10-20，Ubuntu 24.04 / WSL2，12 核；基线提交 `910cba8` + 本批新增脚本；运行目录
`/tmp/sp-ci-acceptance-final`，耗时 3 分 21 秒）：

```
SP_CI_SKIP_HEAVY=1 SP_CI_RUN_DIR=/tmp/sp-ci-acceptance-final bash scripts/ci_local.sh
```

退出码 **3**（PARTIAL：11 项 SKIP 未执行）。汇总表原文：

```
================ CI 本地执行汇总 ================
步骤                        结果  耗时(s)  备注
配置（RPC+Argon2）          PASS        2  RPC 启用 / Argon2 找到
构建（生产）                PASS        0  cmake --build -j8
gRPC 构建门禁               SKIP        0  SP_CI_SKIP_HEAVY=1
Web 契约测试                PASS       15  npm test
Web 严格构建                PASS        4  npm run build
C++ 单元测试（ctest）       SKIP        0  SP_CI_SKIP_HEAVY=1
Python 测试（parallel）     PASS      178  python/tests + worker/tests
跳过预算（JUnit）           N/A         0  并行模式不产出单份 JUnit；serial 模式执行
故障注入构建                SKIP        0  SP_CI_SKIP_HEAVY=1
故障注入用例（含成员变更）  SKIP        0  SP_CI_SKIP_HEAVY=1
管理标记 cv 门控冒烟        SKIP        0  SP_CI_SKIP_HEAVY=1
三节点集群冒烟              SKIP        0  SP_CI_SKIP_HEAVY=1
双向 TLS 冒烟               SKIP        0  SP_CI_SKIP_HEAVY=1
TLS 负向证书冒烟            SKIP        0  SP_CI_SKIP_HEAVY=1
非 PG 访问冒烟              SKIP        0  SP_CI_SKIP_HEAVY=1
三节点停机备份/恢复演练     SKIP        0  SP_CI_SKIP_HEAVY=1
三节点成员变更验收          SKIP        0  SP_CI_SKIP_HEAVY=1
--------------------------------------------------
合计：PASS=5 FAIL=0 SKIP=11 N/A=1
日志：/tmp/sp-ci-acceptance-final/logs
结果：PARTIAL（已跳过 11 项，不等于 CI 全绿；需要全量请勿设 SP_CI_SKIP_HEAVY，接受部分结果设 SP_CI_PARTIAL_OK=1）
```

判读：

- 真实执行并通过的是配置、生产构建、Web 契约测试、Web 严格构建与 Python 测试（并行 178 s）；逐步日志在
  `/tmp/sp-ci-acceptance-final/logs/`。
- 11 项 SKIP 全部来自 `SP_CI_SKIP_HEAVY=1` 且在表内逐项标注原因，没有一项被计为 PASS；`N/A` 的
  “跳过预算（JUnit）”只在 `SP_CI_PYTEST_MODE=serial` 下执行。退出码 3 明确表示“不等于 CI 全绿”。
- 该表**不能**替代 CI 真跑（§5.3、§5.4）：runner 镜像、apt/pip 固定依赖、缓存与 workflow 权限仍缺。
- 反例（同日首次运行，汇总格式微调前的同逻辑版本）：另一 worktree 正在并行跑全量 pytest、机器负载约 10 时，
  `Python 测试（parallel）` 以 `python/tests/test_cluster_membership_smoke.py` 的
  `A9 现集群仍可正常写入（complete 503）` 失败，汇总 `PASS=4 FAIL=1 SKIP=11 N/A=1`、退出码 1；
  该文件随后在不带并行 pytest 争抢的情况下单独重跑为 3 passed。结论：**执行 ci_local 前必须确认同机没有其它 worktree 在构建/
  跑测试**，失败后先排除机器争抢再判定工具或代码问题；工具不自动重跑掩盖失败。

---

### 5.6 当前本机模拟执行配方（2026-12-07）

本节是**操作配方**，不是执行记录，也不把任何门槛标为 PASS。§5.5 的 2026-10-20 汇总按原日期
保留；真实 runner、跨机、容量与 RPO/RTO 仍以 §0–§4 为准。

**1）独立解释器与 Python 依赖**（在 `storage_platform/` 下）：

```bash
python3 -m venv /tmp/opencode/sp-ci-venv
source /tmp/opencode/sp-ci-venv/bin/activate
python3 -m pip install -U pip
python3 -m pip install -e '.[dev]' -e ./worker
python3 -m pip install h5py   # 全量 Worker/QC 转换用例需要；不在两个 pyproject 的依赖里
command -v python3            # 必须是 /tmp/opencode/sp-ci-venv/bin/python3
```

`scripts/ci_local.sh` 的 Python 测试步骤与 `scripts/run_pytest_parallel.sh` 都调用 PATH 上的
`python3`，所以脚本与 pytest 必须用这个已安装的同一解释器；不要另起系统 `pytest` 混用依赖。
`pandas`/`pyarrow` 由 `-e ./worker` 带入；`numpy`/`h5py` 的全量要求见
`docs/backend-regression-tests.md`。隔离 venv 只装 Python 包，C++ 库仍来自系统或本地前缀。
`python/tests/test_qc_e2e.py` 与真实曲线用例还需要 `SP_E2E_WORKER_PYTHON` 指向装有
LeRobot/ffmpeg 的 Worker 解释器（默认 `$HOME/opt/lerobot-venv/bin/python`）；缺省时 QC E2E
逐项 skip，属 item 级，必须单列而不是算进模块级 opt-in。

**2）源码/构建依赖**（沿用现有文档，不在这里另立配方）：

- CMake ≥ 3.20、C++20、OpenSSL/ICU；RocksDB **8.9.1** 由 pkg-config 提供，禁止树内
  11.12.0 与 `SP_USE_BUNDLED_ROCKSDB=ON`（`README.md`「构建与测试」、
  `third_party/README.md`「RocksDB 源码」）。
- 节点 RPC：使用已安装前缀中的 gRPC/Protobuf、`protoc`、`grpc_cpp_plugin`；
  `third_party/{grpc,protobuf}` 只作参照、不参与构建（`third_party/README.md`
  「gRPC / Protobuf 源码」）。
- Argon2：账号登录需要 libargon2 开发包；自定义前缀按 `docs/release-acceptance.md`
  传 `-DSP_ARGON2_LIBRARY`/`-DSP_ARGON2_HEADER`。
- `ci_local.sh` 会断言生产构建「节点 RPC: 启用」、Argon2 已找到、`SP_ENABLE_FAILPOINTS=OFF`；
  `python/tests/test_ci_local_contract.py` 另锁定三个构建目录共用 `-DSP_USE_BUNDLED_ROCKSDB=OFF`。

**3）全量本机执行（三个构建目录都指向绝对 `/tmp/opencode/` 路径）**：

```bash
export SP_CI_GRPC_PREFIX=$HOME/opt/sp-grpc          # 不存在时脚本回落系统包
export SP_CI_ARGON2_PREFIX=$HOME/opt/argon2         # 同上
export SP_CI_ROCKSDB_PREFIX=$HOME/opt/rocksdb-8.9   # 不设则依次探该前缀、$HOME/opt/rocksdb、系统包
export SP_CI_BUILD_DIR=/tmp/opencode/sp-ci-build
export SP_CI_GRPC_BUILD_DIR=/tmp/opencode/sp-ci-build-grpc
export SP_CI_FP_BUILD_DIR=/tmp/opencode/sp-ci-build-fp
export SP_CI_RUN_DIR=/tmp/opencode/sp-ci-run-20261207
export SP_CI_PYTEST_MODE=serial
bash scripts/ci_local.sh
```

绝对路径原样保留、相对路径才拼仓库根（`scripts/ci_local.sh` 的 `resolve_build_dir`；
回归 `python/tests/test_ci_local_contract.py` 用 `/tmp/opencode/...` 锁定）。只有
`SP_CI_PYTEST_MODE=serial` 才产出单份 JUnit 并执行跳过预算；parallel 模式下预算为 `N/A`。
先看命令链可加 `SP_CI_SKIP_HEAVY=1`，但汇总会逐项标 SKIP、默认退出码 3（PARTIAL）；
不得用 `SP_CI_PARTIAL_OK=1` 把部分结果写成“全绿”。需要保留集群/备份演练的临时现场时加
`SP_CI_KEEP_RUN=1`；无论是否保留，逐步日志都在 `$SP_CI_RUN_DIR/logs`。
若要让串行全量包含数据闭环/曲线/QC E2E 而不是产生额外的 item skip 或失败，先按第 4 节
导出 `SP_DATA_LOOP_HDF5`、`SP_REAL_CURVES_HDF5`、`SP_E2E_WORKER_PYTHON`；否则把这些切片
单独执行并单列报告。

**4）输入夹具与单独 opt-in 切片**。手工跑下面这些模块前，先设置：

```bash
export SP_TEST_SERVER_BIN=/tmp/opencode/sp-ci-build/storage-server
export SP_SERVER_BIN=$SP_TEST_SERVER_BIN
export SP_REQUIRE_SERVER_BIN=1
# 仅当 gRPC 装在 $HOME/opt/sp-grpc 时（docs/backend-regression-tests.md）：
export LD_LIBRARY_PATH=$HOME/opt/sp-grpc/lib:${LD_LIBRARY_PATH:-}
export SP_ADMIN_LD_LIBRARY_PATH=$HOME/opt/sp-grpc/lib
```

| 切片 | 启用方式 | 缺省/边界 |
|---|---|---|
| 普通 serial 全量 + 跳过预算 | 上面的 `SP_CI_PYTEST_MODE=serial bash scripts/ci_local.sh`（数据/曲线/Worker 输入齐备时） | 预算基线为 5 条 item skip：旧/新真实二进制的错误日志恢复（历史制品未提供）、CV8→9 混合成员编排（历史制品/编排未提供）、`/etc/sp` 真实凭据目录、仅 failpoints 构建才有的 CV 门控、非 RPC 构建分支。模块级 opt-in 在 JUnit 中是 `collection skipped`，`scripts/check_pytest_skips.py` 不计入；基线外 item skip 仍 exit 1。 |
| 数据闭环真实字节 | `export SP_DATA_LOOP_HDF5=/abs/path/episode_386.hdf5` | 用真实原始 HDF5；本机 `data/episode_386.hdf5` 若已有可直接指向它，但该文件**不在 git 跟踪内**（`git ls-files data` 为空），新 clone 需外部原始样本。缺省时部分用例退回合成字节，完整闭环用例会因 `raw_pin is None` 断言失败；这是失败/独立切片，不是上面 5 条预算。 |
| 本地 Worker presence | `SP_QC_WORKER_PRESENCE_TEST=1 python3 -m pytest python/tests/test_quality_worker_presence.py -q` | 三节点 loopback + 已构建服务端；不使用真实录制/外部网络。未设置时模块级 skip。 |
| 本地 QC Worker 就绪 | `SP_QC_WORKER_READINESS_TEST=1 python3 -m pytest python/tests/test_quality_worker_readiness.py -q` | 三节点 loopback；必须使用已接通 CV48 管理登记与程序心跳的候选。显式启用后缺路由为失败；与 presence 分别报告。 |
| 血缘原子 outbox | `python3 python/tests/cluster_lineage_outbox_smoke.py --server-bin "$SP_TEST_SERVER_BIN" --lower-cv-server-bin /abs/path/older-storage-server` | 三套独立 loopback 现场：同版本、低版本 voter、低版本 learner。低版本节点必须运行真实低于 CV45 的旧制品；两种拒绝均须观察到同一 Leader 任期内追加计数不增长。缺少旧制品、主候选版本不足或无法取得计数证据时返回 2，不计通过。 |
| 血缘快照与激活回执 | `python3 python/tests/cluster_lineage_snapshot_smoke.py --atomic-outbox` | 三节点 loopback；确认停机 follower 原盘安装远端快照后，标记与原激活回执仍可读，重放不改变当前修订。图谱与报告是停机前已持有的对照，不能据此判断其数据来源。 |
| 血缘读投影重建 | `SP_TEST_SERVER_BIN=/abs/path/storage-server python3 python/tests/cluster_lineage_projection_cv46_smoke.py` | 连续两次走公开重建接口；确认 CV46 实际应用，复查 `REJECT_ALL` 的边有效区间和历史报告，并在换主后查证。返回 2 表示未执行，不计通过。 |
| 血缘报告 Blob CV47 | `SP_TEST_SERVER_BIN=/abs/path/storage-server SP_TEST_CV47_HELPER_BIN=/abs/path/cv47_accept_helper python3 python/tests/cluster_lineage_report_blob_cv47_smoke.py` | 需 `BUILD_TESTING` 下的 `cv47_accept_helper` 目标（链接 `sp_core`，在节点停机时操作 follower）。覆盖 Phase A gate/物理 durable quorum/publish/逻辑 purge 与 Phase B retire gate、`chunk_gc_v2` 前置、精确逐副本 retirement；helper/路由缺失或前置不满足记 NOT_EXECUTED，不计通过。纯 helper 自测可加 `--self-test`，不需要集群。 |
| 曲线夹具 | `SP_REAL_CURVES_HDF5=/abs/path/episode_386.hdf5 SP_E2E_WORKER_PYTHON=$HOME/opt/lerobot-venv/bin/python python3 -m pytest python/tests/test_quality_review_real_curves_e2e.py -q` | 需真实 HDF5 与装有 LeRobot/ffmpeg 的 Worker 解释器；未设 `SP_REAL_CURVES_HDF5` 时 fixture skip，路径写错则硬失败（item 级，单列报告）。 |
| 冷恢复 | `SP_QC_CLUSTER_COLD_TEST=1 python3 -m pytest python/tests/test_quality_cluster_cold_restore.py -q` | 三节点 loopback + `sp-admin`；模块禁止 `STORAGE_FAILPOINT`。未设置时模块级 skip；历史单/三节点冷备证据按状态文档的原文提交/日期引用，本节不重跑。 |
| 故障注入 | 先由 `ci_local.sh` 的 build-fp 步骤生成 `/tmp/opencode/sp-ci-build-fp/storage-server`，再运行 `SP_FAILPOINT_TEST=1 SP_TEST_SERVER_BIN=/tmp/opencode/sp-ci-build-fp/storage-server python3 -m pytest python/tests/test_failpoints.py -q`；`cluster_admin_flags_smoke.py` 用同一 build-fp 二进制 | 生产构建按设计不含测试缝；该切片单独构建、单独报告，不能并入普通构建的通过结论。 |

**5）记录纪律**：每个切片保留命令、退出码、JUnit/日志与当时的 `SP_CI_RUN_DIR`；模块级 opt-in
skip、item 级 fixture skip 和真实失败分别列出，不合并成“0 skipped”。venv 的 Python/包版本
可能不同于本文件 §5.3 的 CI 固定版本，必须记录 `python3 -V` 与实际包版本，不声称两种环境等价。
本节只产生单机受控/回环证据，不能替代真实 CI、跨机、容量或 RPO/RTO；也不声明尚未发布的
命令版本门控（含 CV44/CV45）已完成。

---

## 6. 证据模板（每个门槛一份）

| 字段 | 内容 |
|---|---|
| 门槛编号/名称 | 例如 G4 / 跨机 / 容量 / RPO-RTO / CI |
| commit + 二进制 SHA-256 | `git rev-parse HEAD`；`sha256sum build/storage-server` |
| 环境 | 主机名、OS/内核、CPU/内存/磁盘、systemd、网络拓扑 |
| 命令 | 完整命令（含 `env -u http_proxy ...` 等） |
| 退出码 | 每个命令的实际退出码 |
| 关键输出 | 汇总行、ALL PASS/FAILURES、ready/leader、SHA-256、计时点 |
| 未执行/跳过项 | 逐条原因；不得只写“通过” |
| 结论强度 | 源码检查 / 受控桩 / 真实后端 / 跨机（四档之一） |
| 附件 | 日志路径、metrics 导出、对象清单、截图（如适用） |

> 清理：压测/演练后停掉进程、删除临时数据目录与测试对象，确认没有遗留 `storage-server`/`converter_child`；
> 不删除 `data/episode_386.hdf5` 等样本数据。
