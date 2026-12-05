# 原型发布验收与范围（release acceptance）

本文档冻结**原型试用版**的发布范围、已关闭的问题、验收方式，以及**明确延期**到生产阶段
的工作。发布基线与打包见 `scripts/make-release.sh` 与 `deploy/README.md`。

跨阶段数据闭环的唯一权威入口是[数据闭环联合验收规范](data-loop-joint-acceptance.md)。本发布文档
只对当前原型和存储链路 MVP 作发布表述；训练快照、训练运行、部署、线上反馈、主动学习和采集任务
按联合验收规范 §13 的人工/离线路径验收。人工闭环设计可以完成，但不因设计完成或人工记录而把
集中平台能力自动升格为 `CURRENT`。

## 一、发布范围

> **SDK/API 创建和发布数据包；Web 提供文件传输、数据浏览及标注工作台。**

原型试用版**不承诺**"完全浏览器内从上传到可检索数据包"：包创建、Manifest 编辑与发布
流程目前经 SDK/`sp_admin`/Worker 完成，Web 只覆盖上传后的 Blob、数据浏览与标注。

## 二、原型约束（必须向试用方明确）

- **受控试用**：固定拓扑（单地域三节点），不做动态成员变更/节点替换/滚动升级。
- **保留外部原始数据**：本系统**不作为唯一数据保存位置**，原始采集文件必须另有留存。
- **可用性目标**（原型，非生产 SLA）：多数派继续服务、RPO=0；RTO 未做量化验收。

## 三、发布前已关闭的问题（本轮）

| 类别 | 问题 | 处置 | 回归 |
|---|---|---|---|
| 后端一致性 | 读取/写入跨领导任期（退位后重新当选） | `readIndex` 全流程绑定同一 (任期, 领导代际)；提交端不重发可能已经追加的命令。旧版上传装配遇换任时，仅当原 `(index, term, payload)` 尚可核验、状态机未替换且该条已在本地提交和施加，才返回原结果。 | `testRaftReadIndexFailsIfLeadershipChangesMidRead`、`testRaftProposeAppendDispositionAndReconcile`、`testCompleteUploadReconcilesBeginAssembleAfterRoleLoss` |
| 后端一致性 | 安装快照未收尾时被重发，提前 ACK | pending 时先重入恢复，再用**本次**边界继续判定 | `testRaftPendingInstallResumesOnReinstall` |
| 后端一致性 | 快照安装未完成时仍参与竞选/等待 Leader 重发 | pending 作为明确恢复状态：不竞选、ticker 本地限速重入恢复、readiness 失败；依据不可用则持续拒绝 | `testRaftSnapshotInstallPendingRecoveryState`、`testRaftSnapshotInstallPendingUnavailableKeepsRefusing` |
| 后端一致性 | 快照边界与正文在锁外分两次读取 | 与任期/代际/nextIndex 同锁成组捕获 | 复制与快照安装并发路径 |
| 前端会话 | 项目/端点/用户切换后旧本地缓存被复用 | 资源页 key 纳入 `端点|用户|项目` 会话身份 | `web/test_session_isolation.mjs` |
| 前端会话 | 切项目/登出等待期间仍可编辑/再点 | 导航事务期间冻结交互并 await 异步动作 | `web/test_session_isolation.mjs`、`web/test_nav_guard.mjs` |
| 前端会话 | 旧端点/旧登录态迟到响应污染新会话 | 认证回调绑定客户端身份 + 会话代际 | `web/test_session_isolation.mjs` |
| 前端会话 | 认证读（刷新）覆盖成功的认证写（切项目/登出） | 变更串行 + 读不覆盖写；CSRF 恢复路径独立避免自锁 | `web/test_session_isolation.mjs` |
| 前端会话 | 项目列表游标跨项目复用、hash 导航三值不一致 | 列表按会话 key 重挂载 + 已执行查询；hash 导航提交同一目标值 | `web/test_nav_guard.mjs`、`smoke_annotation_guard.mjs`（P2-5） |
| 标注 | 提交期间仍可编辑，revision 与内容不一致 | 提交锁同步置位、冻结全部编辑入口、代际校验 | `web/test_annotation_submit.mjs` |
| 标注 | 导航冻结未真正阻止标注编辑（同 tick 调用） | 工作台订阅冻结 + 同步判据覆盖全部修改入口 | `web/test_annotation_submit.mjs` |
| 标注 | 提交在途时导航放行、提前释放租约 | 守卫先等待在途提交结束再判定 | `web/test_annotation_submit.mjs` |
| 标注 | reset 后 saving 残留、flush 提前报成功 | reset 复位 saving；flush 收敛循环 | `web/test_annotation_submit.mjs`、`web/test_draft_autosave.mjs` |
| 标注 | 多相机：短焦点相机提前结束整段播放/越界定位 | 全局时钟取"任一在播"、按每路 availableUs 钳制、加载后补定位 | `CameraGrid.tsx`（真实浏览器闭环） |
| 工程 | CI 未装 libargon2、未校验登录/节点 RPC | CI 显式安装并断言构建能力 | `.github/workflows/ci.yml` |
| 工程 | 部署顺序"先启动再引导" | 改为停机引导后再启动 | `deploy/README.md` |
| 工程 | 搜索响应乱序 | 请求绑定项目/查询/游标/序号，最新者胜 | `PackageList.tsx` |
| 工程 | 发布包不对应验收源码版本 | `make-release.sh` 从指定 commit 独立构建、能力断言、校验后发布、默认不覆盖 | `scripts/make-release.sh` |

## 四、验收方式

### 1. 确定性交错测试

跨任期读取、proposal 替换、旧 pending + 新快照、旧认证响应、新项目隔离、提交期间编辑
——各自由上表回归用例覆盖（撤销修复后对应断言失败，判别力已实测）。

### 2. 真实浏览器闭环

`web/smoke_annotation_guard.mjs`（7 项）与 `web/smoke_transfers.mjs`（3 项）覆盖：
领取编辑、保存、离开取消/确认、草稿冲突 409、episode 切换、端点切换、盲审名单三态，
以及浏览器上传/下载（真实 WASM 摘要、分片校验、整包单次 GET、摘要与临时段清理）。

### 3. 集群级

`python/tests/cluster_smoke.py`（选主/复制/三副本/回退/修复/scrubber/故障转移/GC）、
`cluster_tls_smoke.py` 与 `cluster_tls_negative_smoke.py`（双向 TLS 与 rogue 节点拒绝）、
`python/tests/test_failpoints.py`（含快照安装协议两个崩溃注入点的三节点端到端）、
`python/tests/cluster_backup_restore_drill.py`（三节点停机备份 → 清空 → 整体恢复：多数派、
对象正文与元数据逐字段一致、`inspect-state` 健康；45 项判据，CI 显式执行）。

### 4. 发布基线冻结

