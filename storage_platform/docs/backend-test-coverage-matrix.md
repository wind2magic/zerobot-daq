# 后端测试覆盖矩阵与全量回归

最新续测日期：2026-10-30；下方历史矩阵核对日期为 2026-10-24。范围为当前工作区的 C++ 服务、Python SDK/管理工具及 Worker；工作区含未提交修改，结果不等同于 HEAD 或远端 CI 的验证。

## 2026-10-30 Apply 诊断候选

- 当前服务端 SHA256 为 9b0faddb2ac112aadd6b0749f8165622d847bdc72543af2dda8ac8f61ca898bb。
  只新增固定阶段计时/线程 CPU/调度诊断及回归，不改变业务、超时或重试语义。
- 两阶段确定性回归通过，定向 Raft core 443 项检查通过；全部目标重构建后 CTest 31/31 通过，0 跳过。
- 独立 900 秒并发 2 混合负载：4830 写、24365 带载读，全部零失败；三节点全程采样 term=1，最终 ready/lag0/halted0。
- 全部确认对象全文审计 14490/14490 通过，含 1610 个实际三分片对象，无重试。
- 旧失败窗口差分指向状态机回调段：2.044169 秒，对比 last-applied 同步 0.018854 秒。
  原数据库现场不在，非原子指标不能证明具体根因。本轮 delete_chunks CPU 慢施加为调查方向，非修复结论。
- 保留 17 次恢复的 AppendEntries RPC 超时和 staging 扫描告警；没有 proposal/ReadIndex 超时或 error/fatal。
- **仍未闭合**：旧间歇可用性缺陷、staging 扫描并发告警；本候选完整 Python/Worker、failpoint、sanitizer、三轮 c64；
  正式 N-1/N-2 缺发布物阻塞；QC 人工真值及真实部署/断电边界仍独立开放。

本轮证据见 apply-diagnosis-2026-10-30/README.md，
summary.json 区分本轮门禁通过与历史缺陷未关闭；不能将下方旧候选结果继承为新候选全量通过。

## 2026-10-29 续测（旧候选）

- 当前服务端 SHA256 `490b17307b7e3d6332f2942c375b735e0ed9885130709c517f37bce06ad5d59c`，本阶段未改 C++。
- 新增 pin/GC 六项及共享 pin 换主/远程快照一项通过；多分片故障历史一项、既有真实 QC 一项通过。
- 全部确认对象逐节点全文审计：3420 对象、10260 次读取通过；1140 对象实际三分片。
- 900 秒可用性仍失败：2 次写和 1 次读 503；任期稳定和最终 ready 不能覆盖该失败。
- benchmark/门禁契约 61/61；流程/导出/快照回归扩展至 36/36，均无跳过。
- 真实 Worker carry HDF5 导致离线导出策略不一致，新增六项有效红测后修复；完整交付 r4 1/1 通过，含真实 Worker、返工复检、浏览器冻结下载、停机确定性导出及重启，未将脚本审核计作真实人工真值。
- 人工真值准确率、正式历史发布物五组合、实际部署/断电边界仍未闭合；新 Raft 候选全量 Python/Worker、failpoint、sanitizer 和三轮 c64 尚待单独验证。

本轮证据见 remaining-gaps-2026-10-29/README.md。
以下较早的本机通过结论仅对应各自记录的候选与边界，不外推为本轮全量验收。

## 判定规则

- **已有代码**：找到实际测试及断言，尚不代表本次执行通过。
- **本机通过**：本次真实运行成功；明确是否使用故障注入构建或同机多进程。
- **条件未满足**：按实际 skip 原因记录，不把跳过计为通过。
- **待补验收**：当前测试不能证明该场景，需专用环境、历史二进制或更长演练。

## 覆盖矩阵

