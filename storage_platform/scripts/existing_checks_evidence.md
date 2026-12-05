# 既有后端/前端检查的现场执行证据（更新至 2026-10-28）

> **2026-10-28 状态更新：尚未全绿。** 最新记录为非 CI 测试进度与未闭合问题（历史报告已从仓库移除，见 git 历史）。当前候选首轮 c64 有 62 次失败，p99 12918.64 ms，21 项门禁中 11 项违反；定向 3/3、恢复契约 6/6、集群回归 2/2 通过，后续复验未完成。本次核对中原 /tmp 证据目录随后消失，详细日志当前不可访问，已将先前成功读取的关键数字另存仓库。以下“最新/最终/保留”均为历史时点描述，不证明原始文件现在仍在。

## 2026-10-27 增量验收（最新）

本轮按保存恢复 → 多分片上传恢复 → 后端组合故障 → 三引擎真实业务链路 → 混合负载
的顺序推进，不改 CI、不新建框架、不提交或 push。证据根目录为
`/tmp/sp-recovery-20261027/`，机器可读总索引为其中的 `evidence-index.json`。
前轮 Worker、30 分钟 Chaos 和真实转换证据仍引用
`/tmp/sp-nonci-20261026/evidence-index.json`，不冒充本轮重新执行。

| 验证层 | 本轮结果 | 证据 |
|---|---|---|
| 原生全量构建 / CTest | 修复后的同一验收二进制，31/31 通过，零失败，249.58 秒 | final-native-build.log、final-native.log、final-native.xml |
| Chromium / Firefox / WebKit 真实标注与上传 | 新二进制 6 条链路通过，合计 108 次业务阶段，零失败 | postfix-browser-matrix.json；索引中各 result.json、trace.zip、final.png |
| 三节点历史与组合故障 | 新二进制 7 项通过，零 skip | postfix-python.xml；两个 combined-history.json |
| 工作流并发重试 / 审核竞争 | 新二进制 4 项通过，零 skip | postfix-python.xml |
| 分布式烟测 / CA 重叠证书轮换 | 新二进制 8+1 项通过，零 skip | postfix-python.xml、postfix-python.log |
| 性能结果语义与读写完整性回归 | 新增读失败原始证据回归后 46 项通过，零 skip；后端/TLS/性能语义合计 66 项 | postfix-python.xml、postfix-python.log |
| Web 契约脚本 | 29 PASS / 0 FAIL，串行执行 | web-full-final.log |
| 25 文件部分失败 / 刷新恢复 | 通过；24 个成功项持久化，仅补失败项 | folder-browser-final.log |
| TypeScript / Vite 生产构建 | 通过 | web-build-final.log |
| 混合大小持续读写 | 修复后独立 900 秒通过：4689 写、56066 带载读，零失败，任期不变；最终三节点 ready/lag=0/未 halted | mixed-applied-isolation-acceptance.json、mixed-applied-isolation.json；保留全部失败现场 |
| 正式 N-1/N-2 五组合 | 输入阻塞，明确 exit 2 | formal-upgrade.json、formal-upgrade.log |

### 实际发现与修复

- 同批文件部分失败时，已成功文件原先没有立即写入文件夹 Blob ID，刷新会重新建会话
  并重传。现在单文件完成校验后同步持久化，再清单文件恢复记录。WebKit 又复现旧
  React state 在渲染时覆盖最新作业 ref，导致完成进度回退；删除该回写后，WebKit
  真实上传恢复连续两次通过，Chromium/Firefox 亦通过。
- StrictMode 恢复会话可能并发 GET session，服务端两次轮换 CSRF 后，迟到旧响应使
  续传 PUT 返回 403。AuthClient 现在只合并同一客户端的在途恢复读取；成功不缓存、
  失败允许重新读取，并有延迟响应的运行时回归保护。
- WebKit 会拒收 HTTP 回环入口的 Secure Cookie。测试入口改为临时 HTTPS，保留
  真实 Secure/HttpOnly/SameSite 属性；没有降低服务端认证配置。Firefox select 文本
  改读 option 的文本，保留原 #0 / 帧数断言。
- 新二进制复验又发现 WebKit 在重新登录恢复原路由后，测试重复 goto 同一 URL 会
  整页重载，取消刚自动发出的 POST claim。测试改为验证恢复的 hash，并等待真实
  201 或明确 lease_conflict 409 响应完整接收；没有放宽未确认写入的失败判据。
  修复后 WebKit 定向复测和三引擎标注复测均通过，原失败 result/trace 保留。
  首轮 Chromium 另有一次非注入 GET 的 ERR_NETWORK_CHANGED，原样连续复测
  通过；该次传输波动未复现、未确认根因，也未加入错误豁免或改写成通过。

真实标注测试覆盖发送前断网、提交后丢响应、租约被另一登录 context 轮换、真实 401，
以及换用户后不重放旧草稿。上传测试覆盖确认分片后刷新、错误目录零写请求、已确认
分片/已完成文件零重传、发布后 SHA256 校验和持久化配额耗尽。故障注入不伪造成功。
浏览器取消旧 GET 与已确认成功后主动丢弃的响应体单独记账：后者限 204、HEAD 的
2xx 和分片 PUT 的 200；没有成功确认的写入取消、其他网络错误、5xx 和页面异常仍失败。

### 后端组合故障与性能口径

两个组合场景分别验证不同候选 CAS 竞争及同键幂等重试，再叠加旧 Leader 隔离、
换主、120 次已确认包创建推动快照、远端安装、删除活对象物理 chunk 后 repair、孤儿
GC；最终逐节点检查全部已确认包、发布历史/Manifest/latest、幂等响应、对象字节、
ready、lag=0 和未 halted。旧成员隔离时无法确认全成员 v3 能力，生产事件证明实际
安装 v2 回退；不能用配置值 3 代替能力协商。两个现场均 complete=true。

bench_write_path.py 轮转 1 KiB / 1 MiB / 4 MiB 唯一内容，保留每种大小的结果。完成
响应必须含非空 Blob ID 且 size/SHA256 正确；读探针逐字节比较完整固定 1 KiB 内容，
等长损坏也失败。perf_gate.py 拒绝混合负载与旧 1 KiB 基线比较，并要求读样本完整，
当前结果或基线有读失败即拒绝。一次混合负载不自动生成已接受基线。

初次 55 项组合执行中，11 项后端业务通过；性能的一项旧夹具因新增读采样必需条件
而失败，补齐有效读证据后性能 44 项全过。保留初次 XML，不将其改写成全绿。
15 秒预检两次都无读写失败；首个验收表达式错误地要求负载采样末点 lag=0，实际
该点为 1、最终屏障三节点均为 0。已修正为校验 final_nodes 的 ready / lag=0 /
未 halted，第二次预检 60 次写、703 次带载读通过。负载窗口 lag 与最终恢复状态分别记录。

随后长跑发现真实失败：首个 900 秒计划在约 180 秒出现 RPC 超时、任期增长和读写
503，保留现场后中止。增加 ticker/选举观测后，独立 300 秒诊断样本完成 2383 次写、
失败 6 次，带载读成功 24299 次、失败 14 次；最终节点恢复 ready/lag=0 不抵消这些
运行期失败。该样本未复现任期增长，表明不能把全部错误仅归因于换主。读探针现在
把错误状态、request_id、Retry-After、完整性异常与传输异常写入 responses.jsonl。
随后 240 秒运输诊断还原了超时和服务端时序，控制连接仍为 READY；同类重复日志
存在无新增数据的 fsync，且大块流量与控制 RPC 共用 HTTP/2 连接。先修复逐条完整匹配
后的幂等免写，并用 native 回归验证缺条目、任期冲突、正文变化、重开持久化仍走写入
路径；免写单独复测仍有失败，不能作为问题已闭合的证据。

再把块/快照/repair 与 Raft/ReadIndex/Membership/提交转发分成每 peer 两条连接，显式
使用独立 subchannel pool，防止 gRPC 在两个 channel 间再次复用传输。真实 gRPC
回归在 8 MiB 写 RPC 阻塞时验证心跳成功，并检查服务端所见 TCP peer：同类复用、
两类不同。Raft core 完整单测通过。相同负载独立 240 秒复测完成 1960 次写、21513
次带载读，零业务失败、任期不变、最终三节点 ready/lag=0/未 halted。仍保留一次恢复
成功的底层 RPC 超时，不声称运输层绝对零超时；独立 900 秒计划在 561.84 秒首次读失败，共 10 次读失败、无写失败，保留现场后中止；正在检查已有 1 秒读取预算与 quorum 阶段 300 毫秒窗口的冲突。以上结果
均不作为已接受性能基线，不把短预检外推为长跑通过。

### 长跑继续发现的阻塞

