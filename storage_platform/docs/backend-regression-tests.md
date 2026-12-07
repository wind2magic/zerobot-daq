# 后端关键边界回归测试

本文列出流程、权限、训练交付及三节点故障历史的定向回归入口。测试结果以每次实际运行输出为准；本组不代表全量测试、生产验收或跨机 RPO/RTO 认证。

## 覆盖范围

| 测试入口 | 核验内容 |
| --- | --- |
| `tests/engine_workflow_unit.cpp` | retry/freeze/purge 的真实 WriteBatch 失败原子性、响应重放、共享 pin、防泄漏归属保留、旧任务/旧轮次回调、预检后撤权的 apply 裁决 |
| `python/tests/test_quality_workflow.py` | 功能级流程及重启恢复；每个用例使用独立服务与数据，持久性用例自行准备冻结清单及导出文件 |
| `python/tests/test_workflow_permissions.py` | 六类项目权限的真实 HTTP 路由矩阵、按转换器正文判权、跨项目访问、已有会话的撤权/停用/撤销，以及拒绝请求不修改草稿 |
| `python/tests/test_workflow_concurrency.py` | 同步竞争的 retry/review、同键重放与异正文冲突；检查持久化任务数、审核记录数及 revision |
| `python/tests/test_training_invariants.py` | 同批次/同原始内容不能跨 split、成员顺序变化的稳定性、多清单共享引用、purge 和重启后的证据可读性 |
| `python/tests/test_cluster_fault_history.py` | 三进程分区、链路延迟、旧 Leader 重连；逐项核对已确认的 Blob 内容、包、版本、清单摘要及发布状态 |
| `python/tests/cluster_rolling_upgrade_drill.py`、`test_rolling_upgrade_drill.py` | 真实历史原型 cv=5 → 当前 cv=7 的升级、中断恢复、门控及冷备回滚；旧候选拒绝、未知/离线候选、learner 升票、四 voter 基础协议 quorum 与离线移除；支持节点 RPC mTLS 与独立编排器契约回归 |
| `tests/engine_raft_membership_unit.cpp` | 历史成员配置批量追平、未提交尾部、重复/截断回滚、持久化提交前缀恢复，以及 learner matchIndex 升票边界 |

## C++ 确定性测试

```bash
cmake -S . -B build
cmake --build build --target storage-server engine-workflow-unit api-gateway-unit -j4
ctest --test-dir build -R '^(engine-workflow-unit|api-gateway-unit)$' --output-on-failure
```

`engine-workflow-unit` 在停止维护线程后对真实状态库执行 apply，并用 `failNextBatchForTest()` 注入失败；比较整个元数据列族，避免只检查主记录而漏掉任务、审计、证据或幂等记录。它验证数据库批写边界，不模拟断电或文件系统撕裂。

## 真实 HTTP 回归

从仓库根目录运行，先用测试解释器安装 `python3 -m pip install -e '.[dev]' -e ./worker`。开发依赖包含 TLS 重协商测试所需的 pyOpenSSL，不能因未安装而跳过该测试。

全量 Worker/QC 测试还需使用已安装 pandas、pyarrow、h5py、numpy 的解释器，真实转换链需 LeRobot。依赖不齐造成的 skip 必须单独报告。若 gRPC 等库位于非系统目录，同时设置 `LD_LIBRARY_PATH`（直接启动服务）与 `SP_ADMIN_LD_LIBRARY_PATH`（管理 CLI 的受控映射）；`sp-admin` 按设计清理任意 `LD_*`，不要修改其白名单绕过这一边界。

```bash
SP_TEST_SERVER_BIN=$PWD/build/storage-server SP_REQUIRE_SERVER_BIN=1 \
PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 python3 -m pytest -o addopts= -q \
  python/tests/test_quality_workflow.py \
  python/tests/test_workflow_permissions.py \
  python/tests/test_workflow_concurrency.py \
  python/tests/test_training_invariants.py
```

可用完整 node id 单独运行持久性或其他用例，不依赖之前的用例。修改权限处理后，同时运行 `test_route_permissions.py`、`test_web_auth_integration.py`、`test_auth_audit.py` 和 `test_annotation_smoke.py`，以及 C++ 的 `engine-annotation_auth-unit`、`engine-annotation-unit`、`engine-command_version-unit`。

## 三节点故障历史

使用启用 gRPC Node RPC 的构建；若依赖安装在自定义目录，按本机环境补充 `LD_LIBRARY_PATH`：

```bash
SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server SP_REQUIRE_SERVER_BIN=1 \
PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 python3 -m pytest -o addopts= -q \
  python/tests/test_cluster_fault_history.py
```

用例通过六条定向 TCP 代理关闭既有连接并阻断新连接，同时给多数派链路加入延迟。当前 `cv=6` 发布要求全部 voter/learner 上报能力：隔离一个成员后，基础上传应继续，发布应返回 503 且保持 DRAFT；重连后发布恢复。测试同时核验命令版本拒绝日志，不能把这一结果写成“分区期间发布仍可用”。包搜索仅返回已发布版本，草稿和空包通过版本列表/版本详情核验。

