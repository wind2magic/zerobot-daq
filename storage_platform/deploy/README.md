# 存储平台部署样例（分布式引擎）

本目录提供 systemd unit、环境变量样例、Prometheus 告警规则与 nginx 反向代理样例。
存储后端为分布式引擎：Raft + RocksDB 状态机 + 三副本 ChunkStore，无外部数据库依赖。
设计与运维见 [../docs/store-architecture.md](../docs/store-architecture.md)、
[../docs/store-design.md](../docs/store-design.md) 与
[../docs/distributed-operations.md](../docs/distributed-operations.md)。

样例假设：

- 专用系统用户 `sp-storage`（服务端）、`sp-worker`（转换 Worker）；
- 数据目录 `/var/lib/storage-platform`（XFS，独立故障域）；
- 配置目录 `/etc/sp`（权限 0750，env 文件 0600，内含令牌与口令）；
- TLS 证书位于 `/etc/sp/tls/`（非回环监听必须启用，规格 §8）。

| 文件 | 用途 |
| --- | --- |
| `storage-server.service` / `.env.example` | API 服务端与配置 |
| `sp-worker.service` / `.env.example` | 转换 Worker 与配置 |
| `prometheus-rules.yml` | §12 告警最小集合 |
| `nginx-storage.conf.sample` | TLS 终结与同源反代 |

## 服务端（storage-server）

正确顺序是：**创建目录与账号 → 安装配置（systemd unit + env 文件）→ 停机状态下运行
引导 → 最后启动服务**。引导（bootstrap-*）直接写引擎本地状态机（RocksDB），服务运行
期间会对数据目录持有进程级独占锁（架构文档 §8.3），**同目录再执行引导会被 LOCK 拒绝**，
因此引导必须先于服务启动。

```bash
# 1) 创建目录与专用账号
sudo useradd --system --home /var/lib/storage-platform --shell /usr/sbin/nologin sp-storage
sudo mkdir -p /var/lib/storage-platform /etc/sp
sudo chown -R sp-storage:sp-storage /var/lib/storage-platform

# 2) 安装配置（此时**不要**启动服务）
sudo cp deploy/storage-server.env.example /etc/sp/storage-server.env
sudo chmod 600 /etc/sp/storage-server.env   # 编辑其中的令牌与 TLS 配置
sudo cp build/storage-server /usr/local/bin/
sudo cp deploy/storage-server.service /etc/systemd/system/
sudo systemctl daemon-reload

# 3) 停机状态下运行引导（服务尚未启动，RocksDB 锁空闲）
export STORAGE_ROOT=/var/lib/storage-platform
# 必须以**服务账号**执行：以 root 引导会让 <STORAGE_ROOT>/meta 与 raft/ 的属主变成
# root，服务随后以 sp-storage 运行时打不开状态机（RocksDB 打开失败）。
sudo -u sp-storage env STORAGE_ROOT=/var/lib/storage-platform \
    storage-server bootstrap-project demo                   # 输出 project_id
printf '%s\n' "$SP_ADMIN_PASSWORD" | sudo -u sp-storage \
    env STORAGE_ROOT=/var/lib/storage-platform \
    storage-server bootstrap-user admin --project <project_id> --write --admin  # 密码从 stdin 读取
# 若已用 root 引导过，先修正属主再启动：
sudo chown -R sp-storage:sp-storage /var/lib/storage-platform

# 4) 引导完成后才启动/开机自启服务
sudo systemctl enable --now storage-server
```

### 干净环境登录冒烟

引导与服务启动完成后，用账号登录试跑一次，确认账号登录真正启用（`libargon2` 缺失时
账号登录在运行期被拒绝，构建/配置阶段不会报错）。可复用仓库自带的端到端用例作为冒烟
入口（不要修改 python/ 下文件，仅调用）：

```bash
SP_TEST_SERVER_BIN=<abs>/build/storage-server \
    python3 -m pytest python/tests/test_web_auth_integration.py -q
```

该用例覆盖「引导创建账号后可登录、选项目并跑通业务接口」，是干净环境验证登录链路最快
的入口。

三节点集群：每台机器用**相同的显式 ID/令牌**各跑一次引导（`--id`、显式令牌经
`SP_BOOTSTRAP_TOKEN` 或 `--token-stdin` 传入，避免明文进命令行），否则各节点
看到的项目与令牌不一致；另见 [../docs/distributed-operations.md](../docs/distributed-operations.md)。

## 转换 Worker（sp-worker）

Worker 与后端代码分离（§3.3），部署在能访问平台 API 的 Linux 主机。以下假设检出的
`storage_platform/` 源码目录位于 `/opt/storage-platform`；editable 安装依赖该源码目录，部署后需保留。