连接隔离后的长跑在 561.84 秒首次出现读失败，共 10 次 GET 503，无上传失败，
任期未变。同期两个副本 AppendEntries backend 分别停顿 494/634 毫秒，而读取
quorum 错用写复制的 300 毫秒窗口，早于入口已有的 1 秒读取期限返回失败。
新增确定性 500 毫秒副本延迟、前阶段耗时后的共享期限及换任拒读回归，旧实现
364 项检查中 2 项失败（read-deadline-before-test.log）。已改为三个读取阶段共用
原有 1 秒期限；未改变 RPC deadline、写复制期限、quorum、新鲜性或领导身份条件。
修复后的全量构建和 Raft core 回归通过（33.50 秒，read-deadline-native.log）；新二进制 SHA256 为 0526ad075acd0fc0db969ecaa7f67dd4a42bd2e848a70574fb024d3347e7986c。该修复后的长跑读请求暂无失败，但出现一次 PUT 503，故再次保留现场并中止（mixed-read-deadline-failure.json）。普通副本日志追加与提交边界改为一个同步批次，真实 DB 写失败、重开、重放提交及 handler 写次数回归通过（append-batch-native.log，29.12 秒）。随后独立长跑仍出现一次完成上传 503（mixed-append-batch-failure.json），表明该优化不足以闭合。继续验证 last_applied fsync 对日志主锁和心跳的耦合，失败现场全部保留。

阻塞回归在保留旧主锁时稳定复现：386 项检查中仅一项失败，明确是 last_applied 同步写入阻塞后续心跳（applied-isolation-before-test.log）。现将 applied 写入独立串行，边界改为原子发布；open/close 和快照安装收尾同时排斥该写入，避免 DB 释放及旧边界覆盖。同步持久化成功前仍不发布 applied。拆锁后同一 386 项 native 检查通过（applied-isolation-native.log，29.51 秒）。独立 900 秒混合负载通过：4689 写、56066 带载读，零失败；三种写入大小各有超过 1500 个确认样本，任期 1→1，lag 最大 4，最终三节点 ready/lag=0/未 halted。验收二进制 SHA256 为 28f59c2b4f97c1c7968894b67b941da5ab35296c4374cc4686e5a32c097209fc。成功长跑仍有 19 次 last_applied 同步写入超过 100 毫秒，以及 39 次已恢复的底层 AppendEntries RPC 失败；proposal timeout 为零，不将它们隐去或描述成运输层绝对无超时。诊断汇总为 mixed-postfix-diagnostics.json。本次不是已接受性能基线；完整 native/后端/TLS/浏览器和旧基线门禁复验继续执行。

### 新二进制独立 c64 门禁发现的后续问题

完整 native 31/31、后端/TLS/性能语义 66 项和六条浏览器链路已通过，但随后独立
300 秒 c64 门禁未通过：4234 次成功、8 次 database_unavailable（失败率
8/4242，约 0.189%）；p50 4414.69 ms、p99 7522.51 ms、lag 最大 47，
21 项门禁检查中 14 项违反。没有把这些错误归类为背压或放宽阈值。
原始结果 postfix-c64/write-path.json、门禁 postfix-c64-report.json、
三节点日志和原始响应 /tmp/sp-bench-z_vakfxd/ 均保留。任期仍为 1→1，最终三节点
恢复 ready/lag=0/未 halted；这不抵消运行期失败或性能退化。
当前继续用既有 Raft core 套件定位复制进度与提交窗口，不宣称本轮所有验收已完成。

随后新增无 ticker / 无后续客户端流量的确定性追赶回归：旧实现 389 项检查中
2 项失败，明确复现冲突回退后及多批日志尾部依赖外部派发的问题。已补真实进度
变化后的主动续传，并复用当前任期、有效前缀、覆盖剩余尾部的排队作业；
Raft core 389 项检查通过（c64-coalesced-native.log，33.09 秒）。
当前候选 SHA256 为 ba2a246e0b9df967b5b0cea157c60e957fb5ca2a9e357d30971ef32599ebf624，
不把上一候选的完整 CTest/浏览器/900 秒结果冒充该候选复验。

主动续传单独修改后的 300 秒门禁仍有 32 次失败；队列复用后的独立 300 秒门禁
仍有 169 次失败，分别保留 catchup-c64-report.json 和 coalesced-c64-report.json。
这两次分别为 1921/1948 次成功、6.26/6.39 ops/s；均没有接受为新基线。
诊断还制作了仅关闭新增主动续传块的临时对照二进制，之后已逐字恢复正式源码并重建，
当前二进制 SHA 与实验前一致；对照不是正式发布物。相邻 60 秒诊断中，对照 312 成功、
5 失败，启用版本 237 成功、110 失败；均不能作为验收结果。详见
replication-ab/control-metadata.json、comparison.json 和两个独立节点根目录。

三轮压力结果中，单位成功上传的设备写入量和 flush 次数接近，但设备 await 从约
0.536 ms 变为 1.242/1.102 ms；apply/last_applied 平均耗时也从约 2.5/2.7 ms
增至约 5.6/5.9 ms。无业务负载的 200 次独立 4 KiB 写入+fsync 诊断中位
4.16 ms、p99 9.09 ms，记录于 replication-ab/fsync-probe.json。
这些证据显示共有持久化路径存在时变减速，但没有单独确认底层原因，也不足以
把全部失败归因于宿主或排除代码影响。当前继续完整重编译与分层回归，性能门禁
维持 failed；不放宽原基线、零失败规则、RPC/提交期限或持久性要求。

### 尚未覆盖的外部边界

用户指定的 `/home/user/zerobot/daq/test` 仍为空，正式 N-1/N-2 不能闭合；源码重建包
不能替代发布来源。单宿主三节点和网络 namespace 不能证明真实跨宿主、交换机故障、
物理掉电可靠性。真实转换仍只有一份实录 HDF5，不等于多设备、多相机布局和损坏输入
语料库验收。CI 按用户要求排除，以上缺口不转 skip 或整体通过。

> 本文前半保留初轮现场记录；旧的“未执行/缺环境”不代表最新状态。后续授权的非 CI
> 补强见文末同日小节。CI/workflow 不在本轮修改范围。

## 前轮非 CI 收口结论（2026-10-26）

本机可执行项目已完成修复与最终实跑：全量构建、CTest 31/31、相关 Python/Worker
336 项和真实 QC E2E 1 项均通过且零 skip；四种浏览器配置全部实跑通过。
同一验收二进制完成三次独立 300 秒 c64 采样及第四次独立门禁，合计 21825 成功、
零失败；真实 HDF5→转换→preview→标注→QC→审核台 12 阶段通过，
8 个下载产物 SHA256 复核一致。实际样本质量结论仍为 REVIEW。
30 分钟 Chaos 53 次故障、159 次最终读回通过，三节点最终 ready、lag=0、摘要一致；
netem、故障恢复、证书轮换、重建和 IO 注入最终实跑均通过。
历史源码回移构建的五组合矩阵 5/5 通过，另有 N-2 水位启动拒绝检查通过。

**正式 N-1/N-2 发布物验收仍未闭合**：用户指定的 /home/user/zerobot/daq/test
目前仍为空，原入口按缺输入保留 exit 2 / blocked，未改为 skip。
本地历史回移包不能代替正式来源证据，也未放入该目录。CI 保持用户排除状态。
机器可读索引为 /tmp/sp-nonci-20261026/evidence-index.json；
其 runtime_acceptance 为 passed，但总体仍为 acceptance_incomplete，
唯一剩余外部输入为正式发布物及其真实五组合验收。所有结果仅覆盖本机验证范围。

以下按执行先后保留现场历史记录，早期失败和中间候选均不删除、不冒充最终基线。

本文件记录“**本轮之前已有脚本、但本轮没有实际执行**”的检查在本机 WSL 上的真实运行结果，
用于回答“这些演练到底能不能跑、跑出什么”。所有条目都是**实际执行**（不是 `--dry-run`），
失败条目原样保留错误，不用 skip/dry-run 冒充通过。

- 机器：DESKTOP-8QVN1KC（WSL2，Ubuntu），12 核 / 15 GiB，Python 3.12.3，OpenSSL 3.0.13。
- 后端二进制：`build-grpc/storage-server`（mtime 2026-10-26 11:51，启用节点 RPC 的构建）。
- 执行顺序：实际为 io_fault（最轻）→ perf → failover-rto → rotate-certs → rebuild → 跨浏览器，
  按“轻 → 重”串行；开跑前确认没有遗留 `storage-server`/`chromium` 进程，
  每条结束后确认无残留（最后复查：0 个遗留进程）。
- 下文小节编号沿用任务清单的顺序（failover / rotate / io / perf / 浏览器），与执行先后无关。
- 说明：执行期间另一个 agent 正在 `cmake --build build-grpc --target engine-service-unit`，
  重负载演练（failover/rotate/rebuild）都在其开始前完成；perf 采样时 load average ≈ 1–2。