所有已确认事件最终经三个节点的 HTTP 接口读取并核对；这验证客户端可见恢复，不证明每个节点都独立从本地副本提供数据。测试使用合成转换输出及元数据，不验证真实视频/HDF5 的算法质量，也不覆盖跨机故障域、真实混合版本升级、磁盘损坏或长期压力。

## 证书初始就绪超时排查（2026-10-24）

本轮完整轮换共 **13 次通过**：原脚本串行 3 次、加入诊断后两批各 4 路并发、与分区/成员变更/集群冒烟并行 1 次，以及最终 pytest 回归 1 次。每次均完成 14 个阶段的物理副本、内容读回及旧 CA 拒绝检查。最终证书测试文件 **13 项通过、0 失败、0 跳过**；混合负载中的故障历史 **5 项通过**，成员变更和集群冒烟均退出 0。上述完整轮换次数与 pytest 用例数存在包含关系，不相加。

新诊断逐轮保存全部节点的 readiness 状态及响应，不因首个失败节点短路；记录 PID、HTTP/RPC 端口和进程退出码。默认就绪窗口仍为 **60 秒**，单次 HTTP 探测使用不超过 1 秒且不超过剩余窗口的超时；已退出进程直接失败。失败现场包括：

- `nodes.json`：三节点的端口映射。
- `readiness.jsonl`：阶段、时间、各节点状态码、响应正文或连接异常。
- `failure.json`：失败阶段/步骤、已完成阶段、Raft 指标及各节点 `node.out`、`node.log` 尾部；完整原日志留在节点目录。诊断采集失败仍透传原始异常并执行清理。

新增回归覆盖探测不短路、剩余时间预算、进程退出/缺失、日志和指标不可用、诊断写入失败及子进程清理。另以真实服务分别占用 HTTP/RPC 端口，确认节点退出 1，诊断分别包含 `server.start_failed` 的绑定失败和 `engine.node_rpc_start_failed`，全部子进程退出。**这些是受控故障，不证明历史超时由端口冲突引起。**

从仓库根目录、按前文设置 gRPC 二进制及库路径后执行：

```bash
PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 python3 -m pytest -o addopts= -q -rs \
  python/tests/test_cluster_certificate_rotation.py
root=$(mktemp -d /tmp/sp-cert-startup.XXXXXX)
python3 scripts/rotate_node_certificates_drill.py \
  --root "$root/cluster" --out "$root/report.json" >"$root/drill.log" 2>&1
```

本轮现场保留在 `/tmp/sp-cert-investigation-20261024/`，摘要为 `result-summary.json`，JUnit 为 `certificate-regression.xml`；临时目录不属于永久归档。**原始偶发初始超时未再复现，根因仍未确证，P1 保持开放。** 这些同机多进程结果不代表远端 CI、跨机或生产验收。

## 真实历史二进制滚动升级（2026-10-24）

本机真实运行历史发布包 `v0.0.0-dev`（源码 `c4d09a71b8c756f677b8489069692602d4796177`、2026-10-21 打包）与当前未提交工作区普通 gRPC 构建。旧包 SHA-256 与发布清单一致；Membership 实际上报分别为 **cv=5 / cv=7**，三节点 failpoints 均为 0。这是特定原型版本组合的单机回环 h2c 验证，不是稳定版兼容承诺。

最终两轮完整演练均通过（`run-5.json`、`run-6.json`），分别核验 **32 / 34 个确认对象**的 HTTP 内容与每对象三份物理副本。各节点离线后观察到新确认写入的窗口为 3.7–6.7 秒；不提供吞吐或长期可用性结论。第二轮恢复冷备后，2 个备份内对象可读，32 个备份后对象在三个旧节点上共 96 次查询均为 404。两轮使用同一新版二进制，SHA-256 为 `9d7c5d17060efbd490188b78505050ee8b29e271a53e8108a5f36e2110fd672e`。

最终相关 CTest **2/2 通过**（含六项新增状态映射断言）；编排器与质量流程、权限、并发、训练不变量合跑 **46 项通过、0 跳过**，其中编排器 21 项。证据为 `ctest-final.xml`、`targeted-final.xml`；这些是本次定向回归，不与早先全量统计相加，也未重新运行完整仓库套件。

显式演练入口不自动加入普通 pytest；须自行提供两个内容不同的可执行文件。按前文设置动态库与管理 CLI 环境后运行：

```bash
root=$(mktemp -d /tmp/sp-mixed-upgrade.XXXXXX)
SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server SP_REQUIRE_SERVER_BIN=1 \
python3 python/tests/cluster_rolling_upgrade_drill.py \
  --old-bin /path/to/historical/storage-server \
  --new-bin "$PWD/build-grpc/storage-server" \
  --root "$root/cluster" --out "$root/report.json" >"$root/drill.log" 2>&1
PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 python3 -m pytest -o addopts= -q \
  python/tests/test_rolling_upgrade_drill.py
```

演练覆盖：