| 领域 | 现有入口 | 本轮核验状态 / 结论边界 |
| --- | --- | --- |
| 路由权限、会话、撤权 | `test_route_permissions.py`、`test_workflow_permissions.py`、`engine-annotation_auth-unit` | 本机通过 |
| 流程并发、幂等、旧轮次回调 | `test_workflow_concurrency.py`、`engine-workflow-unit` | 本机通过 |
| 训练快照、共享引用、防泄漏 | `test_training_invariants.py`、`test_quality_workflow.py`、`engine-workflow-unit` | 本机通过 |
| 上传、重启、容量拒绝 | `test_crash_recovery.py`、`engine-assembly-unit` | 本机通过；容量拒绝不等于真实磁盘掉电 |
| 混部装配中断、续租分类 | `engine-assembly-unit`、`test_rolling_upgrade_drill.py`、历史失败现场副本 | 已确认旧协议无接管边界；两份原会话在显式启用 cv=3 功能后恢复同一 Blob、三份副本及重启持久性；定向结果见装配专项，不代表旧集群自动修复 |
| Raft、快照安装与恢复 | `engine-raft_snapshot-unit`、`engine-snapshot_chunked-unit`、`test_failpoints.py` | 本机通过；普通构建与注入构建分别执行 |
| GC、代际、引用与修复 | `engine-chunk_gc_v2-unit`、`engine-blob_gc-unit`、`test_repair_service_resume.py` | 本机通过 |
| 备份恢复、身份与清单篡改 | `test_backup_restore.py`、`test_backup_restore_identity.py`、`cluster_backup_restore_drill.py` | 本机通过；pytest 与独立三节点演练分别执行 |
| 分区、延迟、Leader 重连 | `test_cluster_fault_history.py`、`cluster_smoke.py` | 本机通过；同机多进程，不能外推跨机 RPO/RTO |
| TLS、证书轮换、成员变化 | `test_cluster_certificate_rotation.py`、`test_cluster_membership_smoke.py`、`cluster_tls*_smoke.py` | 本机通过；出现过一次初始就绪超时，见后续优先级 |
| 命令版本、兼容性门禁 | `engine-command_version-unit`、`cluster_admin_flags_smoke.py` | 本机通过；模拟能力上报不等于真实历史二进制混跑升级 |
| Worker 转换、QC、沙箱 | `worker/tests/`、`test_qc_e2e.py` | 本机通过；真实部署凭据目录的一项检查仍待补跑 |
| 真实滚动升级 | `cluster_rolling_upgrade_drill.py`、`test_rolling_upgrade_drill.py` | 历史原型 cv=5 → cv=7 有成功轮次；当前启用恢复协议并修复续租分类后，换主/升票窗口仍触发版本门控拒绝，完整演练尚未通过；不代表稳定发布或跨机兼容 |
| 真实旧候选 learner 准入 | `cluster_rolling_upgrade_drill.py` 的 `old-learner-admission` 阶段 | cv=7 水位下 cv=5 候选保持 pending、配置不变；同一候选升级后由原请求接纳，重启仍为 learner，再正式移除；单机 h2c 和节点 mTLS |
| 节点 mTLS 混合版本升级 | `cluster_rolling_upgrade_drill.py --node-tls` | 历史成功轮次覆盖旧候选、重启、冷备与六类 TLS 拒绝；当前末轮主升级/旧候选通过但升票 quorum 写被版本门控拒绝，整轮计失败；业务 HTTP 为回环明文 |
| 断电、设备故障、长期跨机压力 | 批写失败、进程崩溃和本机网络代理测试提供局部覆盖 | 待补验收：真实持久介质故障与部署规模；不能仅凭注入点全部通过关闭 |

## 本轮最终结果

全部基于当前未提交工作区，完成日期为 2026-10-24。日志与 JUnit 位于 `/tmp/sp-backend-full-20261024-vdkd0j/`，统一统计见 `result-summary.json`。