## 初轮结论表（历史记录）

| # | 命令（简） | 退出码 | 耗时 | 结论 |
|---|-----------|--------|------|------|
| 0 | 环境预检：二进制 + `LD_LIBRARY_PATH` + io 注入自检 | 0 | < 2 s | 必须设 `LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib`，否则 54 个传递依赖解析失败 |
| 1 | `nightly_drills.py --only failover-rto --rto-rounds 1` | **0** | 9.0 s | **PASS**：kill node-1 → node-2，选举 RTO 0.810 s、写恢复 1.981 s、完整性 OK（阈值 900 s） |
| 2 | `nightly_drills.py --only rotate-certs` | **0** | 58.2 s | **PASS**：14 个阶段、15 个对象、旧 CA 拒绝生效 |
| 2b | `nightly_drills.py --only rebuild`（可选） | **0** | 73.6 s | **PASS**：snapshot / log-only / rebootstrap 三场景 ALL PASS |
| 3 | `io_fault_drill.py --mode rlimit-fsize`（修复前） | **1** | 2.4 s | **FAIL（脚本缺陷，见问题 1）**：服务端启动即退出，注入未发生 |
| 3b | 同上 + `MAX_FILE_SIZE=33554432`（绕开缺陷） | **0** | 23.1 s | **PASS**：SIGXFSZ(-25) 崩溃、无假成功、无半提交、重启后健康 |
| 3c | 修复 `MAX_FILE_SIZE = PART_SIZE×16` 后按原命令 | **0** | 23.1 s | **PASS**：不再需要手工注入 `MAX_FILE_SIZE`；SIGXFSZ、无假成功、重启健康 |
| 4 | `perf_gate.py --record-only --duration 10 --concurrency 1,64` | **0** | 29.0 s | 记录 13 个指标；c64 有 559 个 503（仅记录，未开门禁） |
| 5 | `node smoke_cross_browser.mjs --require=webkit` | **2** | 9.9 s | chromium/chromium-mobile/**firefox** 全 PASS；**webkit 缺系统库**，按 `--require` 计失败 |

## 环境与前置（可复现的最小环境）

```bash
cd /home/user/zerobot/daq/storage_platform
export LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib
export SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server
```

`LD_LIBRARY_PATH` 是硬前置：`build-grpc/storage-server` 的 RUNPATH 只覆盖直接依赖，
gRPC/absl/upb 的**传递**依赖靠它解析（未设置时 `ldd` 报 54 个 `not found`，进程直接起不来）：

```
libupb_wire_lib.so.58 => not found
libupb_mem_lib.so.58 => not found
libabsl_statusor.so.2605.0.0 => not found
...（共 54 条）
```

设置后 `ldd | grep -c "not found"` = **0**，二进制可正常启动。注意：`failover_rto_drill.py`
等脚本自身会在 `child_env()` 里补这条路径，但**直接用 `build-grpc/storage-server` 做别的检查
（例如 io/perf 的子进程）时不会**，所以统一在 shell 里导出最稳。

## 1. 故障转移 RTO（failover-rto，1 轮）

```bash
env -u http_proxy -u https_proxy -u all_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY \
  python3 scripts/nightly_drills.py --only failover-rto --rto-rounds 1 --out /tmp/lead-failover.json
```

- 退出码 **0**，wall **9.06 s**；`nightly_drills` 判定 `passed (1/1，总耗时 9.0s)`。
- 结构校验全过：`exit_code` / `artifact` / `rounds_present` / `rounds_expected`（1/1）/
  `rto_threshold`（max election 0.810 s、max write 1.981 s，阈值 900 s）/ `integrity`（故障前
  对象均可完整读回）。
- 产物内联于汇总（工作目录已被 nightly 清理）：

```json
{"bin": ".../build-grpc/storage-server",
 "rounds": [{"round": 0, "killed": "node-1", "new_leader": "node-2",
             "rto_election_s": 0.81, "rto_write_s": 1.981, "integrity_ok": true}],
 "nodes": ["node-1", "node-2", "node-3"], "baseline_blob": "7690dfe6f6de014ce8eea37c553d11ba"}
```

- 日志：`/tmp/lead-failover.log`；汇总：`/tmp/lead-failover.json`。

## 2. 证书轮换（rotate-certs）

```bash
env -u http_proxy -u https_proxy -u all_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY \
  python3 scripts/nightly_drills.py --only rotate-certs --out /tmp/lead-rotate.json
```

- 退出码 **0**，wall **60.2 s**（步骤自身 58.2 s）。
- 校验：`old_ca_rejected=True`、`objects=15`、`phases=14`，产物
  `/tmp/sp-nightly-*/cert_rotate.json`（临时目录随后被清理，摘要见 stdout_tail）。
- 14 个阶段依次为：`initial` → 三节点同 CA 换证（各 ~1.8–2.8 s）→ 双 CA 过渡（各 ~2.5–3.0 s）
  → 新 CA 叶子证书 → 收紧信任 → 旧 CA 拒绝；每阶段校验三份物理副本与历史对象读回。
- 日志：`/tmp/lead-rotate.log`；汇总：`/tmp/lead-rotate.json`。
- 说明：这是**单机回环**演练（`scope=single-host-loopback`），不代表跨机验收。

## 2b. 空目录节点重建（rebuild，可选，已执行）

```bash
env -u ... python3 scripts/nightly_drills.py --only rebuild --out /tmp/lead-rebuild.json
```

- 退出码 **0**，wall **75.7 s**（步骤 73.6 s），三个场景全 PASS：
  `snapshot: ALL PASS` / `log-only: ALL PASS` / `rebootstrap: ALL PASS`（脚本输出含 `ALL PASS`）。
- 关键实测：重建节点 `node-2` 空目录启动后 **1.22 s** 首次 `/health/ready` 200，
  `applied_index` 追平 Leader 的 `commit_index`；重建后经该节点自身用项目令牌读回对象
  **200 / 102400 B 逐字节一致**；其它两节点全程就绪、Leader 未变；修复巡检后重建节点重新
  持有块副本；`inspect-state` 显示各节点项目集合一致。
- 日志：`/tmp/lead-rebuild.log`；汇总：`/tmp/lead-rebuild.json`。

## 3. IO 故障注入（rlimit-fsize）——**发现并已修复脚本缺陷**

按任务给定的原命令执行：

```bash
env -u ... python3 scripts/io_fault_drill.py --mode rlimit-fsize --out /tmp/lead-io-rlimit.json
```

结果：**退出码 1，wall 2.4 s，注入根本没有发生**。服务端在被注入限制之前就退出了：

```
状态：FAIL [rlimit-fsize] RLIMIT_FSIZE 写超限
  ok   bootstrap: 项目 cccccccccccccccccccccccccccccccc 与写令牌已引导
  FAIL drill: DrillError: storage-server 提前退出（code=1），日志 .../logs/rlimit-fsize.log
```

服务端日志（唯一一行）：

```
配置错误: PART_SIZE 与 MAX_PARTS 不匹配：当前组合无法覆盖 MAX_FILE_SIZE
```

原因（详见“问题 1”）：该模式把 `PART_SIZE` 降到 `2 × RLIMIT_FSIZE = 4 MiB`，但没有同时调小
`MAX_FILE_SIZE`，与 `MAX_PARTS=16384` 的默认值组合非法。

**绕开缺陷后的实际注入结果**（只是把 `MAX_FILE_SIZE` 透传进子进程，未改任何脚本）：

```bash
env -u http_proxy -u https_proxy -u all_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY \
    MAX_FILE_SIZE=33554432 \
    python3 scripts/io_fault_drill.py --mode rlimit-fsize --keep --out /tmp/lead-io-rlimit-clean.json
```

- 退出码 **0**，wall **23.1 s**，9 项检查全 ok：
  - `ready`：端口就绪，`RLIMIT_FSIZE=2097152`；`inject`：`PART_SIZE=4194304`；
  - `no_fake_success`：分片上传 **报连接中断**（`Remote end closed connection without response`），
    不是 200；
  - `crash_after_write_error`：服务端因 **SIGXFSZ（code=-25）** 退出；
  - `restart_clean`：去掉限制后重启就绪；
  - `no_half_commit_visible`：残留对象 404（不可读）；
  - `complete_after_restart`：残缺会话 `complete` 被拒 **409**；
  - `healthy_after_restart`：重启后小对象上传并读回 **200 / 262144 B**。
- 产物：`/tmp/lead-io-rlimit.json`（按原命令的 FAIL 报告）、
  `/tmp/lead-io-rlimit-clean.json`（绕开缺陷后的 PASS 报告）、
  `/tmp/sp-iofault-uv94tha8/`（`--keep` 保留的数据目录与服务端日志）。

## 4. 性能基线记录（perf_gate --record-only）

```bash
env -u ... python3 scripts/perf_gate.py --record-only \
    --baseline /tmp/perf-baseline.json --duration 10 --concurrency 1,64 \
    --report /tmp/lead-perf-report.json