`scripts/make-release.sh` 从**指定 commit 导出独立源码基线**，在**独立构建目录**构建后端
与 Web，并逐项断言多节点原型能力实际启用，产出可追溯的二进制 + Web 产物 + 校验值 +
依赖说明。**未提交的工作区不得作为稳定发布基线**——脚本默认拒绝脏工作区
（`SP_RELEASE_ALLOW_DIRTY=1` 或 `--release-type prototype` 才放行并告警）。脚本的输入/
输出与验收标准见下节。


### 4.1 首轮实测（2026-10-20，prototype）

| 步骤 | 命令 / 条件 | 结果 |
|---|---|---|
| 门禁与打包 | `SP_GRPC_PREFIX=~/opt/sp-grpc SP_LD_LIBRARY_PATH=~/opt/sp-grpc/lib … scripts/make-release.sh --commit HEAD --release-type prototype v0.0.0-dev` | **exit 0**：能力断言（Argon2 + 节点 RPC）通过、ctest 2/2、**串行 pytest 638 passed / 9 skipped**、包已生成 |
| 清单 | `MANIFEST.txt` / `SHA256SUMS` | commit `f36dadd`、`工作区: 干净`；`sha256sum -c` 全通过 |
| 安装 | `python3 -m venv --system-site-packages` 后 `pip install -e python/ -e worker/` | `Successfully installed sp-worker-0.1.0 storage-platform-0.1.0` |
| 冒烟 | `import sp_client/sp_admin/sp_worker`、`sp-admin --version`、入口点 `sp-admin`/`sp-worker` | 导入 OK、`sp-admin 0.1.0` |
| 运行 | 包内 `storage-server` + 临时 `STORAGE_ROOT` | `/health/live` **200**、`/health/ready` **200** |

> 注意：本轮门禁暴露出四个脚本/用例缺陷（ctest 目标缺建、`SP_SERVER_BIN` 未传、命令续行后跟注释
> 使赋值失效、集群用例等待上限偏小与连接竞态），均已修复；细节见对应提交。
## 五、发布判定

发布包只有在**全部**满足以下条件时才可交付试用：

1. **P1 问题全部关闭**：本轮 P1（导航守卫、草稿冲突、认证代际等）无遗留；关闭依据见
   §三及其回归用例。
2. **P2 问题关闭或有明确限制**：未关闭的 P2 必须在本文档列明限制与影响，不得静默延期。
3. **全部测试通过**：C++ 单元（`ctest`）、SDK/Worker（`pytest`）、前端契约（`npm test`）
   全绿。
4. **必需测试无非预期 skip**：集成/集群用例的"缺二进制自动跳过"等 gate 不得吞掉必需
   覆盖；CI 需以 `SP_REQUIRE_SERVER_BIN=1` 让缺二进制直接失败。
5. **发布包由验收基线构建**：产物必须由 `scripts/make-release.sh` 从冻结 commit 独立构建
   （非复用既有 `build/`），且该 commit 与本验收文档一致。
6. **验收文档如实标注证据强度**：每条验收结论须区分
   **源码检查** / **受控桩复现** / **真实后端** / **跨机验证** 四档，不得把桩复现表述为
   真实后端或跨机结论。
7. **向试用方明确原型约束**：固定拓扑（单地域三节点）、必须保留外部原始数据、平台
   **非唯一数据保存位置**（见 §二）。

### 发布脚本输入 / 输出与验收标准

| 项目 | 内容 |
|---|---|
| 输入·源码 | 源码 commit（默认 `HEAD`，`--commit <rev>` 指定）；须为可解析到具体 commit 的 rev |
| 输入·版本 | 版本号（默认 `git describe --tags --always --dirty`）；须匹配 `^[0-9A-Za-z][0-9A-Za-z._+-]*$` |
| 输入·类型 | `--release-type stable`（默认，拒绝脏工作区）或 `prototype` |
| 输入·依赖 | 经 `SP_GRPC_PREFIX` / `SP_PKG_CONFIG_PATH` / `SP_CMAKE_PREFIX_PATH` / `SP_LD_LIBRARY_PATH` 注入，不硬编码家目录 |
| 输出 | `<out>/<version>/`：`storage-server`、`web-dist/`、`proto/engine.proto`、`docs/api.md`、`docs/release-acceptance.md`、`deploy/`、`MANIFEST.txt`、`SHA256SUMS`（覆盖 Manifest 及其他全部文件，不含自身） |
| 验收标准 1 | 从指定 commit 导出独立基线，在独立构建目录构建（不复用既有 `build/`） |
| 验收标准 2 | 构建期断言 **节点 RPC 启用**、**Argon2 登录启用**、**failpoints 关闭**；任一不满足即失败（退出码 5），不得仅在 MANIFEST 注明 |
| 验收标准 3 | **Web 产物为必需项**，真的执行 web 构建，失败即失败 |
| 验收标准 4 | 先在临时目录组装并 `sha256sum -c` 校验成功，才发布到目标目录 |
| 验收标准 5 | 同名版本默认拒绝覆盖（`--force` 显式放行）；任何中间步骤失败不留"看似完成"的正式包 |

### 采集任务版本发布门禁（cv=17–22，本地 loopback 矩阵通过，范围受限）

本地三节点回环 P0 矩阵与聚焦产物已通过；以下只证明本机、回环、cv16↔cv22 的受控路径，
**不构成**已发布包、混合 learner、跨机、mTLS、现场、stable 或全量套件结论。

- **源码与二进制钉住**：源码提交 `30384bbb30dd00c78df2d79bba135eb0059f0dd6`；当前候选由其
  重建的 `storage-server-30384bbb-release-linux-x86_64`（24,744,824 B），SHA256
  `6cadcd2a97b7254cae654cd9f7739a0367cfea289758831e26a9e198e5272b9f`。历史 cv16 由
  `2e9dc9d5f0bd45625d58ad47ed1eb5a61855e513` 重建的 `storage-server`（22,762,864 B），
  SHA256 `bb63b4ab1571c500dc3f6fabe49784e2a9a573f44b00ce604604931ed7995ca5`，
  `published_release_evidence=false`。
- **执行命令**（外层编排，使用全新 root）：
  ```bash
  ROOT=$(mktemp -d /tmp/opencode/p0-collection-matrix.XXXXXX)
  LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
  SP_ADMIN_LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
  SP_UPGRADE_BASELINE_COMMIT=30384bbb30dd00c78df2d79bba135eb0059f0dd6 \
  SP_UPGRADE_CANDIDATE_SHA256=6cadcd2a97b7254cae654cd9f7739a0367cfea289758831e26a9e198e5272b9f \
  /usr/bin/python3 scripts/upgrade_matrix.py --only collection-cv-upgrade \
    --release-dir /tmp/opencode/p0-collection-release-old.2e9dc9d/release-dir \
    --current-bin /tmp/opencode/p0-collection-release-new.K39bN0/artifacts/storage-server-30384bbb-release-linux-x86_64 \
    --work-dir "$ROOT/work" --out "$ROOT/summary.json" \
    >"$ROOT/stdout.log" 2>"$ROOT/stderr.log"
  ```
  本次实跑 root 为 `/tmp/opencode/p0-collection-matrix.oxMjFM`，stdout/stderr 分别保留在
  `stdout.log`/`stderr.log`；`summary.json` 中的 `matrix[].argv` 只记录内部 `--probe` argv，
  仅作追溯，不是复跑入口。全新 root 是必需的：对已填充 root 直接复跑内部 `--probe` 会失败。