- 逐节点更换真实二进制；新进程首次启动即 SIGKILL 后恢复；替换原 Leader 并断言新 Leader。每个停机阶段至少观察 3 秒，且必须收到观察窗口之后的新确认上传。
- 使用程序会话与项目选择持续上传；响应丢失时沿用幂等键，并核对已有分片。仅连接/超时、明确的暂态 503，以及后续补充的 complete 专属 `409 assembly_in_progress` 可限时重试；版本拒绝、502 和其它业务错误均直接失败。回环 HTTP 明确绕过宿主代理。
- 混跑期间启用 cv=7 功能须返回 **503 `cluster_version_too_old`** 且水位不升到 7；首次升级节点在功能启用前可回退旧二进制，再重新升级。
- 全部新版后启用质量流程，核对三节点水位 7；完整重启后检查水位、全部确认对象的 HTTP 内容及三份物理块摘要。持续业务仅为基础上传，不代表混跑期间发布、迁移或完整质检链路可用。
- 在独立旧冷备副本上启动旧程序，追到 `quality_workflow` 时须 apply halt、ready 503，并记录支持版本 5；换回保留的新目录后恢复。候选 learner 的准入是另一项测试，见下节。
- 整集群恢复到升级前冷备：备份内对象全部可读；备份后的确认写入**不在恢复点内**，不能作为无损回滚。

首次真实运行暴露质量流程将版本拒绝错误映射为 409，现按 API 契约修为 503，并补六项 C++ 状态映射断言。初期项目会话夹具、阶段顺序和 502 排查现场均保留，不能计为通过。已证实宿主代理会介入回环请求，显式直连后两轮通过；这不能完整证明历史 502 的来源。证据目录为 `/tmp/sp-mixed-upgrade-20261024/`；临时目录需另行归档。历史证书初始超时的根因仍未确证，不能由代理观察推定已解决。