```

- 退出码 **0**，wall **29.0 s**；只运行了可用的 `write-path` probe（没有 `--endpoint` /
  指标对，`http-concurrency` 与 `read-share` 按设计不参与），记录 13 个指标。
- 基线：`/tmp/perf-baseline.json`（本次写入）；报告：`/tmp/lead-perf-report.json`。
- 数值（直连，代理已从链路移除）：

| 并发 | ok | fail | ops/s | p50 | p99 | 失败分布 |
|-----|----|------|-------|-----|-----|----------|
| 1 | 26 | 0 | 2.56 | 359 ms | 606 ms | — |
| 64 | 13 | 559 | 0.99 | 4672 ms | 4875 ms | `503 service_unavailable` ×409、`503 database_unavailable` ×150 |

- 同一命令在“代理仍在链路”时得到另一组数（见问题 2）：c1 `1.68 ops/s / p50 580 ms`，
  c64 `1.56 ops/s / p50 4753 ms`、**failed 922**。两次都保留，用于说明代理对测量的影响。
- 说明：`--record-only` 只记录不门禁；c64 的 503 是本机三节点集群在 64 并发下的**真实观测**，
  不是脚本错误，但是否符合预期需要另行判断（本轮不下结论）。

## 5. 跨浏览器冒烟（`--require=webkit`）

```bash
cd web && env -u http_proxy -u https_proxy -u all_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY \
  node smoke_cross_browser.mjs --require=webkit --json=/tmp/lead-cross-browser.json
```

- 退出码 **2**（`--require` 指定的 webkit 不可用，符合脚本约定）。
- 实跑结果：`chromium: PASS 8/8`、`chromium-mobile: PASS 3/3`、
  **`firefox: PASS 8/8`**（本机确实装了 Firefox，不在“缺浏览器”之列）。
- `webkit: SKIP（启动失败）`。真实原因不是“没安装”，而是**宿主缺系统库**：

```
browserType.launch:
Host system is missing dependencies to run browsers.
Please install them with the following command:
    sudo npx playwright install-deps
Alternatively, use apt:
    sudo apt-get install libgtk-4-1 libgstreamer-plugins-bad1.0-0 libavif16
```

`ldd .../webkit-2359/minibrowser-gtk/bin/MiniBrowser` 复现出 7 个缺失库：
`libwebkitgtk-6.0.so.4`、`libgtk-4.so.1`、`libjavascriptcoregtk-6.0.so.1`、`libbacktrace.so.0`、
`libgstcodecparsers-1.0.so.0`、`libjxl.so.0.8`、`libavif.so.16`；`dpkg` 确认
`libgtk-4-1` / `libgstreamer-plugins-bad1.0-0` / `libavif16` 都**未安装**。
安装需要 `sudo apt`，按任务要求**不安装系统包**，因此记 SKIP→exit 2。
- 产物：`/tmp/lead-cross-browser.log`、`/tmp/lead-cross-browser.json`。

## 发现的问题（除注明“已修复”外，只报告）

1. **`scripts/io_fault_drill.py` 的 rlimit-fsize 模式无法启动服务端（脚本缺陷，P1，已修复）**
   - 现象：`--mode rlimit-fsize` 100% 在启动阶段失败（`PART_SIZE 与 MAX_PARTS 不匹配`），
     注入从未发生；该脚本的 `--mode auto` 若选到 rlimit-fsize 也会同样失败。
   - 根因：`io_fault_drill.py` 只设置 `PART_SIZE = 2 × RLIMIT_FSIZE`（`--limit-mib` 默认 2 MiB
     → 4 MiB，见 `scripts/io_fault_drill.py` 的 `launch_server`），
     但 `MAX_FILE_SIZE` 仍是默认 `1 TiB`、`MAX_PARTS` 仍是 `16384`；
     服务端 `src/common/config.cpp:392-396` 要求 `ceil(MAX_FILE_SIZE/PART_SIZE) ≤ MAX_PARTS`，
     即 `1 TiB / 4 MiB = 262144 > 16384` → 启动期直接拒绝。
   - 影响：这条“已有程序”此前**从未真正验证过写失败路径**；本次绕开后证明：注入、崩溃、
     重启、半提交与非假成功这 5 条断言本身是对的。
   - **已修复（2026-10-26，Lead）**：`launch_server` 同时设置
     `MAX_FILE_SIZE = max(PART_SIZE × 16, 64 MiB)`，并让演练的 urllib 请求用
     `ProxyHandler({})` 直连回环。修复后原命令 exit 0、9 项检查全过；不再需要手工传
     `MAX_FILE_SIZE`。

2. **所有 Python 演练默认走宿主 HTTP 代理（环境 + 脚本健壮性，P1）**
   - 现象：本机 `http_proxy=http://127.0.0.1:7897`、`no_proxy` 含 `127.*`，但 Python 的
     `urllib.request.proxy_bypass('127.0.0.1')` 返回 **False**（`no_proxy` 的 `127.*`
     不是 Python 支持的通配写法），于是所有回环 HTTP 请求都经代理转发。
   - 证据：把 `http_proxy` 指到一个死端口后，对 127.0.0.1 上已监听服务的请求会超时；
     io 演练在代理链路下看到 **502 Bad Gateway**，直连时同一场景是
     `Remote end closed connection without response`（服务端 SIGXFSZ 的正确语义）。
   - 影响：服务端崩溃/断连时客户端拿到代理的 502 而不是连接错误；延迟与失败率被放大
     （同一 perf 命令：代理下 c64 `failed=922 / p50 4753 ms`，直连 `failed=559 / p50 4672 ms`）；
     RTO 类计时也可能被代理跳数抬高（本次 failover 用了直连，RTO 0.81 s / 1.98 s）。
   - 建议（不在本任务范围）：演练脚本内部对回环端点显式禁用代理
     （`urllib.request.build_opener(ProxyHandler({}))` 或 `NO_PROXY=127.0.0.1,localhost`），
     并在文档里写明运行前应 `env -u http_proxy ...`。

3. **WebKit 在本机不可用（环境，非代码问题）**
   - 缺 `libgtk-4-1`、`libgstreamer-plugins-bad1.0-0`、`libavif16` 三个系统包（另有 7 个
     `ldd` 可见的缺失库），需 `sudo apt` 安装；按任务要求未安装。
   - 影响：只有 Firefox/Chromium 能做真实跨浏览器验证；WebKit 相关结论仍是空白。
   - 处置：`smoke_cross_browser.mjs --require=webkit` 以 **exit 2** 明确失败，没有伪装成通过。

4. **64 并发写路径出现大量 503（观测，P2，待判断）**
   - 直连下 c64：`service_unavailable` 409 次、`database_unavailable` 150 次，成功仅 13 次，
     ops/s 0.99（c1 是 2.56 ops/s）。本机是三节点回环集群、单一磁盘，未必代表部署形态；
     `perf_gate --record-only` 不设阈值，因此本轮只记录不断言。
   - 建议后续：用 `--gate` + 基线观察是否稳定复现；若稳定，需要确认这是刻意背压
     （503 排队/降载）还是写路径串行化过度。

## 未执行 / 跳过（明确记录）

| 项 | 原因 |
|----|------|
| `nightly_drills.py --only chaos` | 任务未要求；默认时长 1800 s，属最重的一档，本轮不跑 |
| `perf_gate.py --gate`（门禁比较） | 任务只要求 `--record-only` 生成基线；门禁需要“可信基线 + 对照轮次” |
| `perf_gate` 的 `http-concurrency` / `read-share` probe | 需要 `--endpoint` 或 Prometheus 指标对，本轮未提供，按脚本设计自动不参与 |
| `io_fault_drill.py --mode readonly-dir` | 任务只要求 rlimit-fsize；该模式在本次 `--self-check` 中显示可用，未实跑 |
| WebKit 真实跑 | 缺系统库且需 sudo 安装，按任务要求不安装 |
| `--dry-run` | 一次都没用；本文件所有结果均来自真实执行 |

## 复现清单（按顺序可直接粘贴）