- **结果与产物**：`/tmp/opencode/p0-collection-matrix.oxMjFM` 整体 **exit 0**，八个阶段全部
  `settled`（`all-old-cv16`、`mixed-cv17-rejected`、`complete-upgrade`、
  `all-new-cv17-22-writes`、`feedback-exactly-once`、`snapshot-install`、
  `failover-restart`、`old-cv16-reopen-rejected`），**39/39** 项检查通过，耗时 282.4 s。
  产物 SHA256：`summary.json` `3e97c0ac108bb42edb8b1764814ac43f89ea2c4fb3d846d0e0dab0731109d4dc`、
  `stdout.log` `9098b29af1f028389a8ae0f0ca557817e52bcf44f4b5cef0188b3c864a0e1b0f`、
  `work/collection-cv-upgrade.json` `58b6852210c38c9c5cd14337c449c9c0f8d1f5e19f2a9eccdf6de8ea287f284a`；
  `credentials_redacted=true`，产物不含凭据或业务载荷。同候选的聚焦归档冒烟另为 **8 passed**
  （`/tmp/opencode/p0-collection-release-new.K39bN0/logs/followup-smoke-summary.txt`）。
- **真实混合 cv16 voter**：三节点均为连接 voter；Leader `node-1` 为 cv22、日志 term 3，旧成员
  `node-2` 在线且为 cv16。合法 cv17 `POST /v1/collection-tasks` 返回精确
  `503 cluster_version_too_old`；Raft `sp_raft_propose_appended_entries_total` 由 11 增至 12，
  **raw 增量 1 全为认证 touch，business append 增量为 0**。对照组同轮测得认证 touch 增量 1、
  成功业务写 raw 增量 2（其中 business 1），证明计数有效；conf 0→0，任务列表前后均为 0 条。
- **依赖版本与 all-new 写入**：真实混合只覆盖 **cv17 拒绝**；cv17–22 的最小版本/命令门控由
  同生产源码加测试提交 `682a22e` 构建的单元/命令层覆盖（**1594** 项检查、0 失败，
  `/tmp/opencode/fixer-cv21-22-1795760137/run.log`，非发布产物）。升级到全 cv22 后实际写入
  逐版本返回：cv17 `201`、cv18 `200`（revision 2）、cv19 `201`、cv20 `200` hold、
  cv21 `200` resolve、cv22 `200`（attempt 2/saved 1/partial），三节点水位均为 22。
- **快照安装与回执**：源导出 `engine.raft_snapshot_file` 为 **index 980、term 40**；回执
  `receipt_commit_index=787`，陈旧 victim 的 `last_index/last_applied=775` 严格低于 787。
  实际发送方 `node-3` 的 ACK（`engine.raft_snapshot_installed_remote`，peer `node-1`）为
  **snapshot_index 980**；victim 的 **term 40 由本地 `inspect-state` 确认**，与源导出一致。
  victim 安装后 `snapshot_index=980`、`snapshot_term=40`、`last_applied=992`，本地回执可读、
  合格数 1、摘要匹配。
- **重放、换主、重启与旧版 fail-closed**：新幂等键重放仍为 **record_seq 1 / 合格数 1**，
  ledger 记录 1、无重复计分；Leader 由 `node-1` 换为 `node-2` 后重放结果一致；重启后全部节点
  ready、水位 22、回执与对象可读；旧 cv16 二进制重开在启动期被拒
  （`required=22 supported=16`，`engine.command_version_rejected`）。
- **历史尝试（仅作注意事项）**：更早的 `/tmp/opencode/p0-collection-matrix.0X3jWp` exit 1 是旧
  判据错误地要求**全局 raw append 0**，未排除认证 touch；独立只读审计
  `/tmp/opencode/p0-auth-touch-proof.13Oa5K/EVIDENCE.md` 只说明三份副本在所选 379–382 行一致
  （`cv1 touch`、`cv7 put_upload`、`cv1 touch`、`cv1 touch`，383 缺失），**不是整个数据库
  逐字节相同**，也未发现 cv17 业务 append。该失败不否定本次通过，但保留为判据修正依据。
- **范围与回退**：仅本地回环三节点、仅 cv16/cv22 两个二进制；无混合 learner、跨机网络、mTLS、
  现场或正式发布包证据，也不宣称全量测试与 stable。本证据不使用本地打包产物
  `dist-release/collection-p0-30384bb/`；若后续生成须单独标注，不得回溯为本轮证据。持久化水位
  不可直接回退旧二进制，回滚只能整体恢复冷备；本地验证不等价生产。

### P2 血缘维护与线上原始包去重升级

`cv24` 承载血缘维护写入，`cv25` 承载完整线上 Episode 原始包的持久去重。发布前保存整组冷备，
升级期间确认每个 voter 和 learner 已报告所需版本。服务拒绝新动作时，保留回执和原始包附件，
待所有成员升级后重试。启动已抬高命令水位的数据目录要求对应的二进制，回退需恢复激活前冷备。

本地旧版基线使用 `1eae5e978ff4180e284e5c8f850e563f3d9015f7` 的 `storage-server`，SHA256 为
`c51518196d53f680207fc1b1180e2f309e793d8f2f3ac9fa96698a80e7ea038e`。两次回环三节点运行
均通过。各 voter 经 Membership RPC 上报 `cv23`，集群完成真实包发布并保存两份固定血缘报告。
第二次记录为 `/tmp/opencode/p2-acceptance/baseline-old-2/evidence.json`，SHA256 为
`0f89e511e51ce82592a4eb725340cd02fd3dc24ce71092e2fac8b20e50ef9196`。