```bash
sudo useradd --system --home /var/lib/sp-worker --shell /usr/sbin/nologin sp-worker
sudo mkdir -p /var/lib/sp-worker && sudo chown sp-worker:sp-worker /var/lib/sp-worker
cd /opt/storage-platform
sudo python3 -m venv .venv
sudo .venv/bin/python -m pip install -e . -e ./worker   # . 安装 SDK，./worker 安装 Worker
sudo install -D -m 0600 deploy/sp-worker.env.example /etc/sp/sp-worker.env
# 编辑 /etc/sp/sp-worker.env，填好 API 地址、账号、项目和密码文件路径。
# 另行准备密码文件，设为 sp-worker 所有、权限 0600，再启用服务。
sudo cp deploy/sp-worker.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now sp-worker
```

unit 内置资源限制（§8）：CPUQuota、MemoryMax、TasksMax、LimitNOFILE、PrivateTmp。
lerobot-v3-preview 转换器还需 Worker 主机安装 LeRobot v3 解析库与 FFmpeg。

## AI Worker

AI 任务使用独立的项目授权和专用 Worker 凭据，不由上面的普通转换服务自动执行。先升级全部存储节点和 Worker，再按 [AI Worker 手册](../worker/README.md#单项目辅助标注) 配置模型、激活获准项目，并为标注和质检分别签发凭据。部署机上的供应商密钥和 Worker 令牌应分别由服务账号保管，权限为 `0600`；不要放入环境样例、命令行或仓库。

停用时先关闭相关项目授权，再停止对应 Worker；需要时撤销专用凭据。停用阻止新的外发许可，不会删除已保存结果；已经获准的在途调用仍可能发出，已发送的请求无法撤回。

### 单项目本机测试：统一启停与网页派发

本机部署可以用一个 systemd target 拉起后端、网页和 `sp-workers.target`。转换、AI 标注和
AI 质检仍各有独立进程；启动 Worker 不授予用户权限，也不代替项目 AI 激活。用户通过网页提交时，
后端仍检查 `annotation.edit`（AI 标注）或 `quality.review`（AI 质检）以及对应的外发确认。

本机 Vite preview 通过 `SP_AI_DISPATCH_DIR` 与 `SP_AI_DISPATCH_PROJECT_ID` 显式启用派发。
`SP_AI_SYNTHETIC_PACKAGES_FILE` 是可选的：省略时不设包选择门控，后端接受为全新任务的每一次
派发都交给 Worker；提供时只派发精确命中该 `0600` JSON 数组所列 `(package_id, source_version,
source_manifest_digest)` 三元组的任务，空白名单不接收 AI 任务。发布者和消费者必须由同一本机
用户运行，使用同一个 `0700` 私有派发目录。后端仍检查 `annotation.edit`（AI 标注）或
`quality.review`（AI 质检）以及对应的外发确认。后端成功接受的全新任务才交给 Worker；不扫描
后端旧队列，派发中断也不会自动补跑。AI 专用凭据未配置时，相关 Worker 保持待命。此方式不用于
生产或局域网部署。

## Web UI 与反向代理

`dist/` 发布到 Web 服务器，由服务器把 `/v1`、`/health` 反代到 C++ 服务（同源，避免
跨域）。跨域部署时在服务端设置 `CORS_ALLOWED_ORIGIN=<UI 来源>`（逗号分隔、精确
匹配，§8）。nginx 样例见 `nginx-storage.conf.sample`（含 TLS 终结）。

## 发布基线冻结

`scripts/make-release.sh` 从**指定 commit 导出独立源码基线**，在**独立构建目录**构建后端
与 Web（不复用既有的 `build/`），逐项断言多节点原型能力实际启用，再于临时目录组装完整包
并 `sha256sum -c` 校验成功后，才发布到 `dist-release/<version>/`：

```bash
# 稳定发布：默认取 HEAD，拒绝脏工作区
scripts/make-release.sh 0.1.0

# 指定源码 commit 与发布类型
scripts/make-release.sh --commit v0.1.0 --release-type prototype 0.1.0-beta

# 本机依赖不在系统路径时，注入前缀（不硬编码任何家目录）
SP_GRPC_PREFIX=$HOME/opt/sp-grpc \
SP_PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig \
SP_CMAKE_PREFIX_PATH=$HOME/opt/argon2 \
  scripts/make-release.sh 0.1.0
```

要点：

- **独立基线构建**：源码经 `git archive` 从指定 commit 导出到临时目录，在独立构建目录
  配置/构建后端，并在该基线内执行 Web 构建（`npm ci && npm run build`）——产物对应验收
  版本，不把既有 `build/` 混入发布。
- **脏工作区拒绝**：稳定发布默认拒绝未提交改动（`MANIFEST.txt` 只记录 commit，无法对应
  工作区改动）；确需临时基线用 `SP_RELEASE_ALLOW_DIRTY=1`（告警后放行）或
  `--release-type prototype`。
- **能力断言（构建期，缺失即失败）**：解析独立构建目录的 `CMakeCache.txt` 与 configure
  输出，逐项断言多节点原型**实际启用**——节点间 gRPC RPC、Argon2 账号登录、failpoints
  **关闭**；任一不满足直接失败，绝不能只在 `MANIFEST.txt` 里注明。
- **Web 产物必需**：Web 构建是原型必需项，真的执行构建，失败即失败。
- **不覆盖同名**：同名版本目录默认拒绝，需显式 `--force`；临时包校验成功后才 `mv` 到目标
  目录，中间步骤失败不留"看似完成"的正式包。
- **校验**：`SHA256SUMS` 覆盖 `MANIFEST.txt` 及其余全部发布文件（摘要自身除外），解包目录内
  执行 `sha256sum -c SHA256SUMS` 即可校验。`MANIFEST.txt` 记录工具链（gcc/cmake/node/npm）、
  目标架构、依赖版本、源码 commit 与构建结果。

生产构建必须 `SP_ENABLE_FAILPOINTS=OFF`（默认）：故障注入产物会被脚本的能力断言直接拒绝。
若本机缺少 gRPC 等依赖，脚本会**明确失败并给出可操作提示**（如设置 `SP_GRPC_PREFIX`），
不会静默产出半成品。退出码：2 参数错误、3 脏工作区、4 同名目录、5 能力断言失败、6 构建失败。

## 备份

**当前不提供备份/恢复能力**：引擎尚无一致性备份工具（仅内部 Raft 快照，与数据同
故障域，不可作为灾备）。这是已知待办，见
[../docs/distributed-operations.md](../docs/distributed-operations.md)。
在备份能力落地前，不应把本平台作为不可替代数据的唯一保存位置。

## 监控与告警

- `GET /health/live`、`GET /health/ready` 接入负载均衡/存活探针；
- `GET /metrics`（METRICS_TOKEN 保护）供 Prometheus 抓取；
- 告警规则：`prometheus-rules.yml`（覆盖 §12 告警最小集合），加载方式：

```yaml
# prometheus.yml
rule_files:
  - /etc/prometheus/rules/storage-platform.yml
scrape_configs:
  - job_name: storage-platform
    metrics_path: /metrics
    bearer_token: <METRICS_TOKEN>
    static_configs:
      - targets: ["127.0.0.1:8080"]
```

处置步骤见 [../docs/distributed-operations.md](../docs/distributed-operations.md)。审计日志按
`AUDIT_LOG_PATH` 落盘，访问日志按 `LOG_PATH` 落盘。

## 升级与回滚

1. 按 [备份与恢复手册](../docs/backup-restore-procedure.md) 保留与旧版本兼容的升级前备份，并在隔离环境验证可恢复。记录升级前节点版本及命令水位。
2. 规划混版本期间的写入窗口。即使不启用 AI，普通标注提交也会使用 CV26；切换会话项目和冻结训练清单分别使用 CV39、CV40。本版本最高命令版本为 CV43，新增边界各自独立：复采提案承接/确认用 CV41，定向复采取消、缺额结项与额度结算用 CV42，待标注提案承接/确认用 CV43。支持更高版本不代表支持另一条 op，不能用版本号大小互相推断；使用任一写入前，必须确认所有已提交的 voter 和 learner 都明确支持该 op 的精确命令版本，尚未升级的成员会阻止相关命令提交。升级期间暂停 AI Worker 和受影响的操作（含复采提案、复采结算与待标注提案），逐节点更换二进制并检查就绪状态。所有已提交的 voter 和 learner 都支持所需命令版本后，再恢复这些操作。重新启用 AI 前确认 Worker 也已升级。
3. 停用项目授权不是二进制回滚。如果当前日志、快照或命令水位已包含旧版不支持的命令，不要用旧版打开当前数据目录，也不要用激活前的旧数据和旧二进制原地重启同一成员。只能向前修复，或按恢复流程使用已验证兼容的升级前备份；恢复备份前须评估升级后写入的处理方式。

> 生产构建必须使用 `-DSP_ENABLE_FAILPOINTS=OFF`（默认值）。