```bash
cd /home/user/zerobot/daq/storage_platform
export LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib
export SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server
NOPROXY="env -u http_proxy -u https_proxy -u all_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY"

$NOPROXY python3 scripts/nightly_drills.py --only failover-rto --rto-rounds 1 --out /tmp/lead-failover.json
$NOPROXY python3 scripts/nightly_drills.py --only rotate-certs --out /tmp/lead-rotate.json
$NOPROXY python3 scripts/nightly_drills.py --only rebuild --out /tmp/lead-rebuild.json
$NOPROXY python3 scripts/io_fault_drill.py --mode rlimit-fsize --keep --out /tmp/lead-io-rlimit-clean.json
$NOPROXY python3 scripts/perf_gate.py --record-only --baseline /tmp/perf-baseline.json --duration 10 --concurrency 1,64 --report /tmp/lead-perf-report.json
(cd web && $NOPROXY node smoke_cross_browser.mjs --require=webkit --json=/tmp/lead-cross-browser.json)
```

产物与日志都在 `/tmp/lead-*.json`、`/tmp/lead-*.log`（本文件只新增说明，不改任何脚本）。

## 同日后续：非 CI 补强与真实输入验收

本节对应后续“除 CI 外完成、缺少环境自行安装”的授权，复用原有脚本。结果统一保存在
`/tmp/sp-nonci-20261026/`；三节点 Chaos、构建和三轮 c64 按序执行，重负载之间不重叠。
源录制、历史二进制、依赖包和节点目录都在仓库外，没有提交二进制或修改 workflow。

### 已取得的证据

- `nightly_drills.py --only chaos --chaos-duration 1800 --chaos-interval 30 --keep-work`：
  **exit 0，1807.676 秒，全部结构检查通过**。kill 32 次、pause 21 次；53 次写入均确认，
  最终在三节点逐个读回 159 次，SHA256 全部一致。三节点均 ready、最终 apply lag=0、
  apply halted=0，负载期间最大 apply lag=1，最长 not-ready 5.054 秒。
- 请求观测共 11,401 次，最大 2.004 秒，21 次超时；该口径含对被 kill/pause 节点的
  readiness/metrics 探测，不是业务写入超时率。最终 catch-up 重试为 0。三节点摘要
  `afade1394fadb399d962fa7deab8316357b10d68315b5728104dfa72165c07c7`
  仅代表这 53 个已确认 Blob 的验证序列，不代表全库状态一致或通用线性一致性。
- Chaos 摘要 `chaos-30m-summary.json`、明细 `chaos-30m.json`，原始秒级监测和三节点
  数据/日志位于 `/tmp/sp-chaos-n8_b554h/`。本次进程先于后补 checkpoint/二进制哈希
  字段启动；不追填无法还原的旧二进制哈希，也不声称这次已验证后来补的字段。
- 增加 WriteBudget 指标后重编 `storage-server/api-gateway-unit/engine-service-unit`
  成功；两项 CTest **2/2**，日志 `build.log`、`cpp-metrics-tests.log`。
- 脚本回归 `test_perf_gate.py/test_nightly_drills.py/test_upgrade_matrix.py` **87 passed**；
  `focused-tests.log`。3 秒 c1 冒烟成功 15 次、0 失败，4.73 ops/s；此短跑不是基线。

### 执行环境与来源边界

- Worker：`/home/user/opt/lerobot-venv/bin/python`，实际具备 LeRobot/HDF5/pandas，
  ffmpeg/ffprobe 已就绪；user+net namespace 沙箱自检成功。
- 真录制：`/home/user/data_acq/data/episode_386.hdf5`，150,135,646 B，478 帧、30 fps、
  `sim=False`。录制器的 `result=success` 不是独立任务真值；浏览器验收创建的事件和
  outcome 是测试输入，不用于宣称该录制任务实际成功。
- WebKit 系统依赖已用户态安装在 `/home/user/opt/sp-webkit-deps`，缓存浏览器
  GTK/WPE 的实际 `bin/MiniBrowser` 经 ldd 均无缺库。此前“无 sudo 就不能运行”的边界
  已解除；浏览器真正运行的结果另行记录，不能仅用 ldd 当成功证据。
- netem 在私有 user/mount/net namespace 中实测通过自检。先私有挂载 tmpfs 到 `/run`，
  再创建 `/run/netns`，避免写宿主运行目录；该自检不等于三种故障场景已经通过。
- 历史源码重建包：`/tmp/sp-releases-bundled/n-1.tar.gz`、`n-2.tar.gz`，解包目录
  `/tmp/sp-releases-unpacked`，每包含二进制、95 个依赖文件、SHA256、ldd 和 build-info。
  RPATH 将依赖固定到各自 `lib`，host glibc 2.39；GNU 13.3、RocksDB 8.9.1 static、
  gRPC 1.86.0-dev（core ABI 58）。
- 所用历史提交为 `c3a359fdaee64cf3ddd470e2c9f8460439345bb0`（cv5）和
  `48f66f3a643776dd45b1c293eafcdabe2dcdd62d`（cv4）。它们是 clean historical-source
  builds，**不是经过发布流水线认证的 N-1/N-2 发布物**；manifest 显式保留
  `published_release_evidence=false`，本机通过不能关闭正式发布物来源验收。

### 后续实跑结果

#### c64：三次独立 300 秒采样，拒绝接受基线

三次固定同一二进制 SHA256
`c09542b5b82b45c41783f689eebcffcfea05f0948e9aaa701d8c0a6d2f5f55fa`，
source diff SHA256
`6bf314bd19f8d83c9ce6b8cd3a3dd8ed3b44e81b9c9c0731c40dbeb3f34f68ff`，
独立创建三节点目录、清理所有代理变量，未与 Chaos/其他重测试并发。

| 运行 | 成功 | 失败 | 失败率 | ops/s | p50 ms | p99 ms | 最大 apply lag | term 增量 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2977 | 5585 | 65.2301% | 9.85 | 3978.17 | 5724.49 | 87 | 9 |
| 2 | 3127 | 6333 | 66.9450% | 10.35 | 3875.22 | 6621.91 | 78 | 20 |
| 3 | 3189 | 3880 | 54.8875% | 10.52 | 3988.86 | 5608.58 | 125 | 4 |

- 失败分别包含 database_unavailable 2614/1951/2232 次，service_unavailable
  2971/4378/1648 次；第二次另有 4 次 409 assembly_in_progress。所有失败均无
  Retry-After；service 原因是元数据尚未追上 Leader，DB 原因包含元数据/进度/完成
  未提交或多数派不足，不能作为合格容量背压豁免。
- telemetry 无采集异常，容量拒绝计数为零，实际 WriteBudget 有界；宿主 `/dev/sdd`
  三轮平均 IOPS 2776.50/2746.43/2798.47、加权 await 0.5122/0.5117/0.5142 ms。
  这是 `/proc/diskstats` 相邻快照计算的整设备指标，包含宿主其他 I/O。
- 原始响应码、body/detail、request_id、Retry-After、节点指标、磁盘快照与服务端
  日志均保留在各 `perf-c64-N-work/write-path.json` 引用的目录；归纳文件
  `perf-soak-analysis.json`。三个 candidate 均未标记 accepted。
- 用第三次结果对第一次未接受 candidate 做独立负向门禁，实际 **exit 1**，
  `perf-gate-rejection.json` 保留 acceptance、独立运行身份、硬失败和 lag 拒绝原因。
  该检查只证明拒绝生效，不证明有可用的性能基线。
- 采样后发现 `sp_db_unavailable_total` 漏计直接返回的 EngineResult 错误，已将
  DB/容量计量和失败日志统一到 Gateway respond 出口，异常不重复计数；三次原始
  采样不重写、不追填计数。修复后的二进制 hash 另存 `binary-final.sha256`。
  C++ 两项回归最终 **2/2 通过**，`cpp-counter-final.log`；此前测试辅助解析命中
  Prometheus HELP 行的问题修正后重新编译实跑。

#### WebKit 与真实转换

- `smoke_cross_browser.mjs --require=webkit` 实际 **exit 0，11.124 秒**；
  Chromium 8/8、mobile 3/3、Firefox 8/8、WebKit 8/8，无跳过、无 required 缺失。
  产物 `webkit.json`、`webkit.log`。
  此次命令显式设置 `LD_LIBRARY_PATH=/home/user/opt/sp-webkit-deps/usr/lib/x86_64-linux-gnu:/home/user/opt/sp-grpc/lib`；
  依赖装在用户目录，不宣称已通过 apt 改动宿主系统库。
- 快速 jsonl-compact 浏览器转换实际 **exit 0，7.448 秒**，20,000 行、
  2,833,348 B，真实 Worker queued/running/succeeded；`browser-jsonl.json`。
- 第一轮真实 Python QC **exit 0，65.524 秒**：真实 HDF5 转换及 QC Worker、
  下载的 index/episode/sampling SHA 与包版本来源校验通过，`qc-real.json`。
  输入 SHA256 `bbf432d6357063a7c30b8751c8d97bd1e0bb5c5ce698b5064f01e24b49f4b929`。