升级接收端前保留原 `--state-dir` 和交接材料，暂停该项目的反馈接收。集群升级后，对每个
旧目录运行 [`sp-admin feedback migrate-pins`](online-episode-feedback-design.md#55-旧目录固定引用迁移)，
先盘点再显式接管。逐项核对包 ID、版本和 Manifest 摘要；有未决操作时，从原目录重跑对应批次后
再次迁移。确认旧目录中待迁移的引用均已接管后，再让新目录重传这些批次。服务端不会自动发现
遗漏或遗失的历史记录；缺少旧回执或固定引用时先人工核对。

血缘清理归还逻辑报告配额。后台回收的是已退出重建流程的 `building/` 暂存索引，主实体和主边索引
仍供登记与审核路径使用。两者均不代表报告 Blob 的物理空间已回收。

预构建试跑中，在线旧 voter 阻止了两类业务追加，报告仍可读。`cv25` 预留返回预期的 503；
`cv24` 清理返回正确错误码 `cluster_version_too_old`，但 HTTP 状态为 500。该次结果只用于定位
状态映射缺陷，不计入发布通过。诊断记录：`/tmp/opencode/p2-acceptance/harness-smoke-20261128T114335/evidence.json`。

| 验收项 | 对照证据 |
|---|---|
| `cv23` 基线 | 保存旧报告和固定包引用，记录各节点上报版本和输入摘要 |
| 真实混合 voter | 升级 Leader，保留在线 `cv23` voter。清理与预留均返回 `503 cluster_version_too_old`，报告仍可读，原始包未新增。计数时单独扣除认证会话续期 |
| 全部升级 | 报告清理后读取返回 410，另一份旧报告保持固定正文。完整 Episode 预留后发布，读取首包和 Manifest 摘要 |
| 换主与重启 | 使用相同身份和原始数据复核首次发布引用，内容变化返回冲突。确认各副本达到 `cv25` 持久水位 |
| 启动检查 | 用 `cv23` 二进制打开已有新水位的数据目录，记录拒绝启动事件和需要的最低版本 |

本机回环矩阵使用启用了节点 RPC 的二进制。从仓库根目录运行：

```bash
ROOT=$(mktemp -d /tmp/opencode/p2-upgrade.XXXXXX)
LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
SP_ADMIN_LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
python3 scripts/p2_upgrade_probe.py --mode full \
  --old-bin /tmp/opencode/p2-acceptance/storage-server-p1-cv23 \
  --new-bin "$PWD/build-grpc/storage-server" \
  --root "$ROOT/cluster" --out "$ROOT/evidence.json"
```

固定候选 SHA256 为 `7fc7061c4273b72f5d23401bf11a8a44ef0f14aa755de0aa80a3d49715704b50`。
该候选的定向原生测试 10/10、Python 回归 62/62，均退出 0、无跳过。日志、JUnit 和运行命令在
`/tmp/opencode/p2-acceptance/final-acceptance-2-20261128T120958/`。未运行全量套件。

最终三节点本机回环矩阵退出 0，**六阶段全部通过**。混跑时两类写入各只追加一条认证续期，业务
追加为零。全员升级后，报告清理 `200→410`，所有 voter 水位为 24；预留 `201` 后原始包发布，
核对 Manifest 摘要与实际 Blob SHA256，所有 voter 水位为 25。换主和全组重启后，同源重试返回原
固定引用、异内容返回 `409 feedback_episode_conflict`；保留的旧报告正文摘要不变。`cv23` 二进制在
水位 25 的目录上拒绝启动。证据 `probe/evidence.json` 的 SHA256 为
`4352fd42c1393fa597315d9ef32c124e110745090264a0e63ceff5c777f7dc59`。本轮未覆盖混合 learner、
跨机部署、真实长阻塞 IO 或现场采集与训练。

### P1 旧 state-dir 固定 raw pin 接管

后续补充 `sp-admin feedback migrate-pins`：默认只盘点旧目录中完成且有固定引用的 raw pin，显式
`--apply` 后逐项通过现有 cv25 `adopt` 接管。结构不完整、别名碰撞、竞争 pin 或未决 raw 操作会在
首次写入前阻断；部分网络失败会报告逐项结果，重跑依靠服务端幂等续作。它不会扫描其它 state-dir、
任意项目包或服务端全部历史，也不声称证明不存在遗漏旧包。

在固定 P2 gRPC 候选 `7fc7061c…` 上，迁移专用 fake-client 状态测试 21 项与真实 HTTP 迁移测试
2 项共 **23 passed**，退出 0。报告位于
`/tmp/opencode/p2-acceptance/migrate-followup-final-20261128T131235/pytest.log`，JUnit 为
`junit.xml`。真实用例发布一个 P1 形状的通用 raw 包，盘点/接管旧固定 pin，再从新接收端按相同身份
预留，确认复用同一包、版本和摘要，raw 列表没有重复项；错误 Manifest 摘要拒绝接管。

## 六、明确延期（生产阶段）

- 节点替换、滚动升级。（**动态成员变更已落地**：Raft 配置变更，单节点变更、一次一条、
  加入走 learner→追平→promote；成员变更不自动迁移 Placement，需单独触发手动迁移；
  边界见 [store-design §11](store-design.md)，不可原地降级）
- 跨地域复制与备份的自动调度。停机冷备份/恢复 CLI 已提供（`sp-admin backup` /
  `sp-admin restore`，见 [backup-restore-procedure.md](backup-restore-procedure.md)），**三节点停机
  演练已通过**（`cluster_backup_restore_drill.py`，45 项判据 + 实测记录见该文档 §6），
  但演练为单机多进程模拟、非跨机验证。
- 动态扩容与大规模压测（吞吐/容量验收指标）。
- RTO 的量化验收（需先定义故障场景、数据规模与计时起止条件）。
- 历史日志跨版本重放的数据格式/版本门（`docs/store-design.md` §11 已接受的升级边界）。

## 七、覆盖率基线

各轮只**度量并发布基线**，不设硬阈值（P3-5）：先有可复现的数值与稳定的口径，才谈得上
门禁——理由见本节末。历史数值保留供对账；首两轮使用 `RelWithDebInfo`，第三、四轮使用
`Debug`，第三轮起分别记录纯 ctest 的 A 口径与追加四个 HTTP 集成文件的 B 口径。
跨构建类型、RPC 开关或被测子集的数字不能直接当作覆盖率回归。

### 度量口径

- **工具链**：gcc 13.3 的 gcov（`--coverage` 插桩）+ gcovr 8.7 汇总。构建开关是
  `CMakeLists.txt` 的 `SP_ENABLE_COVERAGE`（默认 OFF）：给 `sp_core` 加 `--coverage`
  （编译选项 PRIVATE，链接选项 PUBLIC），`storage-server`、`storage-unit`、
  `http-server-bounds-unit` 另有目标级插桩。gcovr 需自备（本轮 `pip install --user gcovr`，8.7）。
- **被测子集**：首两轮**只跑 C++ 单测**（`ctest`：`storage-unit`、`http-server-bounds-unit`）；
  第三轮起追加的 HTTP 集成用例仅贡献 B 口径的命中数，分母仍为插桩的 `src/`。
  Python、Worker 和前端源码均不参与分母。
- **范围**：只统计 `src/` 下被插桩的翻译单元。第二轮报告 94 个文件（60 个 `.cpp` + 34 个
  头文件）；同首轮口径排除 `src/main.cpp` 后为 93 个文件 / 27173 可执行行。`tests/`、
  `web/`、`python/`、`scripts/` 不参与。`src/main.cpp` 自 `48f66f3` 起随
  `storage-server` 一并插桩，因此进入报告（`ctest` 不启动服务，0 命中）；首轮该目标未
  插桩、不在报告里，这是两轮分母差异的唯一来源。
- **排除**：`third_party/`（第三方源码）与构建期生成代码 `proto-gen/`（protoc 产物）。
  规则写死在 `coverage` 目标里（`--filter src/`、`--exclude third_party/`、
  `--exclude proto-gen/`）。RPC 开关会改变 `src/` 内条件编译的分母，必须另行记录；
  本节历史本机报告均为节点 RPC 关闭，没有生成的 proto 代码参与统计。
- **指标**：行覆盖与分支覆盖，均取 gcov 原始计数。分支按 gcov 的基本块分支统计（每个
  布尔短路、循环出口各记一支），绝对值天然低于行覆盖，跨轮只看同口径的相对变化。
- **已知工具缺陷**：gcc 13 的 gcov 在极少数分支上输出负命中数（gcc bug 68080），gcovr 8
  会据此中止整个报告。`coverage` 目标按 gcovr 建议加
  `--gcov-ignore-parse-errors negative_hits.warn_once_per_file`；首轮命中 1 处
  （`src/common/crypto.cpp:146`）并保留告警，第二轮未再出现该告警。

### 复现命令与报告位置

```bash
export PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSP_ENABLE_COVERAGE=ON \
  -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
  -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h
cmake --build build-cov -j3
SP_ENGINE_UNIT_ROOT=<每轮清空的私有目录> ctest --test-dir build-cov --output-on-failure
cmake --build build-cov --target coverage     # ← 产出下面三份报告
```

| 产物 | 位置 |
|---|---|
| Cobertura XML（供 CI 与工具消费） | `build-cov/coverage.xml` |
| 分文件 HTML（96 个文件：94 个源码页 + 入口页 + 函数页） | `build-cov/coverage-html/` |
| 文本汇总（末行 `TOTAL`） | `build-cov/coverage.txt` |

构建目录很大（第二轮实测 1122 MiB），度量完即删；基线以本节数值为准，不依赖该目录留存。
第二轮的 `ctest` 用 `-DSP_TEST_ENGINE_UNIT_ROOT=/tmp/sp-cov2-unit-r2` 固定私有引擎测试根
（测试属性 `ENVIRONMENT` 优先于外层环境变量），度量结束一并清理。

### 基线数值（首轮与第二轮对照）

度量时点：

- **首轮**：2026-10-20，分支 `feature/z-coverage`（基于 `dev/store` `4bd6e94` + 本轮
  P3-4 的 HTTP 接入层边界单测）；`storage-server` 未插桩，`src/main.cpp` 不在报告内。
- **第二轮**：2026-10-20，分支 `feature/w-cov2`，commit `137efd4`（`dev/store` HEAD，
  较 4bd6e94 多 68 个提交）；`storage-server` 已插桩，`src/main.cpp` 进入报告。

行覆盖：

| 范围 | 首轮（4bd6e94） | 第二轮（137efd4） | 变化 |
|---|---|---|---|
| **合计（第二轮全量，含 `src/main.cpp`）** | — | **18329 / 28232 = 64.9%** | — |
| **合计（同口径，排除 `src/main.cpp`）** | **17390 / 25807 = 67.4%** | **18329 / 27173 = 67.45%** | **+0.07 个百分点** |
| `src/engine` | 14534 / 20340 = 71.5% | 15376 / 21611 = 71.1% | -0.31 |
| `src/common` | 1935 / 2517 = 76.9% | 1955 / 2554 = 76.5% | -0.33 |
| `src/http` | 915 / 1563 = 58.5% | 977 / 1577 = 62.0% | +3.41 |
| `src/api` | 6 / 1387 = 0.4% | 21 / 1431 = 1.5% | +1.04 |
| `src/main.cpp` | 未插桩，不在报告 | 0 / 1059 = 0% | — |

分支覆盖：

| 范围 | 首轮（4bd6e94） | 第二轮（137efd4） | 变化 |
|---|---|---|---|
| **合计（第二轮全量，含 `src/main.cpp`）** | — | **28458 / 99756 = 28.5%** | — |
| **合计（同口径，排除 `src/main.cpp`）** | **26891 / 92286 = 29.1%** | **28458 / 95286 = 29.9%** | **+0.73 个百分点** |
| `src/engine` | 24104 / 80351 = 30.0% | 25543 / 85289 = 29.9% | -0.05 |
| `src/common` | 1997 / 4581 = 43.6% | 2037 / 4665 = 43.7% | +0.07 |
| `src/http` | 782 / 2862 = 27.3% | 839 / 2915 = 28.8% | +1.46 |
| `src/api` | 8 / 4492 = 0.2% | 39 / 4652 = 0.8% | +0.66 |
| `src/main.cpp` | 未插桩，不在报告 | 0 / 2235 = 0% | — |

分母（文件数 / 可执行行 / 分支数）：

| 项 | 首轮 | 第二轮（同口径） | 第二轮（全量） |
|---|---|---|---|
| 文件数 | 78 | 93 | 94 |
| 可执行行 | 25807 | 27173（+1366，+5.3%） | 28232 |
| 分支数 | 92286 | 95286（+3000，+3.3%） | 99756 |

> 首轮文件数 78 取自原表；同一轮的报告位置表写 HTML 82 个文件，两处不一致，且首轮未留
> 分文件清单，无法逐文件对账。第二轮文件数直接来自 `coverage.txt` / `coverage.xml` 的
> 94 个条目（同口径 93）。

**变化方向与原因**：

- **同口径合计基本持平、分支小幅上升**：命中行 +939、命中分支 +1567，分母同期 +1366 行
  （+5.3%）与 +3000 分支（+3.3%）——新增代码与新增测试大体抵消。行 +0.07 个百分点、
  分支 +0.73 个百分点，波动都在 ±1 个百分点内。
- **`src/engine` 略降（行 -0.31、分支 -0.05）**：4bd6e94 之后拆出/新增了 11 个 engine `.cpp`
  与 2 个头文件（`engine_admin`、`engine_gc`、`engine_annotation_api`、`engine_blob` 等），
  引擎可执行行 +1271（+6.2%）；新增代码覆盖率低于既有平均（`engine_annotation_api.cpp`
  21.0%、`engine_rpc_backend.cpp` 53.8%、`engine_admin.cpp` 60.7%），稀释了整体。
- **`src/common` 微降（行 -0.33、分支 +0.07）**：分母只 +37 行，属新增代码与测试节奏的
  正常波动，不构成回退信号。
- **`src/http` 上升（行 +3.41、分支 +1.46）**：分母只 +14 行，命中行 +62；首轮之后合入的
  进程内接入层单测 `tests/http_server_unit.cpp`（232 行，`48f66f3` 快照、`23a2b9d` 合并时
  与 782 行的黑盒边界测试拆成两个文件）随 `storage-unit` 运行，覆盖了更多接入层路径，
  这是上升主因，属**新增测试**而非新增代码。
- **`src/api` 从 0.4% 到 1.5%（+1.04）**：`gateway.cpp` 命中 21 / 724 行，绝对量仍接近 0；
  协议翻译主要由 Python 集成用例（`python/tests/`）覆盖，C++ 单测不经过它们。
- **`src/main.cpp` 进入分母**：0 / 1059 行使**全量口径**行覆盖从 67.45% 降到 64.9%
  （-2.5 个百分点）、分支从 29.9% 降到 28.5%（-0.6 个百分点）。这是 `storage-server` 开始
  插桩造成的**口径扩展，不是覆盖回退**；与首轮对比必须用同口径行。
- `src/engine/manifestaudit.cpp` 第二轮仍为 0%（164 行），由集成/巡检路径覆盖，口径原因同前。

单文件参照（同口径，两轮一致）：`src/common/ratelimit.cpp` 100%、
`src/common/writebudget.cpp` 97.6%、`src/http/router.cpp` 96.4%。

取证（第二轮，命令与退出码）：

```bash
# 配置：exit 0；输出「节点 RPC: 关闭（缺少 gRPC/Protobuf，引擎按单节点构建）」
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSP_ENABLE_COVERAGE=ON \
  -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
  -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h
# 构建：exit 0，warning/error 计数 0
cmake --build build-cov -j3
# 单测：exit 0
SP_ENGINE_UNIT_ROOT=/tmp/sp-cov2-unit-r2 ctest --test-dir build-cov --output-on-failure
#   1/2 Test #1: storage-unit .................   Passed  214.15 sec
#   2/2 Test #2: http-server-bounds-unit ......   Passed    7.81 sec
#   100% tests passed, 0 tests failed out of 2（Total Test time 221.97 sec）
# 报告：exit 0，40.07 s
cmake --build build-cov --target coverage
```

`coverage.txt` 末行原文（百分比列按整数向下取整，64.9% 显示为 64%）：

```
TOTAL                                        28232    18329    64%
```

分支数值取自 `coverage.xml` 根节点（`--txt` 不含分支列）：
`lines-valid="28232" lines-covered="18329" branches-valid="99756" branches-covered="28458"`。

首轮取证（历史值）：`ctest --test-dir build-cov --output-on-failure` → `100% tests passed,
0 tests failed out of 2`（`storage-unit` 192.50 s、`http-server-bounds-unit` 7.83 s，exit 0）；
`cmake --build build-cov --target coverage` → exit 0，构建零告警。

### 第三轮：`src/api` 协议翻译层补测（2026-10-21，P0-3）

度量时点：分支 `dev/store` @ `c5d7f0e`（含 P0-C 的 `tests/api_gateway_unit.cpp` 与
P0-2 的指标改动）；`-DCMAKE_BUILD_TYPE=Debug -DSP_ENABLE_COVERAGE=ON`，与第二轮同口径
（`gcovr --root . --filter src/`，`src/main.cpp` 在分母内）。

本轮同时记录**两种口径**，因为 `src/api` 的 `auth_handlers.cpp` / `handlers.cpp` /
`service.cpp` 是 HTTP 入口实现，只能经真实服务端路径覆盖，ctest 的三个可执行文件都
不经过它们：

| 口径 | 命令 | `src/api` 行 | `src/api` 分支 | 全仓行 | 全仓分支 |
|---|---|---|---|---|---|
| A：仅 ctest（与第二轮同口径） | `ctest --test-dir build-coverage --output-on-failure` → `cmake --build build-coverage --target coverage` | **51.9%**（701/1350） | **20.4%**（1025/5036） | 67.1%（19148/28521） | 26.9%（32578/121071） |
| B：ctest + 集成用例驱动**插桩 server** | 追加 `SP_TEST_SERVER_BIN=$PWD/build-coverage/storage-server python3 -m pytest python/tests/test_integration_smoke.py python/tests/test_web_auth_integration.py python/tests/test_auth_audit.py python/tests/test_admin_http.py -q` 后再生成报告 | **90.6%**（1223/1350） | **41.1%**（2071/5036） | 72.3%（20630/28521） | 29.3%（35469/121071） |

`src/api` 分文件（口径 B）：`gateway.cpp` 行 98.9%（707/715）分支 56.0%（1050/1876）、
`auth_handlers.cpp` 68.5% / 36.2%、`handlers.cpp` 91.5% / 23.4%、`service.cpp` 82.4% / 41.5%。
P0-3 判据 5/6（`src/api` 行 ≥50%、分支 ≥35%）采用**口径 B**——协议翻译层的契约分支
（鉴权/状态码/头转发）本就只能经 HTTP 入口触达；口径 A 保留为可重复的纯单测基线。

取证（口径 B 的关键命令与退出码）：

```bash
# 构建：exit 0，warning/error 计数 0
PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig cmake -S . -B build-coverage   -DCMAKE_BUILD_TYPE=Debug -DSP_ENABLE_COVERAGE=ON   -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a   -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h     # exit 0
cmake --build build-coverage -j 8                           # exit 0
# ctest：100% tests passed, 0 failed out of 3（Total Test time 247.80 sec），exit 0
SP_ENGINE_UNIT_ROOT=/tmp/sp-engine-unit-cov ctest --test-dir build-coverage --output-on-failure
# 集成用例（插桩 server 进程退出时写 .gcda）：46 passed, 1 skipped in 74.33s，exit 0
SP_TEST_SERVER_BIN=$PWD/build-coverage/storage-server python3 -m pytest   python/tests/test_integration_smoke.py python/tests/test_web_auth_integration.py   python/tests/test_auth_audit.py python/tests/test_admin_http.py -q
# 报告：exit 0（gcovr 8.7，忽略 2 处负命中，gcc bug 68080）
cmake --build build-coverage --target coverage
```

**覆盖率不等于判别力**（沿用本文档「不设硬阈值的理由」第 3 条）：本轮数字的提升来自
针对性补测，判别力另做反向验证并写进 `9fe8cd4` 的提交信息——把 `node_not_member`
映射改回 500、把 `page_size` 上界改成 100、把 `m_optBody` 改写成响应头，三次都让
`api-gateway-unit` 失败（失败原文见该提交）。分母口径本轮新增了"集成用例计入"这一
维度，因此口径 B 的全仓数字不得与第二轮的纯 ctest 数字直接做回归比较。

### 第四轮：Placement/repair 合入后的重测（2026-10-22）

代码基点：`dev/store` 的 `b3bbdc9` 加本轮工作区修改；不是新的已提交版本。
工具链 gcc 13.3.0 / gcovr 8.7，`Debug`、`SP_ENABLE_COVERAGE=ON`、
`SP_ENABLE_NODE_RPC=OFF`，Argon2 使用本机静态库。仅统计 `src/`，共 97 个文件
（69 个 `.cpp`、28 个头文件），29920 个可执行行、128622 个分支。

计数从本轮 CTest 前清零，串行 `ctest --test-dir build-coverage --output-on-failure -j1`
**29/29、exit 0，223.06 s** 后生成 A；保留计数，追加第三轮相同的四个 HTTP 文件后生成 B。
HTTP 集成共 **46 passed、1 skipped、0 failed，exit 0，JUnit 47.642 s**；跳过项是仅注入构建
支持的 `SP_REPORT_COMMAND_VERSION` 门控用例，不是接口失败。A/B 报告生成均 exit 0。
期间运行的生产与故障注入测试使用各自未插桩的二进制，不混入本报告。

| 口径 | 全仓行 | 全仓分支 | `src/api` 行 | `src/api` 分支 |
|---|---|---|---|---|
| A：仅 CTest | **66.75%**（19972/29920） | **26.59%**（34202/128622） | 52.16%（748/1434） | 21.11%（1147/5434） |
| B：CTest + 四个 HTTP 集成文件 | **71.82%**（21490/29920） | **28.91%**（37189/128622） | **90.45%**（1297/1434） | **41.07%**（2232/5434） |

A 与第三轮同为 Debug、节点 RPC 关闭和纯 CTest，行命中增加 824，但分母增加 1399，
比例从 67.14% 变为 66.75%；分支命中增加 1624、分母增加 7551，比例从 26.91% 变为
26.59%。这些数字描述当前测试触达范围，不单独证明新增功能的故障恢复正确性；
判别性回归和本机演练另见本轮验证记录。

B 与第三轮 B 相比，行命中增加 860、分支命中增加 1720；比例分别从 72.33% 变为 71.82%、
从 29.30% 变为 28.91%。`src/api` 保持超过 P0-3 的行 50% / 分支 35% 判据。
本轮 B 的分组原始数如下，供下一轮同口径对账：

| 范围 | 行覆盖 | 分支覆盖 |
|---|---|---|
| `src/api` | 1297/1434 = 90.45% | 2232/5434 = 41.07% |
| `src/engine` | 16747/23075 = 72.58% | 30862/110646 = 27.89% |
| `src/common` | 2087/2686 = 77.70% | 2691/6159 = 43.69% |
| `src/http` | 1112/1596 = 69.67% | 1128/3598 = 31.35% |
| `src/main.cpp` | 247/1129 = 21.88% | 276/2785 = 9.91% |

报告生成时发现已删除的 `tests/engine_unit.cpp` 留有一个旧 `.gcno`，会使 gcovr 因找不到源码
退出。经当前 CMake 目标与依赖清单核对，将唯一过期的 note 移出构建目录后生成报告；
没有清除有效 `.gcda`，也没有重复运行 CTest 累积命中。GCC 负命中告警仍按既有
`negative_hits.warn_once_per_file` 规则保留，未扩大忽略范围。

报告为 `build-coverage/coverage.xml`、`coverage.txt` 与 `coverage-html/`；当前目录在 B 生成后
保存 B，A 的独立 XML/TXT 已留存于 `/tmp/sp-local-coverage-A.*`。复跑应使用全新的构建目录
或先清理上一轮计数，不能将多轮结果叠加。第四轮配置可复现为：

```bash
PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig \
cmake -S . -B build-coverage -DCMAKE_BUILD_TYPE=Debug \
  -DSP_ENABLE_COVERAGE=ON -DSP_ENABLE_NODE_RPC=OFF \
  -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
  -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h
cmake --build build-coverage -j4
ctest --test-dir build-coverage --output-on-failure -j1
cmake --build build-coverage --target coverage  # 保存 A 后再追加 HTTP 测试，见第三轮命令
```

### CI 现状

`.github/workflows/ci.yml` **已有** `coverage` 作业（`ubuntu-22.04`，`timeout-minutes: 90`）：
安装 gcovr 与构建依赖后，以 `-DCMAKE_BUILD_TYPE=Debug -DSP_ENABLE_COVERAGE=ON` 配置
`build-coverage`、构建、`ctest --test-dir build-coverage --output-on-failure`，再手工跑
`gcovr --root . --filter 'src/'` 生成 `coverage.xml` 与 `coverage.html`（`--html-details`），
最后上传产物 `coverage-report`（XML + HTML，**不含**文本汇总）。

与第四轮本地基线的差异（对齐前不要把 CI 数值直接与上表比较）：

| 项 | 本节基线（本地） | CI `coverage` 作业 |
|---|---|---|
| 构建类型 | 第三、四轮 `Debug`；首两轮 `RelWithDebInfo` | `Debug` |
| 节点 RPC | 第四轮显式 OFF | 安装 gRPC/Protobuf，按默认 ON 探测 |
| 被测子集 | A：完整 ctest；B：再追加四个 HTTP 集成文件 | 仅 ctest |
| 报告生成 | `coverage` 目标一次产出 XML / HTML / TXT | ctest 后手工调用 gcovr，无 TXT |
| 产物 | `coverage.xml` / `coverage-html/` / `coverage.txt` | artifact `coverage-report` |

当前本机 ctest 共 29 项，包含拆出的 `engine-*-unit`、`api-gateway-unit`、`storage-unit`
与 `http-server-bounds-unit`。以上 CI 描述仅经工作流静态核对，尚无真实 runner 成功证据。
CI 首次执行时须记录实际 RPC 探测、构建类型、被测子集和报告命令，再回填同口径数值。

### 不设硬阈值的理由（基线先行）

1. **各轮仍是本地度量，且分母口径有过扩展**：首轮 `storage-server` 未插桩，第二轮进入
   分母；CI `coverage` 作业虽已存在，但尚未按本节口径回填过数值。此时设阈值会把口径差异
   当成回退。
2. **分母口径仍在收敛**：是否把 Python 集成用例计入、`proto-gen/` 与 `third_party/`
   的边界、`src/main.cpp` 是否插桩，都会改变分母。先把数值与口径固化，再谈门禁，避免
   把口径争议变成构建失败。
3. **覆盖率不等于判别力**：本轮单测纪律是"实现被撤销时用例必须失败"。按分数设硬门禁会
   鼓励为凑覆盖率写无判别力的用例（最典型的是硬拉 `src/api` 的 1.5%），与验收目标相反。
4. **何时再评估**：CI `coverage` 作业按与本节一致的构建类型与命令回填、连续两轮同口径
   波动在 ±1 个百分点以内，再评审"不得低于上轮基线 1 个百分点"这类回归门禁提案；届时
   另立条目并在本文档同步。第二轮同口径行 +0.07、分支 +0.73 已在 ±1 个百分点内，但 CI
   尚未回填，故门禁仍不启用。

## 2026-11-10 评审整改（cv=9）的发布门槛

本轮整改改变了工作流写入的复制语义（配置校验、清单身份、撤回时间），发布候选不得处于
"已报支持 cv=9、实现尚不完整"的状态。本节给出该项整改的验收矩阵、执行入口、回滚边界与
发布门槛；实际执行结果只记录在
[后端回归记录](backend-regression-tests.md#2026-11-10-src-评审整改定向回归)，
升级与恢复的操作步骤见
[cv=9 评审整改升级与恢复](distributed-operations.md#cv9-评审整改升级与恢复2026-11-10)。
**这些验收尚未全部执行，定向通过不得当作发布通过。**

### 验收矩阵

| 层次 | 必须完成的证据 | 不能替代的内容 |
| --- | --- | --- |
| C++ 确定性测试 | 新旧 cv 分支、配置类型矩阵、身份保护、分页完整性、首次撤回、WriteBatch 故障 | 真实 HTTP 编码、真实维护线程、三节点复制 |
| 单节点真实 HTTP | 422 后服务正常、分页到底、短 TTL 回收重试、撤回后 purge、重启 | 跨节点行为和混合版本能力 |
| 三进程 gRPC | 所有成员同状态；Leader 切换、落后节点快照追平、保留身份及 pin | 跨机器故障域、真实稳定发布升级 |
| 版本/恢复 | 真实旧日志目录恢复；旧二进制拒绝水位 9；未知/旧成员拒绝提交及加入 | 仅用版本上报覆盖开关模拟的测试 |
| 消费者契约 | requests/URLSearchParams 编码游标、409/410 的终止性、现有训练导出摘要不变 | mock 页面全绿或仅 TypeScript 编译 |
| 存量检查 | 缺失撤回时间、身份边界、异常证据/pin 的数量和处置清单 | 新建测试数据正常 |

### 执行入口

先定向、后全量；CTest、Python、故障注入、浏览器和版本演练分别报告通过/失败/跳过，不相加
包装为一次全量验收。各轮的**实际**命令、退出码与结果以
[后端回归记录](backend-regression-tests.md#2026-11-10-src-评审整改定向回归)为准，以下只列入口：

- **C++**：`cmake --build build -j4` 后先跑
  `ctest --test-dir build -R '^(storage-unit|engine-workflow-unit|engine-annotation-unit|engine-command_version-unit|api-gateway-unit)$' --output-on-failure`，
  再跑 `ctest --test-dir build --output-on-failure -j4` 全量。
- **gRPC**：`cmake --build build-grpc -j4`，并确认 `sp_core` 实际启用 `SP_HAVE_NODE_RPC`（不能
  只看 CMake 开关）；随后以 `SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server`、
  `SP_REQUIRE_SERVER_BIN=1` 运行 `test_quality_workflow.py`、`test_annotation_smoke.py`、
  `test_workflow_concurrency.py`、`test_workflow_permissions.py`、
  `test_training_invariants.py`、`test_training_gc.py`、`test_training_delivery_e2e.py`。
- **旧日志恢复与版本 8→9 专项**：`python/tests/test_workflow_repair_compatibility.py`，用显式
  旧/新二进制路径（`SP_REVIEW_OLD_SERVER_BIN`、`SP_REVIEW_NEW_SERVER_BIN`），保存其源码版本、
  工作区补丁摘要及 SHA-256；缺真实旧二进制时记未完成，不得用
  `SP_TEST_COMMAND_VERSION_REPORT_OVERRIDE` 之类上报模拟代替。专项应分别覆盖完整日志重放与
  安装快照后的尾部重放。
- **故障注入**：WriteBatch 故障优先复用现有 `failNextBatchForTest()`；增加或依赖故障注入集成
  用例时，另在 failpoints 构建上运行 `test_failpoints.py`，同时设置 `SP_FAILPOINT_TEST=1`、
  `SP_REQUIRE_SERVER_BIN=1` 与对应的绝对服务端路径，普通构建的跳过不计为通过。
- **Web 消费者**：`npm --prefix web test`、`npm --prefix web run build`。
- **证据归档**：每次结果归档到唯一的 `build-review-evidence/<run-id>/`，包含源码/二进制身份、
  命令、退出码、JUnit、各节点完整日志、成员版本、问题 index、导出摘要及存量扫描结果。

### 回滚边界

| 状态 | 允许的回滚方式 |
| --- | --- |
| 仅部署 R03/R04（请求解析、审核分页），未改变持久写入语义 | 可替换回旧二进制；旧分页及编码缺陷会重新出现 |
| 新二进制已部署，但未施加 cv=9，也未执行旧错误日志恢复 | 校验水位和备份后可按既有过程回退；不能只凭"尚未启用功能"判断 |
| 已施加 cv=9，或已按新版解释器恢复旧错误日志 | 禁止直接回退版本 8 二进制；保留新版服务或整集群恢复到激活前一致冷备，并明确恢复点之后的数据损失 |

### 发布门槛

发布前必须满足以下**全部**条件；任一项未完成时，本节定向证据与阶段绿灯都不能当作发布通过：

1. 两项 P1 的新增复现转为永久回归：R01 覆盖已有错误日志重启恢复，R02 覆盖真实 TTL 与
   purge 后身份保留。
2. 三项 P2 均通过真实接口验证；R04 证明完整序列而非只检查单页长度。
3. 旧合法日志重放等价；新语义在全部成员支持 9 之前不落日志；版本水位、快照、候选准入与
   直接回退拒绝均通过。
4. 真实 WriteBatch 失败不留半状态；共享 pin 不误释放；manifest/证据摘要及 split 归属不因
   修复变化。
5. 存量扫描结果和无法恢复的外部证据缺口单独列出；没有可靠证据时不自动恢复或重新激活清单。
6. 普通构建、实际 gRPC 构建、相关测试和更新后的全量 CTest 通过；跳过项及环境缺口明确列出。

上述条件完成后，可以关闭本次五项代码问题。真实稳定版升级、跨机器故障域、性能和现场训练
消费仍按既有发布验收（§五、§六）分别提供证据，不由本节或本机绿色测试替代。

**当前状态（2026-11-11）**：普通构建四个定向 C++ 套件通过（362/446/393/199 项检查），
真实 HTTP 定向 6 项通过；普通构建全量 CTest **31/31**、gRPC 构建全量 CTest **31/31** 通过，
三节点 gRPC 冒烟 **8 项**、本节执行入口的 Python 清单 **39 项通过且无跳过**（见
[后端回归记录](backend-regression-tests.md#2026-11-10-src-评审整改定向回归)）。**尚未**执行
全仓库全量 pytest、故障注入、真实旧二进制错误日志恢复、三进程换主/快照与 Web 浏览器套件。
因此本节的发布门槛尚未关闭：R01 的真实旧日志恢复/旧二进制拒绝启动与版本 8→9 跨节点
验收仍为未完成项，上述结果只作为定向证据。
