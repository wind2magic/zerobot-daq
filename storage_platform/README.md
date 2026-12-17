# 采集数据存储平台

面向 MCAP、HDF5、MP4 等原始采集文件，以及包含 JSONL 标注的 chunk 数据包，提供可靠上传、元数据检索、文件读取和不可变版本管理。

## 当前状态

存储后端为**分布式引擎**（Raft + RocksDB 状态机 + 三副本 ChunkStore + 节点间 gRPC，
单地域三节点）：多数派继续服务、RPO=0，支持线性一致元数据、块三副本、从节点读回退与
故障转移。设计与运维见 [分布式存储引擎架构设计](docs/store-architecture.md)、
[软件详细设计](docs/store-design.md) 与 [分布式部署运维](docs/distributed-operations.md)。

- **C++20 主服务**（自研 HTTP 接入层 + 引擎网关）：`/v1` 上传（分片、续传、幂等）、Blob 读取（Range/ETag/条件请求）、数据包与版本（草稿、原子发布、raw 冻结）、检索（过滤 + 游标分页）、删除与回收、副本巡检修复、`/health` 与 `/metrics`。
- **Python SDK**（`python/sp_client`）：并发上传、断点续传、下载校验、整包下载、自动重试分类。
- **平台 CLI**（`sp`，`python -m sp_cli`）支持在线业务、在线管理、离线运维和 Worker 启动。现有 `sp-admin` 也可继续用于停机管理与交接。[平台 CLI 手册](docs/cli.md)
- **Web UI**（`web/`，React + TypeScript，独立构建）：数据包浏览/检索、版本时间线与 Manifest、浏览器直接上传下载、转换中心、LeRobot v3 事件标注工作台；设计风格与动效遵循 Apple HIG。
- **Linux Conversion Worker**（`worker/sp_worker`）：任务 API 领取转换任务（租约与崩溃回收）、转换器插件（内置 `jsonl-compact` 与 `lerobot-v3-preview`）、输出 Blob 上传与新版本自动发布（SP-CLIENT-ARCH-001 阶段 3-5）。
- **测试**：CTest 覆盖存储引擎、HTTP 和 AI 任务。SDK 与 Worker 测试用内置假服务端及真实后端覆盖上传、下载、重试和转换；AI 测试使用模拟模型响应验证任务与结果。更多回归用法见 [后端回归测试](docs/backend-regression-tests.md)。

技术基线：C++20 / 自研 HTTP 服务 / RocksDB、Protobuf+gRPC、OpenSSL、log4cplus（日志，`third_party/` 静态构建）、Linux / XFS、Python SDK、systemd。
HTTP/SDK/UI 共享同一契约（路径、状态码、鉴权头、分页、幂等语义一致）。

客户端统一使用**用户名密码账号会话**（见 [Web UI 用户名密码登录实现设计](docs/ui-username-password-auth-design.md)）：
浏览器用 `HttpOnly` 会话 Cookie，SDK/Worker 用短期程序会话。旧项目
Token 仅在 `AUTH_LEGACY_TOKEN_MODE=shadow` 的切换窗口内可用，窗口结束后一律 401
`legacy_token_disabled`。首个管理员账号用 `storage-server bootstrap-user` 创建。

## 构建与测试

需要 CMake ≥ 3.20、支持 C++20 的 GCC/Clang、OpenSSL 和 ICU 的开发包，以及 pkg-config
可找到的 RocksDB 8.9.1。仓库中的 RocksDB 11.12.0 与当前服务的数据库打开接口不兼容，
请使用已安装的 8.9.1，不要启用 `SP_USE_BUNDLED_ROCKSDB`。如果依赖装在自定义目录，
请将其中的 `lib/pkgconfig` 加入 `PKG_CONFIG_PATH`。未安装 gRPC/Protobuf 及代码生成工具时
只构建单节点模式；未安装 libargon2 开发包时不支持账号登录。多节点构建见 [第三方依赖](third_party/README.md)。

从仓库根目录执行：

```bash
cd storage_platform
cmake -S . -B build
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure   # C++ 单元测试
```

在 `storage_platform/` 中使用 Python ≥ 3.10 执行 SDK/Worker 测试（建议在虚拟环境内安装）：

```bash
python3 -m pip install -e '.[dev]' -e ./worker
SP_REQUIRE_SERVER_BIN=1 python3 -m pytest python/tests/ worker/tests/ -q -rs
# 或并行执行：
SP_TEST_SERVER_BIN="$PWD/build/storage-server" ./scripts/run_pytest_parallel.sh -q -rs
```