- 第一轮完整浏览器链路实际发现 Worker 未传 `manifest_digest`，QC index 的
  source 摘要为 null，服务器拒绝 QC 完成；`browser-real.json` 记录失败，不能算通过。
  已从固定输入版本注入真实来源包/版本/摘要并覆盖任务参数，保留服务器严格校验；
  新增伪造来源参数回归，并在 Python/浏览器验收中断言实际 Manifest 摘要。
  修复后整条实跑结果在下节记录，不能用此前 Python 成功替代新版校验。

#### 来源修复后的真实转换结果

- Python `test_qc_e2e.py` 使用同一真实输入重新运行，包含新增 Manifest 摘要断言，
  **exit 0，59.669 秒**；`qc-real-fixed.json`、`qc-real-fixed.log`、`qc-fixed-work/`。
- 浏览器完整链路 **exit 0，约 89 秒**，`browser-real-fixed.json`：真实 HDF5
  内转、浏览器 prepare、preview Worker READY、三路视频各 478 解码帧、640×480
  媒体加载、严格单调时间轴、真实拖拽标注保存、提交 QC、QC Worker 成功并在审核台
  读取同一轮产物。下载的 provenance/index/视频/逐 episode/sampling SHA 和实际来源
  Manifest 摘要均校验通过，诊断目录 `/tmp/sp-real-conversions-u6WZAj/` 保留截图、trace
  和 Worker/服务端日志。
- 本次机器决策 **REVIEW**（缺少 ontology 事件映射），这是审核链路读取到的真实
  结果；链路验收通过不等于原始数据质检 PASS。
- 脚本/Worker 六文件回归 **322 项、exit 0**，`regressions-fixed.log`；后续升级/网络
  两文件新增语义回归 **219 项、exit 0**，`upgrade-netem-regressions.log`。
- 最终六文件回归 **334 passed，0 failed / 0 skipped，35.677 秒**，
  `final-regressions.xml`、`final-regressions.log`；包含新增 cv4 重放、来源参数覆盖、
  netem TLS/鉴权/幂等键/代理/选举契约。语法与本轮范围的 whitespace 检查通过。

#### netem：三场景实际通过

在私有 user/mount/net namespace 实跑，无 sudo、无宿主接口修改：
`netem-complete.json`，**exit 0，32.745 秒**（脚本自身 31.144 秒）。

| 场景 | 结论 | 累计已确认对象 | 缺失副本数 RPO | 最慢写入/恢复 s |
|---|---|---:|---:|---:|
| delay | PASS | 4 | 0 | 0.411 |
| loss | PASS | 8 | 0 | 0.404 |
| partition | PASS | 10 | 0 | 16.181 |

分区到新 Leader 可观测为 5.009 秒，16.181 秒是选举完成后首个写入确认的耗时；
两段合计约 21.190 秒，不能把后半段单独当作从故障起算的完整恢复时间。所有已确认
对象在故障恢复后三节点逐字节读回，RPO 字段统计最终缺失的节点/对象对，不是新写入量。

既有脚本实际暴露并修复 RPC/HTTP TLS 缺配、非回环 metrics 缺独立鉴权、上传缺
Idempotency-Key、秒级指标刷新前未建立 Leader 观测屏障；保留此前失败报告，未当成
环境跳过。最终 RPC mTLS enforce、HTTPS 的 CA/IP SAN 核验均启用，指标使用单独随机
令牌，探测显式直连。分区后接受 node-2 或 node-3 的合法选举，不固定赢家，也不放宽
原有期限。最终网络契约回归 **53 项、exit 0**，`netem-final-regressions.log`。
JSON 记录 CA/节点证书指纹与验证方式；`netem-complete-work/` 保留日志、节点目录和
证书，令牌不写入结果。这仍是单机网络仿真，不等价真实跨宿主故障验收。

#### 最终统一构建的五组合升级矩阵

最终二进制 SHA256
`5b7d378e181d04a3d16a92f4d57327a6f7fd7dda5f436cf5f19b573cd4e3a737`，
五个组合均校验了该摘要，未将先前不同构建的结果混为一次验收。
`upgrade-final.json` / `upgrade-final-run.json`：**exit 1，4/5，349.600 秒**
（矩阵脚本自身统计 341.1 秒）；各组合原始 JSON、节点日志、快照和冷备在
`upgrade-final-work/`。

| 组合 | 最终状态 | 说明 |
|---|---|---|
| n-1-to-current | PASS | cv5 历史重建包真实三节点滚动、重启、冷备恢复 |
| n-2-to-current | PASS | cv4 通过 manifest 传参；支持在第一条不兼容 cv5 op 上明确 fail-stop |
| snapshot-format | PASS | format 3、健康状态、重启后对象三副本读回 |
| cv-watermark | FAIL | 水位达到 7 并持久化，但旧二进制的明确版本拒绝未获证 |
| cold-rollback | PASS | 冷备恢复旧版及备份时间点内/外对象校验 |

cv-watermark 的实际观测：新版三节点均为 7，重启持久化通过；随后停止三节点，将
旧版放回同一已应用数据目录，仅启动 node-1。进程仍存活，ready=503，原因为
“尚未选出 Leader”，无 apply_halted 指标或版本拒绝事件。**不能把无 quorum 当作
旧程序拒绝新版状态，也不能从本次观测推断它实际提供了可用服务。**原先含混的
“旧二进制仍可服务”断言已改成缺少明确拒绝证据，严格保留失败。

rolling drill 中“旧冷备落后副本追平新日志”已验证不兼容命令 fail-stop，但不能替代
“已经持久化高水位的原目录直接降级启动”检查。历史构建不会为迎合验收而修改；
正式发布包来源与此项降级拒绝仍未闭合。三个 c64 候选也因真实硬失败保持未接受状态。

#### 最终报告机制短跑与收尾

在五组合全部结束后，最终二进制再运行现有 nightly chaos 入口 15 秒、间隔 3 秒，
实际 **exit 0，17.077 秒**（脚本自身 15.9 秒），2 次 kill、2 次写入确认、三节点
读回 6 次；二进制摘要与上述最终构建一致，新增原子输出路径实际执行。
`chaos-final-short-summary.json` / `chaos-final-short.json`，节点现场
`/tmp/sp-chaos-u88s3id2/`。这次短跑验证后补报告机制，不替代前述 1800 秒实跑，
也不把前述旧运行追填成具有后来新增字段。

本轮进程已全部退出，节点/快照/冷备/日志保留；未提交、未 push、未修改 CI。
`evidence-index.json` 汇总关键产物 SHA256、最终结论和未闭合事项。最终状态是：
环境和非 CI 补强已落地并实跑；**正式发布物来源、持久化高水位后原目录降级拒绝、
无硬失败且经三次稳定采样接受的性能基线仍未完成验收**。

### 2026-10-26 后续闭合修复

继续执行用户授权的非 CI 修复，产物目录为
`/tmp/sp-nonci-20261026/closure`。CI 文件哈希逐次核对一致；未提交、未 push。

- 状态机施加从复制 ACK、发送者和 ticker 中隔离到单一、有界唤醒的 apply worker；
  RPC 返回仍以真实持久化和已应用边界为准，不关闭 fsync。
- ReadIndex 固定读取开始时已提交的边界，保留读取后 quorum/任期/领导代际检查；
  较新快照覆盖读取边界时允许通过，但未压缩日志缺口继续拒绝。
- 当前版本在 Raft 恢复前和恢复后核验持久化 command_version 水位；
  历史分支回移补丁另存 deploy/patches，不改写原历史发布来源。
- 第一轮全量 C++ 为 29/31，暴露异步 apply 的瞬时落盘失败被等待循环吞掉，
  涉及 admin_retention 和 annotation 两项。已补充失败索引发布/通知，单次 propose
  不再每 20ms 重新提交 apply 请求；等待真实重测，不能把旧结果写成通过。
- 90 秒调试采样抓到了 apply 发布等待 Raft 锁、持锁写者位于 RaftLog::append/fsync。
  gdb 暂停本身影响任期，因此 diag-c64.json 只作诊断，禁止纳入性能基线。
  新增独立追加入口排队，减少多个 fsync 写者连续抢占 Raft 锁；效果以无调试器的
  新采样为准，不以线程栈推测代替通过结果。
- 正式 N-1/N-2 发布物由用户放入 /home/user/zerobot/daq/test；目前目录为空，
  不向其写入本地重建包，也不冒充正式来源。最终矩阵仍需这些实际归档。

#### 大快照后的日志读放大与本轮复验

- 第一次 300 秒 c64（修正 JSON 导出前）有 739 次失败；改为锁外 MVCC JSON
  导出后的 300 秒仍有 496 次失败，成功 4480 次，term 1→2。失败集中在末尾，
  无 Retry-After，全部拒绝进入基线。后者原始记录保留于
  closure/pre-log-bounds-final-c64-1-work/write-path.json，节点现场
  /tmp/sp-bench-_fywxmdv，未改写为成功或背压豁免。