| 执行组 | 最终结果 | 证据文件 |
| --- | --- | --- |
| gRPC 普通构建完整 CTest | 31/31 通过，0 跳过；130.66 秒 | `ctest-complete.xml` |
| Python SDK、管理工具、HTTP、Worker 全量 | 102 个文件、789 项：786 通过，0 失败/错误，3 条件跳过 | `pytest-complete.xml` |
| 故障注入 pytest | 14 项故障恢复 + 1 项管理能力门控，15/15 通过，0 跳过；658.95 秒 | `failpoints.xml` |
| 注入构建快照 CTest | 1/1 通过，0 跳过 | `ctest-fp-complete.xml` |
| 独立集群脚本 | 7/7 退出 0，未跳过 | `standalone-results.json` |
| 既有非 RPC 二进制的多节点启动拒绝分支 | 1/1 通过 | `non-rpc-gate.xml` |

七个独立脚本为 `cluster_smoke`、`cluster_tls_smoke`、`cluster_tls_negative_smoke`、`cluster_nonpg_access_smoke`、`cluster_backup_restore_drill`、`cluster_membership_smoke`、`cluster_admin_flags_smoke`；最后一项使用注入构建的版本上报测试缝。均为同机多进程演练。

SDK 57 项、编排及证书 14 项的定向复验也通过；这些是全量中的子集，不重复累计。第三方依赖清单检查通过。未扩充 skip 基线，未放宽生产权限检查或容量拒绝断言。

## 三项条件跳过

跳过预算门禁退出 0，见 `skip-complete.log`。基线内条目本机未跳过的 STALE 提示仅说明环境差异。

1. `test_admin_feature_flags_gate_rejection_is_explicit`：普通构建没有版本下调测试缝；已用注入构建单独通过。
2. `test_multi_node_without_node_rpc_fails_closed`：gRPC 构建不适用；已用非 RPC 二进制单独通过。
3. `test_landlock_denies_worker_credential_dir[/etc/sp]`：本机没有实际部署目录，仍未验证该部署路径；伪造凭据目录的拒绝检查实际执行通过。

`test_failpoints.py` 在普通套件收集时按设计模块级跳过，不算作通过；它另在注入构建实际执行，结果计入上表的 15 项。

## 本轮修正

- **SDK 夹具**：显式创建安全状态目录，修复对宿主 umask 的依赖；补充 umask 000/002/022 下目录均为 0700 的参数化检查，硬链接及符号链接拒绝仍保留。
- **重连读检查**：有界等待暂态 freshness 503，同时检查错误透传和等待上界；数据、摘要、发布状态仍严格比较，不重试错误数据。
- **容量正对照**：原夹具仅留 4 MiB，却要承受真实 Raft/Meta 与同盘写入；改为保留一半当前预算并断言确实持有共享预约。1 MiB 负对照、507 错误码及不落块断言不变。
- **TLS 依赖**：在 `pyproject.toml` 开发依赖和 CI 安装步骤声明 pyOpenSSL，缺依赖的重协商测试转为真实执行。
- **演练隔离和诊断**：六个端口同时绑定，保留至各节点启动前释放；补充端口唯一性、持有及异常释放测试。每个并行文件使用独立 `--basetemp`，预建父目录，并测试失败现场保留、共享临时目录拒绝；证书失败时输出节点退出码和日志。

原始失败报告保留：首轮 `pytest-full.xml` 为 780 项、27 失败、23 跳过，涉及动态库映射、umask 夹具及读时序；完整 Worker 环境的下一轮 `pytest-complete-env.xml` 仅剩 pyOpenSSL 缺失造成的 1 项失败。首次 CTest 容量正对照失败也保留在 `ctest-grpc.xml`。

编排改造期间，一轮受执行中修改 shell 文件影响而终止；另一次父目录初始化遗漏造成 10 项失败和 554 项 setup 错误，保留于 `pytest-verified.xml`。两轮均不计为完整通过。已修正并补契约断言，最后从固定代码版本完整重跑，以 `pytest-complete.xml` 的 789 项结果为准。

## 混合版本专项补充（2026-10-24）