## 运行

单节点起步：

```bash
export STORAGE_ROOT=/var/lib/storage-platform
export NODE_ID=node-1
export CLUSTER_NODES=node-1
# 引导项目与账号（引导写引擎本地状态机，须在服务启动前执行）
./build/storage-server bootstrap-project demo                       # 输出 project_id
./build/storage-server bootstrap-user admin --project <id> --write --admin  # 密码从 stdin 读取
./build/storage-server
```

三节点集群、双向 TLS、故障转移与运维见 [docs/distributed-operations.md](docs/distributed-operations.md)。

默认监听 `127.0.0.1:8080`；非回环监听必须配置 `TLS_CERT`/`TLS_KEY`。配置项全部来自环境变量，默认值见 `include/common/config.h`。接入层超时（`HEADER_TIMEOUT_SECONDS`、`RECEIVE_TIMEOUT_SECONDS`、`RESPONSE_TIMEOUT_SECONDS`、`IDLE_TIMEOUT_SECONDS`、`HANDSHAKE_TIMEOUT_SECONDS`、`SHUTDOWN_GRACE_SECONDS`）的取值与范围见 [docs/distributed-operations.md](docs/distributed-operations.md) §5；其中 `RESPONSE_TIMEOUT_SECONDS` 是最终响应发送的**绝对**截止（默认 900s），涵盖响应头与全部正文，部分进展不重置。

## AI 辅助标注与质检

两项能力默认关闭，需要分别取得项目授权。标注员可在工作台确认外发并运行 AI 任务，把候选作为草稿继续编辑，再由人正式提交。审核员可在审核工作台发起独立的 AI 质检，查看逐段结论和证据；AI 结果不替代规则质检或人工审核，也不改变训练准入。