- 跟随者 RocksDB 在第四次快照附近 flush/compaction 后，大约 16 MiB 的 v2
  快照正文与小键位于同一个 SST 数据块。复用该现场启动时，线程栈实测在
  RaftNode::start → RaftLog::entryAtLocked(index=555) → RocksDB::Get →
  pread64 反复查询已经压缩的历史索引；三节点 40 秒内均未就绪。诊断栈保存于
  closure/repro-existing-2-work/startup-stack.txt，此类含 gdb 的运行不用于性能验收。
- 修复：打开库时从真实日志重建末索引缓存；追加、截断、v2/v3 快照的 sync 批次
  成功后才更新缓存；已压缩和超过已持久化末条的点读直接返回空。成员配置启动
  扫描从未压缩边界起步。没有改变快照格式、旧库布局、WAL 或 fsync 语义。
- 增加 testRaftLogBoundsAfterLargeSnapshot，覆盖大正文、保留后缀、冲突替换、
  截断、重开、只读打开及已知空区零数据库点读。复用原现场短跑与独立正式采样
  的最终结果在后续补录，当前不以修复代码替代验证。
- AppendEntries 失败新增有界标签的 gRPC 状态指标和结构化事件；现有压测脚本
  保留节点标准错误，避免运行库的连接诊断被丢弃。

#### SST 分块与 apply 发布饥饿的后续定位

- 大 v2 正文入 SST 前主动结束未满的小块，避免小日志与 16 MiB 正文共块。
  仍使用标准 RocksDB SST，不改变日志键值、快照格式或 sync 语义。
  真实 Flush 回归测得尾日志读取 block_read_bytes=140 cache_hits=0；
  回归同时要求读取/缓存统计生效，不能因 PerfContext 关闭而假通过。
- 此修复后新建空集群仍出现 apply 超时：原现场
  /tmp/sp-bench-cqncwn4m 的 index 225/226 已提交、last_applied=224，
  约 1 秒等待后返回 database_unavailable。该轮未接受为基线，保留在
  closure/rejected-before-apply-publication/。
- closure/gdb-fresh-2/node-1.stderr 首次超时断点抓到 apply worker 位于
  applyCommitted 的发布边界取锁处，状态机与 lastApplied 落盘已经完成。
  调试器暂停造成的后续选举、连锁超时仅作诊断，绝不混入正式采样。
- 新增待发布标记：追加入口保持串行，在已落盘结果待发布时先让出 Raft 锁，
  防止后续 fsync 写者连续抢占；保留原超时和耐久性判据。增加确定性回归，
  验证发布窗口内后续写不会先推进提交边界，释放后两条命令按序取得真实结果。
  apply_publish 单独记录锁等待；超时日志增加实际落盘完成索引。
- 修复压测 Ctrl-C 清理：先停止并 join 写线程，再关闭响应证据文件；
  新增既有 pytest 中的中断回归，避免次生的 closed-file 异常覆盖原始失败。
  本小节记录修复与诊断；最终无调试器采样及全套复验结果另行补录。

- 只增加发布优先级的 90 秒短跑仍为 1321 成功、30 失败（28 个
  database_unavailable、2 个未获资格的 service_unavailable），拒收。
  将逐条全局广播合并到 apply 批次末尾后，下一次短跑为 1405 成功、3 失败；
  该次没有 apply 超时，但三个请求在复制提交阶段超时，仍拒收。两轮分别保留于
  closure/rejected-priority-only/ 和 closure/rejected-batch-wake-only/。
- 复制组装持 Raft 锁、入队在锁外，存在较旧派发迟到覆盖更新参数的窗口。
  每 peer 保存最大已入队序号，即使新作业已出队也拒绝更旧/重复序号。
  RPC 瞬时失败后由发送者重新组装当前参数投递，不依赖另一个业务请求或 ticker；
  继续使用原 20ms 派发节流、100ms RPC 和 300ms 提交期限，未延长超时。
  既有 Raft 单测增加乱序入队和无 ticker 帮助的瞬时失败恢复回归。

- 上述版本三次独立 300 秒 c64 分别为 4488/4595/4380 成功、零失败，
  无任期变化；独立第四次门禁仍出现 4 个 database_unavailable（3560 成功），
  并因 p50 退化而拒收。三次候选和失败门禁完整保留于
  closure/rejected-before-dispatch-order/，不能将前三次通过作为全部闭合。
  三次提交超时集中于 index 688–690，日志等待约 665–681ms，任期保持 1；
  同期有追加锁持有 100–250ms、等待 250–500ms，而复制 RPC 均在原截止内。
- 追加入口原先在本条锁外派发前就放行下一次追加，持续 fsync 写者能抢先占锁
  拖延尚未派发的多数派确认。串行范围延伸到复制入队完成后，不等待网络或施加；
  新增确定性阻塞派发窗口回归，确认本条未派发时后续写不能先落盘/提交。
  本次修复仍需重新进行同一二进制的三次采样、独立门禁与全部最终复验。

- 派发顺序修复后，三次 300 秒 c64 为 4775/4788/4864 成功、零失败；
  独立门禁后段仍有 5 个 database_unavailable（4500 成功），未放宽失败门槛。
  全部保留于 closure/rejected-before-snapshot-range/。超时与第三次快照发布重合，
  index 30367/30369/30370 未及时提交；snapshot 持锁段实测约 300.972ms，
  已超过原 300ms 提交窗口，任期没有变化。
- 新增真实 SST 回归先在原实现失败：压缩一万条日志触发约 5.4MB 块读取和
  非零 iterator 字节。将 v2/v3 快照压缩改为同一原子批次的标准范围墓碑，
  不改变正文格式、键布局、同步写入或冲突后缀裁决；增加 prepare/write 分阶段指标。
  新旧测试结果分别保存为 ctest-snapshot-scan-red.log 与 ctest-snapshot-range.log；
  最终无调试器长跑与整套复验仍按后续真实结果收口。

#### 范围删除修复后的性能验收

本轮三个独立 300 秒 c64 采样及第四次独立 300 秒门禁均通过。二进制 SHA256：
eb6582e332a0716139f7b4b45e0a8bca3bb3cc1cf5ccf8da7f279d8d0d581c98

| 运行 | 成功 | 失败 | ops/s | p50 ms | p99 ms | lag max | term 增量 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 5413 | 0 | 17.90 | 3514.04 | 4818.00 | 22 | 0 |
| 2 | 5517 | 0 | 18.27 | 3443.27 | 4634.93 | 19 | 0 |
| 3 | 5503 | 0 | 18.20 | 3422.72 | 5066.85 | 22 | 0 |
| gate | 5392 | 0 | 17.81 | 3562.32 | 4647.95 | 18 | 0 |

前三次独立 run_id/digest 及稳定性审查记录保存在 closure/perf-c64-accepted.json；
采用第二次未改写测量作为基线，第四次重新执行门禁，未用同一次结果自生成、自验证。
失败率与硬失败率均为零，telemetry 完整；保留原 25% 时延/吞吐比较阈值，
未放宽超时、关闭 fsync、降低并发或豁免 database_unavailable。
本小节只确认性能验收；原失败成熟数据、全量回归、真实转换、netem、Chaos 与
历史回移矩阵的最终结果仍须在后续分别确认。

#### 最终原生与脚本回归

同一性能验收二进制复用原失败的成熟数据现场，100 秒 c64 为 1270 成功、零失败，
term 3→3，telemetry 完整；随后全量构建通过、CTest 31/31 通过（212.15 秒）。
此前失败的 admin_retention 与 annotation 均在全套中通过。

六文件 Python/Worker 初次出现一项失败：编排器保留了继承的 SP_TEST_SERVER_BIN，
没有始终传播已解析验证的路径。修复为解析结果显式覆盖子进程环境，并在原测试中
分别覆盖无继承变量、继承不同路径两种情况。失败日志/XML 留在
closure/rejected-python-inherited-env/。重测 336 项通过，failures/errors/skipped 均为 0；
定向 nightly 编排测试另有 23 项通过。此修复不改变服务端二进制，已通过的性能、
成熟数据与原生测试保留原 SHA256 证据，后续实跑继续验证修复后的编排器。

跨浏览器最终重测全部实跑：Chromium 8/8、移动触摸 3/3、Firefox 8/8、WebKit 8/8；
无 skipped 或 required_missing。真实 QC/浏览器完整链路和恢复/Chaos 的结果仍在后续补录。

#### 最终真实转换与网络故障验证