历史原型 `v0.0.0-dev` cv=5 与当前工作区 cv=7 的真实升级完成两轮，分别核验 32 / 34 个确认对象的三份物理块及 HTTP 内容。覆盖基础上传、逐节点更换、Leader 替换、首次启动中断、启用前回退、混跑拒绝、全新版本重启水位、旧版重放 fail-stop 和整集群冷备恢复。第二轮验证备份后 32 个对象在三个恢复节点上均不存在，回滚不是零数据损失。

本次发现并修复质量流程将 `cluster_version_too_old` 返回 409 的映射，现符合 503 契约。最终相关 CTest 2/2 通过；Python 编排器与流程定向回归 46/46 通过，0 跳过，含 21 项编排器契约测试。证据位于 `/tmp/sp-mixed-upgrade-20261024/` 的 `run-5.json`、`run-6.json`、`ctest-final.xml`、`targeted-final.xml` 与 `result-summary.json`。不与前述全量结果累加；当前改动后未再次执行完整仓库回归。

具体复现及未覆盖边界见[真实版本专项记录](backend-regression-tests.md#真实历史二进制滚动升级2026-10-24)。

后续补充[旧候选 learner 准入专项](backend-regression-tests.md#旧版本-learner-准入2026-10-24)：两轮完整真实版本演练通过，分别重新核验 34 / 37 个确认对象；每轮旧候选保持 pending 的约 4 秒窗口完成 19 次配置核对。编排器契约 44 项、成员/队列相关 pytest 7 项、相关 CTest 2 个目标通过，均无跳过，证据为 `/tmp/sp-learner-admission-20261024/` 的 `result-summary.json` 及对应报告。这些与前轮统计有重叠，不累加为全量覆盖；服务实现和二进制未修改。

再补[节点 mTLS 混合升级专项](backend-regression-tests.md#节点-mtls-混合版本升级2026-10-24)：最终两轮各验证 35 / 34 个确认对象的 HTTP 内容及三份物理副本，各通过 21 组 TLS 检查、126 个负向控制；旧候选拒绝、升级后准入、重启与冷备回滚一并通过。随后完整 h2c 回归验证 33 个对象通过。编排器契约 87 项、成员/队列 pytest 7 项、相关 CTest 2 个目标通过，均无跳过；记录见 `/tmp/sp-mtls-upgrade-20261024/`。一次复跑暴露编排器未恢复合法 ASSEMBLING 会话，已依 API 契约补同键、有期限的 complete 恢复与永久回归；失败现场保留，不计入通过。本专项未修改服务源码或二进制，也不与历史全量结果累加。

## 候选可达性与升票补充（2026-10-24）

已完成[候选可达性与升票专项](backend-regression-tests.md#候选可达性与升票边界2026-10-24)：两轮完整节点 mTLS 演练和一轮 h2c 对照通过，分别核验 41 / 45 / 42 个对象的内容及三份物理副本。覆盖从未上报、曾上线后离线候选的同请求等待与恢复、离线 learner 升票等待、四 voter 配置重启持久化、3/4 quorum 基础协议写入及离线 voter 移除。每轮三个离线阶段各核对 18 次配置，观察 4.04–4.14 秒；每轮两次 quorum 写入均计入后续内容与回滚核验。账号 cv=7 写入仍按设计在成员离线时拒绝；成功写入使用演练已有 shadow 项目令牌，不证明账号业务分区可用。

真实追平发现并修复多条历史 `raft_conf` 同批复制被单条 pending 保护持续拒绝的问题；补已提交前缀收尾、重复幂等、截断回滚及持久化提交前缀恢复回归。修复前 8 项断言失败，最终成员单测 121 项检查通过；四个相关 CTest、133 项编排器契约、20 项成员/队列/证书 pytest 均通过，无跳过。新服务 SHA-256 为 `f5bc8d13396e550f7cb534dbf716f6f8eea50a9b45df7a8f66399e2119dfd146`；此前历史报告继续对应各自旧哈希。失败尝试完整保留，不计入成功；证据为 `/tmp/sp-membership-boundaries-20261024/result-summary.json`，不与先前全量统计累加。

## 环境与复现

普通 `build-grpc` 为 RelWithDebInfo、实际编入节点 RPC、failpoints OFF；`build-fp` 的 RPC 与 failpoints 均实际启用。CMake 请求开关与实际编译能力分开记录，见 `environment.json`。

本机解释器为 `/home/user/opt/lerobot-venv/bin/python`，Python 3.12.3；pytest 9.1.1、requests 2.34.2、numpy 2.2.6、h5py 3.16.0、pandas 2.3.3、pyarrow 25.0.1、LeRobot 0.6.1、pyOpenSSL 26.4.0。部分版本不同于 CI 固定版本，不宣称两种环境等价。

从仓库根目录执行；先按[回归指南](backend-regression-tests.md)配置完整 Worker 解释器、`SP_TEST_SERVER_BIN`、`SP_REQUIRE_SERVER_BIN=1`，并在自定义库安装时同时设置 `LD_LIBRARY_PATH` 和 `SP_ADMIN_LD_LIBRARY_PATH`：

```bash
cmake --build build-grpc -j4
ctest --test-dir build-grpc -j2 --output-on-failure --output-junit /tmp/ctest.xml
SP_PYTEST_JUNIT=/tmp/pytest.xml JOBS=4 ./scripts/run_pytest_parallel.sh -q -rs --strict-markers
python3 scripts/check_pytest_skips.py /tmp/pytest.xml python/tests/skip_baseline.txt
```

注入构建单独执行 `test_failpoints.py` 及管理能力门控用例，设置 `SP_FAILPOINT_TEST=1`，将 `SP_TEST_SERVER_BIN` 与 `SP_SERVER_BIN` 指向 `build-fp/storage-server`；不要用注入构建替代普通生产语义套件。

## 剩余验证边界与优先级

1. **P1：跟踪证书初始就绪超时，保持开放。** 历史失败现场已被 pytest 清理，根因未确证。后续专项串行/4 路并发/混合负载及最终回归共 13 次完整轮换均通过；证书文件 13 项、混合负载故障历史 5 项通过。已补逐节点 readiness 响应、失败阶段、PID/端口/退出码、Raft 指标和双日志持久化诊断；真实 HTTP/RPC 端口冲突回归均按预期捕获。受控冲突不能证明历史原因，未提高原 60 秒就绪窗口；本轮未复现原超时。详见[专项记录](backend-regression-tests.md#证书初始就绪超时排查2026-10-24)，现场为 `/tmp/sp-cert-investigation-20261024/`。
2. **P1：扩大真实混合版本升级验收。** 已完成历史原型 cv=5 → 当前未提交工作区 cv=7、旧候选版本门控、节点 mTLS，以及本轮未知/离线候选与 promote 的限定边界。仍缺稳定发布组合、跨机长时负载、证书轮换叠加升级、直接添加 voter、真实部分复制暂停的 promote、快照/修复 RPC 及完整业务兼容；本轮离线 promote 未单独隔离 matchIndex 门控，该边界仅有 ControlledTransport 单测。业务 HTTP 仍为回环明文，冷备回滚不含备份后确认写入。
3. **P1：换主后的能力门控窗口及历史装配限制。** 原 `mtls-run-4/6` 已确认是未启用恢复协议的遗留会话，两份原现场副本启用后恢复同 Blob；演练已增加 cv=3 装配前置条件。当前续租分类修复经 200 项装配检查与相关 CTest/pytest 通过，但新构建 `mtls-run-2`、`h2c-run-2` 在换主窗口仍收到 cv=3 的 `cluster_version_too_old`，按契约立即失败。需独立处理换主后能力刷新/写入准入，不以成功轮次关闭。未启用的旧集群仍不得自动抢占，历史二进制的续租误报未改。见[装配专项](backend-regression-tests.md#混合版本装配中断与续租分类2026-10-24)。
4. **P1：批量配置追加崩溃窗口（2026-10-29 已复现并修复，局部验证通过）。** 新红测有 3 项失败；改为写前预检单 pending、日志与已验证提交边界同批落盘、追加成功后发布配置回滚。成员组 134 项和核心组 439 项检查通过，含真实子进程在 append 后硬退出并同根恢复、非法批次拒绝后重启、冲突追加失败保持 active 配置。批量提案还新增写前失败/异常、写后异常、换任四类等待者回归；尚不代表全套新候选或实际断电验收。详见 Raft 缺口补验证据。
5. **P2：部署机、介质故障与跨机长时演练。** 补实际 `/etc/sp` 拒绝检查、I/O/设备故障、损坏副本及跨机容量/延迟验收；本机注入通过不能关闭这些边界。

本轮未启动远端 CI。Web/浏览器、ASan/UBSan/TSan、clang-tidy、gcovr 覆盖率采集不在执行范围；不提供未经采集的覆盖率百分比，也不作生产或跨机 RPO/RTO 认证。

## 2026-11-10 src 评审整改（cv=9）

永久入口与已执行的定向结果见[后端关键边界回归测试](backend-regression-tests.md#2026-11-10-src-评审整改定向回归)；
本节只登记覆盖边界，避免把定向绿灯当成全量验收。

| 问题 | 永久回归入口 | 已执行 | 仍未覆盖 |
| --- | --- | --- | --- |
| R01 配置校验/旧日志恢复 | `engine-workflow-unit`（配置类型矩阵、旧 cv=7 错误形状、水位落盘失败与 9 水位）；`test_quality_workflow.py::test_config_update_rejects_wrong_types_without_stopping_apply` | C++ 与单节点 HTTP | 真实旧二进制数据目录恢复、旧二进制拒绝启动、三节点同状态 |
| R02 清单身份保护 | `engine-workflow-unit`（RESERVED/PURGED/指纹/矛盾/purge）；`test_workflow_repair_compatibility.py` 真实 1 秒 TTL 回收→409→purge→410 | C++ 与单节点真实 HTTP/维护线程 | WriteBatch 故障与重启/换主/快照安装后的身份保持、三节点 |
| R03 路径/查询分离 | `storage-unit` 请求解析用例；`test_quality_workflow.py::test_cursor_with_slash_paginates_quality_and_training_lists`；`web/test_client.mjs` | C++ 与真实 HTTP；Web 用例已编写但本机未执行 | 反向代理链路（部署验证） |
| R04 审核分页 | `engine-annotation-unit`（无遗漏/损坏/截断/推进）；`test_annotation_smoke.py::test_annotation_review_pagination_http` | C++ 与单节点 HTTP | 并发追加与跨页快照隔离（接口不承诺） |
| R05 撤回时间/保留期 | `engine-workflow-unit`（首次/重复/补录/自动/边界/落盘失败）；`test_quality_workflow.py` 生命周期与自动撤回断言 | C++ 与单节点 HTTP | 三节点换主、真实时钟倒退现场 |

已执行：普通构建与 gRPC 构建的全量 CTest 各 **31/31 通过**；[cv=9 发布门槛](release-acceptance.md#2026-11-10-评审整改cv9的发布门槛)的 7 个 Python 文件
以 gRPC 二进制执行 **39 项通过、0 跳过**；三节点 `test_distributed_smoke.py` **8 项通过**。

未执行：全仓库全量 pytest、故障注入、Web 浏览器套件、真实旧二进制恢复与三进程换主/快照
追平。`test_workflow_repair_compatibility.py` 在没有 `SP_REVIEW_OLD_SERVER_BIN` /
`SP_REVIEW_NEW_SERVER_BIN` 时对旧日志恢复与版本 8→9 明确 skip，不得把 skip 计为通过。