部署时先升级全部服务节点及 AI Worker，再配置具名模型、登记项目专用 Worker 并分别激活。只向获准的模型端点发送授权范围内的采样帧和必要文本；供应商密钥与 Worker 令牌分别存放在部署机的 `0600` 文件中，不提交到 Git。操作步骤和停用方式见 [Worker 运维手册](worker/README.md#单项目辅助标注)；API 与各模式见 [AI 接口](docs/api.md#ai-辅助标注与质检)。

**升级与回滚：** 本版本最高 Raft 命令版本为 CV43。既有边界保持不变：普通标注提交仍涉及 CV26 兼容门槛，切换会话项目需要 CV39，冻结训练清单需要 CV40。本版本新增三个独立边界：复采提案承接与确认需要 CV41，定向复采取消、缺额结项与额度结算需要 CV42，待标注提案承接与确认需要 CV43。三个版本互不蕴含——支持更高版本不表示支持另一条 op，不能用 `>=41`/`>=43` 互相推断。使用任一写入前，必须确认所有已提交的 voter 和 learner 都明确支持该 op 的精确命令版本。按照 [升级与回滚](deploy/README.md#升级与回滚) 先验证备份恢复，再升级全体已提交成员。停用项目授权阻止新的外发许可，但已获准的在途调用仍可能发出。不可用旧二进制重新打开已经写入其不支持命令的数据目录。

## 运维工具

服务运行时用 `sp admin` 调用在线管理接口。首次引导、冷备份和本机诊断等操作用 `sp offline`。联网与停机操作的命令、权限和输出见 [平台 CLI 手册](docs/cli.md)。

`sp-admin` 是引擎离线管理入口：它调用 `storage-server bootstrap-*` 把管理命令**入队**
（写本节点 `admin_queue/<seq>`，与 Raft 日志同库、不进快照），命令在**该节点启动后由消费器
经 Raft 提交**对全集群生效。入队本身须在服务停止时执行（运行期间引擎持有实例锁），因此
`sp-admin` 仍是停机窗口工具；日常在线的 `/v1/admin/*` HTTP 管理端点与之相互独立（后者由
有效管理员会话在线调用）。多节点集群只需在约定节点（node-1）执行一次，命令随 Raft 复制。

```bash
cd python
python3 -m sp_admin project create --name demo         # 创建项目
python3 -m sp_admin project list                       # 列出项目（只读，直接读本节点状态）
python3 -m sp_admin token issue --project <id> --write # 签发旧项目令牌（切换窗口内兼容）
python3 -m sp_admin token list --project <id>          # 只显示摘要与吊销状态
python3 -m sp_admin token revoke --digest <64hex>      # 吊销单个令牌
python3 -m sp_admin token revoke-all --project <id>    # 批量吊销
python3 -m sp_admin user create --username alice --project <id> --write  # 密码从 stdin 读
python3 -m sp_admin user list                          # 列出用户与状态
python3 -m sp_admin user grant-project --username alice --project <id> --write
python3 -m sp_admin user disable --username alice      # 禁用并撤销其全部会话
python3 -m sp_admin user revoke-sessions --username alice
```

子命令组包括 **project / token / user / feature / queue / gc / cluster / placement / repair**
以及 `lineage`（离线血缘校验与打包）、`collection`（采集交接、导出与发布）和 `feedback`（反馈打包与接收）。
引擎管理类的改状态命令（含 `feature enable-*`）在约定节点停机入队（`admin_queue/<seq>`），
启动后由消费器按序经 Raft 生效——**成功退出只表示已入队**。
另有 `backup` / `restore`（停机冷备份，见 [backup-restore-procedure.md](docs/backup-restore-procedure.md)）
与 `export-training`（训练交付导出：须停机、只读输入与 ChunkStore、确定性输出，见
[docs/distributed-operations.md](docs/distributed-operations.md) 的“训练交付导出”）。
`placement status/migrate` 与 `repair status/retry/cancel` 已实现，须停机，修改只入队；
手动迁移有块登记暂停和旧副本退休阶段，升级/操作顺序见
[distributed-operations.md](docs/distributed-operations.md#手动-placement-迁移与修复任务)。
旧后端迁移 CLI 仍未提供；引擎巡检、回收、快照由服务端维护任务自动执行；
训练导出的暂存快照仍需先经公开 API 冻结（导出命令不读 RocksDB、不联网）。

## 集成测试

`python3 -m pytest python/tests/ -q` 需要已编译的 `build/storage-server`（缺失时自动
跳过），启动真实服务端执行上传/下载/发布/检索/删除全链路。覆盖：

- `test_integration_smoke.py`：T01/T02/T03/T05 基础场景、转换任务生命周期与游标分页；
- `test_crash_recovery.py`：进程退出后的重启持久性（已提交不丢、完成幂等）、容量拒绝；
- `test_concurrency.py`：T08（并发发布、Manifest 竞争、发布后重启）；
- `test_tls_cors.py`：TLS 全链路与 CORS 白名单；
- `cluster_smoke.py` / `cluster_tls_smoke.py` / `test_distributed_smoke.py`：三节点复制、故障转移、节点双向 TLS。
- `cluster_membership_smoke.py`：成员变更验收（移除 Leader 自身 / 被移除节点重连 / Placement 不变）；
- `cluster_backup_restore_drill.py`：三节点停机备份→清空→整体恢复的一致性演练。

权限矩阵、流程并发、冻结原子性、训练分组与三节点故障历史的命令及验证边界见
[后端关键边界回归测试](docs/backend-regression-tests.md)。
全量执行结果及真实升级、跨机和介质故障的验证边界见[后端测试覆盖矩阵](docs/backend-test-coverage-matrix.md)。

**需要外部条件才能执行的门槛**（目标主机探针、跨机演练、容量压测、RPO/RTO、CI 真跑）见
[验收工具箱](docs/acceptance-toolkit.md)：其中 `scripts/ci_local.sh` 在本机按 CI 等价顺序跑一遍并输出
逐步 PASS/FAIL/SKIP 汇总（区分「全绿」与「部分执行」），`scripts/probe_deploy_host.sh` 是 G4 的只读部署探针。

## 文档

- [已提交标注的三路相机、关节与夹爪质检设计](docs/annotated-multimodal-qc-design.md)：基础自动检查、人工复核、返工与训练用途衔接；2026-10-24 设计稿，新增行为尚未实施。
- [分布式存储引擎架构设计](docs/store-architecture.md)：目标、拓扑、数据面与控制面。
- [分布式存储引擎软件详细设计](docs/store-design.md)：状态模型、块存储、RPC、流程、故障与验收。
- [HTTP API 契约](docs/api.md)：SDK、测试与服务端共同依据的接口细化。
- [分布式部署运维](docs/distributed-operations.md)：三节点集群、双向 TLS、故障转移与运维。
- [原型发布验收与范围](docs/release-acceptance.md)：发布范围、原型约束、已关闭问题、验收方式与明确延期项。

`docs/` 只保留在用文档：契约、架构与详细设计、运维、验收、测试说明、未来能力设计与操作手册。
历史整改方案、一次性验证报告与测试证据（原 `docs/test-evidence/`）已移除；需要追溯时请查 git 历史。

仓库中的接口以文档为准；实现与文档不一致时按设计文档评审修正。