同一服务端二进制下，真实 HDF5 的 Python QC E2E 为 1 passed、零 skip；
输入 episode_386.hdf5 为 150135646 字节，SHA256 为
bbf432d6357063a7c30b8751c8d97bd1e0bb5c5ce698b5064f01e24b49f4b929。
浏览器完整链路 12 阶段全部通过（约 76.7 秒）：上传、真实转换 Worker、
LeRobot 派生包、preview Worker、READY、浏览器创建标注、真实 QC Worker、审核台读取。
下载并校验 previews/index.json、三路 MP4、qc/index.json、逐 episode 和采样报告的
Blob SHA256 与来源版本；三路真实解码均为 478 帧，640×480、15.933333 秒，
浏览器媒体 readyState=4，时间轴单调性检查通过。QC 对已保存标注版本 2 执行，
source package/version 与该版本一致。实际质量结论为 REVIEW，不能写成数据质量 PASS。
产物分别为 closure/qc-real-final.{json,xml}、closure/browser-real-final.json，
真实 Worker、服务端日志及下载产物保留于报告所列 work_dir。

netem 在独立 user/mount/network namespace 内实际执行，三个场景全部通过：

| 场景 | 已确认对象 | RPO | 选举 RTO s | 写入恢复/最慢写入 s |
| --- | ---: | ---: | ---: | ---: |
| delay（100ms） | 4 | 0 | 不涉及 | 0.410 |
| loss | 8 | 0 | 不涉及 | 0.709 |
| partition | 10 | 0 | 5.009 | 16.257 |

该结果仅代表三节点同机网络命名空间仿真，不代表真实跨机验收。
产物 closure/netem-final.json 和 closure/netem-final-work 保留实际 tc/ip 命令、
节点日志、数据和逐项判定；缺权限/工具的早期失败没有改为 skip。

#### 最终恢复与 IO 故障验证

同一二进制下现有 nightly 入口依次运行 failover-rto、rotate-certs、rebuild，
三步全部通过，总计 113.43 秒。故障转移一轮：kill node-1，node-2 接任，
选举恢复 0.701 秒、写入恢复 0.974 秒，已确认对象完整。
证书轮换 14 阶段、15 对象、每阶段三副本检查通过，旧 CA 拒绝检查生效；
snapshot、log-only、rebootstrap 三种空目录重建场景均通过。
汇总为 closure/recovery-drills-final.json，逐步 JSON、日志和数据位于同名 -work 目录。

rlimit-fsize 最终实跑 9 项检查全部通过：实际 SIGXFSZ（-25）、无假成功、
无半提交可读对象（404）、残缺 complete 拒绝（409）、去掉注入后上传读回
262144 字节成功。实际总耗时 12.762 秒，产物 closure/io-fault-final.json，
保留 closure/io-fault-final-work；未使用 dry-run 或环境跳过。
以上仍是本机真实进程演练，不扩展为跨机或生产验收。

#### 同一验收二进制的最终 30 分钟 Chaos

经现有 nightly 入口独占串行执行 1800 秒 kill/pause，最终脚本总耗时 1807.401 秒，
nightly 与原始结果均通过。故障 53 次：kill 32 次、pause 21 次；
写入尝试/确认 53/53，最终三节点逐个验证 159 次，全部 SHA256 一致，
最终追平读重试 0 次。三节点均 ready、apply lag=0、apply halted=0，
各验证 53 对象，摘要同为
a0e3ff871c6ee9154d76253cc99504a26cc2bab6d2038acfbad757bb55234a27。

每节点 1736 个监控周期；全程 apply halted 峰值 0、apply lag 峰值 1，
最长连续 not ready 5.059 秒，没有触发既有 60 秒上限。
统一请求计时记录 11413 次、最大 2.003639 秒、21 次超时、242 次异常；
该口径包含故障中的 ready/metrics 探测和启动检查，不能作为业务失败率。
主流程写入、故障期间幸存节点读取和最终摘要检查均成功，保留全部探测记录供复核。

汇总 closure/chaos-30m-final-summary.json，原始结果
closure/chaos-30m-final-work/chaos.json；实际节点数据、服务端日志、monitor.jsonl、
各节点 metrics-final.prom 完整保留在 /tmp/sp-chaos-zngy7mmu。
本次 SHA256 与本节性能基线完全一致；没有在性能采样或 Chaos 期间并行编译或重测试。

#### 启动水位保护回移的最终运行验收

两个历史源码补丁分别完成应用、构建、独立依赖打包、RPATH 与无 LD_LIBRARY_PATH
的 ldd 检查；每包保留 build-info.json、SHA256SUMS、原始 commit、补丁摘要、
父二进制摘要、编译器/glibc/RocksDB/gRPC 版本。新包位于 /tmp/sp-release-backports，
原包 /tmp/sp-releases-unpacked 未覆盖；所有新包明确标记
source_kind=historical-source-backport-build、published_release_evidence=false。

| 组合 | 结果 | 秒 | 实际检查 |
| --- | --- | ---: | --- |
| n-1-to-current | 通过 | 140.115 | 82 个确认对象、每对象三物理副本、混合版本与激活前回滚 |
| n-2-to-current | 通过 | 106.155 | 86 个确认对象、每对象三物理副本、混合版本与激活前回滚 |
| snapshot-format | 通过 | 14.227 | 三节点旧快照、format 3、重启读回、12 对象各三副本 |
| cv-watermark（N-1） | 通过 | 31.418 | 水位持久化至 7，旧包在 startup 拒绝且未 ready |
| cold-rollback | 通过 | 11.008 | 整集群冷备恢复，备份后对象不出现，各三副本验证 |

五组合总耗时 303.226 秒，failed/timeout/blocked/planned 均为 0。
额外 N-2 水位实跑 32.298 秒，六项校验全通过：旧 cv4 包在水位 7 时启动失败，
日志为 engine.command_version_rejected、phase=startup；4 对象各三副本完整。
产物 closure/upgrade-backport-final.json、closure/upgrade-backport-n2-cv.json、
closure/upgrade-backport-n2-cv-checks.json，全部现场保留。

这仅闭合回移补丁与本地重建包的功能验证，不表示原始正式发布包已经获得补丁，
也不闭合其来源或兼容性验收。正式目录仍待用户提供既有发布物后按原入口执行；
不得以本次 5/5 替换 closure/upgrade-published-final.json 的 blocked 结果。

#### 最终一致性复核

四次性能原始结果的 run_id 各不相同、服务端 SHA256 完全一致；独立重算浏览器
8 个下载产物的 SHA256 全部匹配。原始本地历史包与回移包共四包的 SHA256SUMS
和去除 LD_LIBRARY_PATH 后的 ldd 均通过，原包摘要未变化。
最终无遗留测试 storage-server、Worker 或浏览器进程，git diff --check 通过。
两份 CI/workflow 文件相对本轮起点 SHA256 均不变；未执行提交或 push。
复核产物为 closure/artifact-integrity-final.json、closure/final-audit.json。
最终正式发布物目录仍为空，索引只将其保留为唯一外部输入阻塞，不把总体标绿。


### 2026-10-27 分片 GC 竞态修复与新候选复验（进行中）

本节更新此前“只剩正式发布物”的结论：后续 c64 仍失败，且发现新的上传分片 GC
窗口，不能用较早候选的绿测或 900 秒结果代表当前二进制。最新修复前 300 秒 c64
为 1156 成功、753 失败、任期增加 25，原门禁违反 17 项；报告为
`/tmp/sp-recovery-20261027/clock-c64-report.json`，未改接受基线或阈值。

确定性红测在 `put_chunk` 成功和独立 `put_upload_part` 之间运行真实 GC：
208 项检查中 3 项失败，块被回收、完成装配失败、完整读回失败；日志为
`/tmp/sp-recovery-20261027/part-gc-before-test.log`。
修复采用独立 `put_upload_part_v2`（cv=8），块记录、会话进度及引用索引同批落盘；
保留旧 op 的历史重放语义，不靠延长 GC 宽限或放宽性能门禁规避问题。
全部 voter/learner 支持 cv=8 前拒绝新增分片，升级脚本显式记录暂停上传期间的读取
与准入拒绝，不将拒绝写成已确认写入。权限信封不能将 cv=8 降回 cv=7。

定向装配/分片回归 235 项、版本门控回归 167 项均为零失败；覆盖真实 GC、批次
落盘失败、重放幂等、内容冲突、终态/到期拒绝、数据库重开与旧成员门控。
现有升级脚本回归重测 219 项全部通过、零 skip；四项旧 CLI 默认版本断言已更新为 8，
首次失败与修正后的日志/XML 均保留。服务端候选 SHA256 为
`4f4aaccf1068950842034dd88966491719d6cec7f988e4acf93eca0674e4bda9`。
该候选的全量原生、后端、真实录制转换、浏览器、历史源码重建包与性能验证仍在后续执行；
不得提前标记全绿。正式发布目录 `/home/user/zerobot/daq/test` 当前仍为空。
CI 不在本轮范围，未提交或 push。