上述 h2c 记录不覆盖 TLS；后续补验见 [mTLS 专项](#节点-mtls-混合版本升级2026-10-24)。跨机/长时负载、稳定发布组合、快照格式互通、修复 RPC/descriptor 及标注提交的历史语义仍未验收；远端 CI 未运行。上述早先两轮不含候选准入，后续补验见下节。

## 旧版本 learner 准入（2026-10-24）

现有升级 CLI 追加 `old-learner-admission` 阶段，无需增加参数。现场为三个 cv=7 投票节点及独立空目录的第四候选节点；八个 HTTP/RPC 端口在启动前保留，投票节点的 `CLUSTER_NODES` 不含候选。候选启动所需的自身配置不代表它已获现任集群接纳。

最终两轮完整升级演练均通过（`run-3.json`、`run-4.json`），每轮负向观察约 4.05 / 4.10 秒、19 次核对；两轮已提交的 learner 配置索引分别推进到 513 / 543，移除后为 516 / 546。分别重新核验 34 / 37 个原有确认对象的 HTTP 内容与三份物理副本，后续旧版重放拒绝及整集群冷备恢复也完成。汇总见本专项目录的 `result-summary.json`。

测试按当前正式入口执行：

1. 先确认三个 voter 的最高已应用水位均为 7，再停机入队加入 `node-4` 的成员变更；记录 `seq` 与 `admin_op_id`。CLI 退出 0 只表示入队成功，不是准入成功。
2. 启动真实旧包 cv=5 候选；通过现任 Leader 身份查询它的 Membership。至少观察 4 秒，反复核对 Leader 未变、原三节点的 voters/learners 与 `conf_index`/`committed_conf_index` 全部不变。请求保持 pending，未进入 blocked/failed；入队 Leader 的 ready 为 503，候选没有 apply halt。
3. 保留同一候选的数据目录、身份、端口和原队列请求，只将其二进制升级到 cv=7。原请求应随后完成，三个 voter 上已提交配置均出现 learner `node-4`，索引推进，队列清空；候选追平水位 7。
4. 全部重启后检查 learner 配置持久化，候选未成为 voter；再通过正式队列移除 learner，核对配置索引继续推进，并重新验证原有确认对象。

指标按实际发布规则解释：`sp_apply_halted` 与 `sp_admin_queue_blocked` 在从未发生对应状态时可以缺省，但必须有有效的 failpoints/pending 指标、相应日志检查和离线队列状态作证。缺指标不能单独当作通过。首两次尝试误将缺省 gauge 要求为显式 0，失败现场保留，不计为验收通过。

编排器契约回归 **44 项通过**；成员变更冒烟及管理队列相关 pytest **7 项通过**；命令版本与 Raft 成员 CTest **2/2 通过**，均无跳过。本次不修改服务实现，也未重跑完整仓库套件。现场为 `/tmp/sp-learner-admission-20261024/`，临时证据需另行归档。

此项两轮 h2c 仅验证 cv=7 水位下真实 cv=5 候选拒绝、升级为 cv=7 后接纳与 learner 持久化；不覆盖未知/离线候选、promote、直接添加 voter、cv=6 水位的独立边界或跨机环境。节点 mTLS 的后续同场景补验见下节。

## 节点 mTLS 混合版本升级（2026-10-24）

在上述 CLI 添加 `--node-tls`，复用相同历史原型 cv=5 与当前 cv=7 二进制及完整升级/准入/回滚路径。每轮使用全新现场目录和独立短期测试 CA，签发四个节点的双用途证书；私钥权限为 0600。仅节点 RPC 使用 mTLS，业务 HTTP 始终为回环明文，不能据此声称 HTTPS 全链路验收。

```bash
python3 python/tests/cluster_rolling_upgrade_drill.py \
  --old-bin /path/to/historical/storage-server \
  --new-bin "$PWD/build-grpc/storage-server" --node-tls \
  --root "$root/mtls-run" --out "$root/mtls-report.json"
```

TLS 证据与断言：

- CA 验证、目标节点 DNS SAN 验证及 ALPN `h2` 均强制开启；证书身份绑定模式为 enforce，不允许回退明文。证书摘要及实际协议写入报告。
- 从请求头提取调用节点身份，按 `(目标节点, 调用节点)` 缓存连接；访问尚未接纳的第四候选时使用现任成员证书。换二进制、重启及整集群冷备恢复时保留原节点证书。
- 全旧、三次逐节点升级完成、功能启用、全新版本重启、旧冷备恢复七个检查点，各检查三个节点。每轮共 21 组检查、126 个负向控制：明文、无客户端证书、未知 CA 客户端、证书与头部身份不符、错误服务端 CA、错误服务端主机名。
- 负向控制前后须有成功 Membership 调用；结束时清除缓存并建立新的已验证连接。超时不能充当拒绝证据，两个服务端验证控制必须得到证书验证异常。

复跑 `run-2` 暴露编排器仅接受 OPEN/COMPLETE 的错误假设：完成请求响应丢失后，合法会话可能处于 ASSEMBLING。现先核对原摘要、大小与分片，再以原 complete 幂等键继续装配；仅该接口的 `409 assembly_in_progress` 可在原 60 秒预算内重试，其它版本/业务错误仍立即失败，且只有完成成功才计入确认对象。已补响应丢失、错误分片、拒绝码、业务冲突及截止时间契约测试。失败现场保留，不计为通过；这不是服务实现修复。

最终 `run-3.json`、`run-4.json` 两轮完整 mTLS 演练通过，分别验证 **35 / 34 个确认对象**的 HTTP 内容与三份物理副本；各完成 126 个拒绝控制，观察到 TLSv1.3 / h2。旧候选分别保持 pending 约 4.06 / 4.05 秒、19 次配置核对，升级后接纳、重启保留 learner、移除及旧版重放拒绝均通过。随后 `plaintext-regression.json` 完整 h2c 回归通过，验证 33 个确认对象；先前 `run-1` 为修正装配恢复前的一轮通过，单独保留。

编排器最终契约 **87 项通过、0 失败、0 跳过**，含本轮增加的 43 项；成员/管理队列相关 pytest **7 项通过**，相关命令版本/成员 CTest **2/2 通过**，均无跳过。CTest 首次命令漏配动态库路径，加载失败记录另存 `ctest-missing-library.xml`，补齐文首环境后通过；不能把环境加载失败当作已运行服务断言。服务源码与二进制在本专项未修改，未重跑完整仓库套件。

现场与汇总位于 `/tmp/sp-mtls-upgrade-20261024/`；临时证据需另行归档。本专项不证明跨机、稳定发布组合、证书轮换叠加版本升级、真实部署权限、未知/离线候选、promote、快照格式互通或完整业务语义兼容；历史证书初始就绪超时仍未归因，远端 CI 与完整仓库回归未运行。冷备回滚仍不包含备份后确认写入。

## 候选可达性与升票边界（2026-10-24）

在升级 CLI 追加 `--membership-boundaries`，可与 `--node-tls` 同用。原第四候选的版本门控测试保留，另用从未启动的第五身份测试可达性与升票；十个 HTTP/RPC 端口预先保留，TLS 模式为第五身份另签证书。所有操作仅针对新建临时现场。

```bash
python3 python/tests/cluster_rolling_upgrade_drill.py \
  --old-bin /path/to/historical/storage-server \
  --new-bin "$PWD/build-grpc/storage-server" \
  --node-tls --membership-boundaries \
  --root "$root/membership-run" --out "$root/membership-report.json"
```

本专项要求：

1. **从未上报的候选**：在 cv=7 水位入队加入 `node-5`，但不启动该节点。至少观察四秒、多次核对全部原 voter 的角色与配置索引不变；原请求保持 pending，不能 blocked/failed。
2. **曾上线后离线的候选**：停止全部 voter，单独启动真实 cv=7 候选并由客户端读取能力，再停候选、恢复 voter。原 `seq` / `admin_op_id` 继续等待，不能以曾读到的能力代替当前可达性。随后只恢复候选，同一请求应完成准入。
3. **配置应用先后**：达到已应用版本水位 7 不证明更晚的准入配置已应用。用现任 voter 的证书与请求身份读取候选，等待完整已提交角色和索引一致，再允许候选以自身身份查询；不能把查询自身被拒误判为服务故障。
4. **离线 learner 升票**：learner 离线时入队 promote，至少观察四秒，已提交投票集仍为三个原 voter，learner 与配置索引不变，原升票请求继续 pending。恢复后才接纳升票，配置推进为四 voter、无 learner，队列清空；完整重启后角色与索引保持一致。
5. **实际投票与离线移除**：四 voter 中停一台原 voter，另两台原 voter 加新 voter 才能达到 3/4 quorum。先向现任 Leader 发账号上传，要求 503 并有本次新增的 cv=7 拒绝日志；再用演练原已配置的 shadow 项目令牌向原业务节点提交两次基础协议上传，记录确认摘要。恢复原节点后核验三份原 Placement 副本；再停新 voter，经正式队列移除，恢复三 voter 拓扑并重启复核。成员变更不等于副本迁移。

`membership-boundaries.json` 保存分阶段配置、原队列身份、观察窗口与 quorum 写入记录；`membership-quorum-acknowledged.jsonl` 单独保存升票后的两次确认事件。两次写入纳入原有内容/三份物理副本及冷备恢复后的缺失核对。

首次 `mtls-run-1` 在新 learner 的配置应用窗口使用其自身身份查询，日志记录 `Membership` 的 `not_member` 拒绝；第二次在原第四 learner 重启后的配置复核暴露同类窗口。编排器现以现任 voter 身份等待完整配置对齐，并补角色相同但索引落后仍不通过的契约测试。第三次 `mtls-run-3` 等待完整配置 60 秒仍失败：原 voter 已提交配置索引 534，新候选仍停在种子配置索引 0，日志反复报告 pending=527 的 `raft_conf_change_in_flight`。这确认存在服务复制缺陷，不能归为短暂观察时序。三个失败现场均保留，不计为验收通过。

根因是一次 AppendEntries 含多条历史 `raft_conf` 时，上一条尚未收尾即采纳下一条，被单条未提交配置保护持续拒绝。修复在本消息已验证且 Leader 已提交的前缀内逐条持久化提交并收尾；已提交/同一 pending 重发保持幂等，不覆盖截断回滚所需的 previous 配置。启动恢复也仅按持久化提交边界处理历史前缀，未提交尾部继续 pending。新增 C++ 回归修复前有 8 项断言失败；覆盖多个历史配置、两条未提交配置拒绝、部分提交尾部、重复批次、截断回滚、后续心跳提交及提交索引已落盘但配置状态未收尾的恢复。

崩溃范围限制：若多条历史配置已追加、提交边界尚未持久化即崩溃，本次未证明可自动恢复；启动仍可能因多个本地未提交配置而失败关闭，不推断它们已提交。该窗口及真实断电/存储故障注入仍待独立验收。

修复后复跑也保留两类独立失败：`mtls-run-4` 在旧 Leader 下线后未能持续确认写入，旧节点上传 complete 连续返回 409，现场待进一步归因，不能以之后成功轮次关闭；`mtls-run-5` 在最后一个节点就绪后立即启用功能，被 `cluster_version_too_old` 拒绝。readiness 不代表 Leader 每秒刷新的能力表已收敛，编排器现先连续至少三秒观察全成员上报当前版本及同一 Leader，能力缺失、旧版、离线或 Leader 变化均重新计时，记录观察证据后才提交启用请求。该观察不直接读取 Leader 缓存，也不重试任何版本/业务拒绝；相关编排契约已增加持续观察与中断重置断言。

`mtls-run-6` 再次复现旧 Leader 下线期间上传 `assembly_in_progress` 等待耗尽，仍未归因。`h2c-run-1`、`mtls-run-7/8` 已通过升票和重启，但错误地用启用新流程后的账号写入证明基础 quorum：此类请求携带 `request_authorization`、编码为 cv=7，按现有规则须全部 voter/learner 上报，停一台理应拒绝。现分别断言账号写入拒绝与 shadow 项目令牌的基础协议成功，不修改服务门控、不把拒绝请求计入确认对象。此处只证明演练已有兼容认证模式下的基础 quorum，不证明账号业务在成员离线时可写；三个失败现场保留。

最终真实验收三轮均通过；每轮三个离线观察阶段各完成 **18 次**配置核对，持续 **4.04–4.14 秒**，同一队列请求从 pending 转为完成。每轮新 voter 参与两次 3/4 quorum 基础上传，恢复后核对全部确认对象的 HTTP 内容及每对象三份物理副本。配置索引如下（各节点完全一致，完整重启后保持）：

| 现场 | 传输 | 确认对象 | 准入索引 | 升票索引 | 移除索引 |
| --- | --- | --- | --- | --- | --- |
| `mtls-run-9.json` | 节点 mTLS | 41 | 568 | 571 | 593 |
| `mtls-run-10.json` | 节点 mTLS | 45 | 622 | 625 | 647 |
| `h2c-run-2.json` | h2c 对照 | 42 | 678 | 681 | 703 |

两轮 mTLS 各通过原三节点的 **126 个 TLS 负向控制**。三轮冷备恢复各保留 2 个基线对象，备份后 39 / 43 / 40 个确认对象分别经 117 / 129 / 120 次查询核对为不存在；不宣称零数据损失回滚。新服务 SHA-256 为 `f5bc8d13396e550f7cb534dbf716f6f8eea50a9b45df7a8f66399e2119dfd146`；旧包仍为 `83e90980b853d5f3b146f807c2c28168aa06dfcc377d2f29a9d35214295f56cc`，发布包未改。

最终编排器契约 **133 项**、成员/队列/证书相关 pytest **20 项**（含证书 13 项）及 Raft 核心/快照/成员/命令版本 CTest **4 个目标**通过，均无失败、无跳过；成员目标为 **121 项检查**。CTest 使用 `/tmp` 独立包装目录，仅重定向实际测试二进制的数据根；前一次固定夹具目录受基线失败残留污染而中止的记录保留，新增用例现使用每次运行独立子目录。证据为 `/tmp/sp-membership-boundaries-20261024/` 的 `ctest-clean.xml`、`harness-quorum-verified.xml`、`related-verified.xml`、三轮报告与 `result-summary.json`，临时现场须另行归档。本轮未重新运行完整仓库套件或远端 CI。

范围限定：这里“未知”指从未启动/上报、端点已配置的候选，不代表在线 RPC 返回缺失/畸形版本字段。集成中的离线 promote 可能先被版本可达性门控阻挡；`matchIndex < committed_conf_index` 与相等边界由既有 `engine-raft_membership-unit` 的 ControlledTransport 用例独立验证，不能把本轮离线演练宣称为已隔离证明追平门控。仍不覆盖直接添加 voter、部分复制暂停的真实网络 promote、跨机、稳定版本组合、Placement 迁移或完整仓库/远端 CI。

## 混合版本装配中断与续租分类（2026-10-24）

本专项承接上一轮 `mtls-run-4/6` 的上传停滞。对原现场仅使用 `MetaState::openReadOnly`
和 `RaftLog::openReadOnly` 取证，不启动原目录；恢复试验均复制到全新临时根。

| 原失败现场 | 三节点共同会话状态 | 已提交命令链 | 缺失 |
| --- | --- | --- | --- |
| `mtls-run-4` | ASSEMBLING，epoch/租约/总期限为 0，功能未启用 | begin=249、块=251、对象=252 | complete_upload |
| `mtls-run-6` | ASSEMBLING，epoch/租约/总期限为 0，功能未启用 | begin=273、块=275 | put_object、complete_upload |

两例装配节点均为仍运行旧版的 `node-3`，不能把“旧 Leader 下线”误写为装配进程自身死亡。
已确认的停滞机制是：旧路径先提交 `begin_assemble`，请求未完成全部提交时会话停在
ASSEMBLING；重试只等待两秒后返回 409，未启用所有权协议时维护循环明确禁止接管。
原日志不足以唯一确定首次请求在哪个网络/提交调用处被打断；409 不能证明仍有活跃装配者。

两个原失败现场副本分别保持原 cv=5/cv=7 混部角色，用正式账号接口确认启用前仍为
409 `assembly_in_progress`，再显式提交 `resumable-upload-assembly` cv=3 复制边界。
两例都恢复原 upload/Blob，核对原大小和 SHA-256、每节点 HTTP 正文及三份物理副本，
完整重启后再次复核。未删除原会话、未重新上传、未修改原失败目录。
证据为 `/tmp/sp-assembly-failover-20261024/legacy-run-*-node-*.json`、
`legacy-recovery-4/result.json` 和 `legacy-recovery-6/result.json`；均使用修复续租分类前的二进制。

`cluster_rolling_upgrade_drill.py` 现明确在首笔上传和升级前冷备之前启用该功能：
先连续至少三秒观察所有成员支持 cv≥3 与同一 Leader；固定管理幂等键提交，只接受明确
`resumable_upload_assembly.enabled is True`；再等待全部节点查询为布尔 true。
每次升级、重启和旧冷备恢复的检查点继续核对标记。报告记录
`assembly_protocol_precondition`，不把未启用旧协议的原失败改计为通过。
版本/权限/成员/幂等冲突依然不重试；客户端只自动重试 409 `assembly_in_progress`，
保持原 60 秒演练恢复期限。

新前提下第一轮 h2c 完整升级和成员边界演练通过，校验 64 个确认对象。第一轮 mTLS
则暴露独立缺陷：新版 `node-2` 的会话租约仍有约 30 秒、块已提交、续租未进入日志，
HTTP 却在 137ms 后报 `assembly_lease_expired`。现有布尔续租接口把提交不可用、
版本拒绝、代次变化与终态都压成同一 409，不能靠重试此业务错误掩盖。
新增四类确定性回归修复前均失败：快照 pending 导致提交不可用、cv=2 能力门控、
新 epoch 接管、已过期终态；所有失败均断言对象不可见。另补真实已失效租约的分类夹具。

当前源码保留续租 apply 拒绝码：未知提交结果为 503 `database_unavailable`，版本/成员拒绝
仍为对应 503 业务码，真实 epoch/lease 为对应 409、终态为 410。块边界及对象提交前
强制续租共用该分类；失败一律停手，不把 ASSEMBLING 重置为 OPEN、不提前暴露对象。
新增遗留协议回归还覆盖同根重启、未启用不得接管、启用后重装配或只补完成及幂等同 Blob。
修复前四项分类断言失败，修复后装配目标 200 项检查通过；编排器及 SDK 共 191 项、
装配/命令版本/成员三个 CTest 目标通过，均无跳过。

**独立开放的换主窗口**：新构建的 `mtls-run-2` 和 `h2c-run-2` 仍在旧 Leader 下线时
收到 503 `cluster_version_too_old`。前者日志明确为新 Leader `node-2` 拒绝 cv=3；
readiness 与启用前持续能力观察不保证换主后能力表已经重新收敛。两次都按原契约立即失败，
未重试版本拒绝、未延长恢复期限，也未改变服务版本门控。该问题不局限于 TLS，
不能用之后成功轮次宣称连续写入升级已稳定验收；需单独验证换主后的能力刷新与写入准入。
末轮 `mtls-run-3` 通过主升级、全新版本重启、旧版重放拒绝和旧 learner 准入，
72 个确认对象已核对内容与三份物理副本；但四 voter 升票重启后，停一台原 voter
进行 quorum 上传时再次收到 `cluster_version_too_old`，整轮仍计失败，未执行最终冷备回滚。
因此新构建的三次完整验收尝试（mTLS 两轮、h2c 一轮）均未全程通过；
修复前 h2c 的 64 对象成功轮次不能冒充新构建的完整验收。

最终普通构建的三个 CTest 目标通过（装配 200 项检查），Python 为编排器 157 项、
SDK 34 项、成员/管理队列/证书 20 项、三节点故障历史 5 项，共 216 项通过且无跳过。
首次探索性 Python 合跑漏配 RPC 动态库路径，故障历史模块跳过 1 次；该日志保留，
最终 `related-final.xml` 已使用严格服务与动态库环境实际执行全部五类故障，不把跳过计为通过。
新服务 SHA-256 为 `684419dd83bb41f13d49f59f6766b39d1361fd52fa1bfc7ba926d6aaeb46c75c`；
旧包仍为 `83e90980b853d5f3b146f807c2c28168aa06dfcc377d2f29a9d35214295f56cc`。

历史发布包未修改；旧二进制自身的续租误报仍可能出现。缺可证明时间字段的旧会话、
真实掉电、跨机、稳定发布组合及旧 Leader 首次请求具体中断机制仍未由本专项证明。
后续定向验证与失败现场汇总见 `/tmp/sp-assembly-failover-20261024/result-summary.json`；
临时证据须另行归档，不与此前全量套件统计累加。

## 第一轮定向验证记录（2026-10-24）

- 5 个相关 CTest 目标全部通过；新增 `engine-workflow-unit` 完成 217 项检查。
- 本文列出的 4 个流程 HTTP 文件与 4 个相关旧测试文件合跑：40 项通过，0 失败、0 跳过。补充转换器正文判权后，权限矩阵 9 项另行复跑通过。
- 原有流程文件 10 个用例倒序运行全部通过，持久性用例也已单独运行通过。
- 三节点故障历史用例最终连续 3 次通过，其中最后 2 次使用重新构建的 gRPC 二进制。
- 定向回归发现普通转换创建在缺少 `data.convert` 时返回 503；网关补充正文解析后的权限初判后返回 403，apply 的撤权复核仍保留。

以上是第一轮本机定向验证记录，不能外推全量仓库测试、CI 或跨机验收。后续全量执行、异常处置与剩余缺口见[后端测试覆盖矩阵](backend-test-coverage-matrix.md)。

## 2026-11-10 src 评审整改定向回归

对应 [cv=9 发布门槛](release-acceptance.md#2026-11-10-评审整改cv9的发布门槛) 与
[cv=9 升级与恢复](distributed-operations.md#cv9-评审整改升级与恢复2026-11-10)。本轮只记录**实际执行**的
定向结果，不累计包装为全量验收；环境为 WSL 本机、普通构建（节点 RPC 关闭的单节点引擎）。

| 层次 | 入口 | 本轮结果 | 未覆盖 |
| --- | --- | --- | --- |
| C++ 工作流/配置/身份/撤回 | `build/engine-workflow-unit` | **393 项检查通过**（新增 R01 配置类型矩阵与旧日志恢复、R02 创建/重放/purge/矛盾、R05 撤回与保留期） | 三节点换主、真实旧二进制 |
| C++ 审核分页 | `build/engine-annotation-unit` | **446 项检查通过**（新增序号 1/2/3 limit=1、损坏正文、扫描截断与游标推进） | 真实 HTTP 并发追加 |
| C++ 请求解析 | `build/storage-unit` | **362 项检查通过**（query `%2F` 接受、path 仍拒绝、双重编码与非法百分号） | 反向代理链路 |
| C++ 命令版本 | `build/engine-command_version-unit` | **199 项检查通过**（最高版本 9、quality_workflow 最低仍为 7、写请求显式 9） | 真实旧候选准入 |
| Python 真实 HTTP | `test_quality_workflow.py` 4 项 + `test_annotation_smoke.py` 1 项 + `test_workflow_repair_compatibility.py` 1 项 | **6 项通过**（422 不停止 apply、配置/purge 生命周期、自动与重复撤回时间、含 `/` 游标翻页、审核分页、真实 1 秒 TTL 回收后 409/410） | 完整 pytest 套件、三节点、故障注入 |

**后续执行（2026-11-11）**：

- 全量 `ctest --test-dir build -j2` 为 **31/31 通过**（无并发构建负载）。此前一轮与 gRPC 构建
  并发执行时 2 个时序敏感用例失败，串行复跑均通过；该差异记录为负载干扰，不把并发失败轮次
  计为通过。
- 定向 Python 6 项全部通过（含真实 1 秒 TTL 与 `/` 游标）。
- `build-grpc` 实际启用 `SP_HAVE_NODE_RPC`（proto 对象、957 个 grpc 符号、链接
  `libgrpc++.so`），三节点 `test_distributed_smoke.py` **8 项通过**。
- 全量 `ctest --test-dir build-grpc -j2` 在构建完成后单独执行为 **31/31 通过**；首轮与构建
  并发时 `engine-assembly-unit` 因命令尚未链接完成报 BAD_COMMAND，构建结束后单独复跑通过。
- 按 [cv=9 发布门槛](release-acceptance.md#2026-11-10-评审整改cv9的发布门槛)的 Python 清单以 gRPC 二进制执行
  （`test_quality_workflow`、`test_annotation_smoke`、`test_workflow_concurrency`、
  `test_workflow_permissions`、`test_training_invariants`、`test_training_gc`、
  `test_training_delivery_e2e`）：**39 项通过、0 失败、0 跳过**（348.6 秒）。

**仍未执行**：全仓库全量 pytest、故障注入构建、真实旧二进制错误日志恢复
（`test_workflow_repair_compatibility.py` 中该项在缺少 `SP_REVIEW_OLD_SERVER_BIN` 时按设计
跳过）、三进程换主/快照追平、旧候选准入与 Web 浏览器套件（本机 `web/node_modules` 已清理，
需先 `npm ci`）。因此 R01 的"真实旧日志目录恢复 + 旧二进制拒绝启动"、版本 8→9 的跨节点
验收仍为未完成项，不得以本机定向绿灯关闭。

## 缺口补强程序

前端与后端的测试缺口程序（fuzz、夜间演练、真实后端浏览器 E2E、压测、视觉/可访问性基线等）
由本小节统一记录入口与未闭环边界。核对日期 2026-10-27；历史结果来自本机 WSL 与实际执行的
浏览器引擎，包含当时未提交的工作区修改，只代表该环境，不外推 CI、物理介质掉电或跨机。
各轮**实际**执行结果与机器可读证据索引在 `scripts/existing_checks_evidence.md` 的对应日期
小节，历史数字不累加为一次全量验收。**未闭环项不得当作已通过。**

### 运行方式

```bash
# 全部新增测试（串行，浏览器约 2 分钟；fuzz 短跑）
python3 scripts/run_gap_tests.py --json-out /tmp/gap.json

# 仅后端
python3 scripts/run_gap_tests.py --only backend

# 仅前端；跨浏览器缺失时显式失败
python3 scripts/run_gap_tests.py --only frontend --require-browsers

# 后端真实演练（示例）
SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
  python3 scripts/nightly_drills.py --only failover-rto --out /tmp/nightly.json
```

统一入口串行执行；各程序另有前置（build-grpc 二进制、failpoints 构建、浏览器依赖、
sudo/netem、真实录制文件等），缺前置必须报 SKIP 或非零退出，不得 exit 0 冒充通过。
2026-10-26 第二轮本机复跑为 **13/13 步 PASS**（后端 pytest 124 项 + fuzz + 11 个前端程序）；
同日初轮的 `test_nightly_drills`/`test_perf_gate`/`test_io_fault_drill` 为 43 passed。
这些数字只覆盖当时的本机程序，不代表 CI、跨机或跨浏览器联合验收。

### 仍未闭环的边界（截至 2026-10-27）

- **旧版本二进制组合**：`upgrade_matrix.py` 已支持 `--release-dir`，但仓库与 `/tmp` 没有历史
  `storage-server`，组合按设计 exit 2；`--current-only` 与 `direct-voter` 已真实通过。缺历史
  二进制不是脚本缺失，需发布包或旧镜像。
- **真实 chaos 长跑**：`nightly_drills.py --only chaos` 默认约 1800s，未执行；failover/rebuild/
  rotate 已真实执行。
- **WebKit 实跑**：程序已有、二进制已下载，缺 GTK4/GStreamer 系统库（需 sudo），当前 SKIP。
- **64 并发 / 5 分钟 soak 与门禁**：`perf_gate.py` 只记录了 10s 与 c64 基线；c64 出现 559 个
  503（`service_unavailable`/`database_unavailable`），是背压还是写路径瓶颈尚未判定；没有
  5 分钟稳定基线，也未启用 `--gate`。
- **像素基线（已移除，2026-12-07）**：原 `web/smoke_visual_pixels.mjs` 与
  `web/test_fixtures/visual_pixels/`（32 张 PNG，4 页 × 4 宽度 × 亮/暗）已从仓库删除。
  原因：基线绑定 Chromium/字体/OS，换 runner 必须重录，从来不是跨机器门禁；而任何一次
  可见的样式改动都要连带重录 32 张二进制图，评审里看不出改了什么。现在这一层由
  `smoke_visual_layout.mjs`（18 页 × 4 宽度 = 72 个状态的几何基线，JSON、可 diff）承担
  布局回归；配色、阴影、圆角与主题适配**不再有自动门禁**，改样式时按 `DESIGN.md` 的
  对比度表与 §窄屏与触屏改编 人工核对。
- **真实转换器**：标注 E2E 的 preview/QC 包由夹具经公开接口构造，未执行真实
  `lerobot-v3-preview`/`lerobot-event-qc`；真实 `jsonl-compact` Worker 已由转换 E2E 覆盖。
- **真实介质 / 跨机**：IO 只覆盖只读目录与 RLIMIT_FSIZE，不含 EIO、掉电、跨机网络；netem
  程序因非 root 未真实注入。
- **代理环境**：Python 演练默认受宿主 `http_proxy` 影响，现场证据使用 `env -u ...` 直连；
  `io_fault_drill` 已对自身回环请求禁用代理，`nightly_drills`/`perf_gate` 尚未统一处理。
