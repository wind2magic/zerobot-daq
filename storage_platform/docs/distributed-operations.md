# 分布式后端部署与运维

> **口径修订（2026-10-15，2026-10-16 补充）**：现行说明按当前离线管理队列、在线管理 API 与 v2/v3 快照实现统一；历史记录保留原背景。原先作为"已知问题"保留的两处现已落地：投票成员永久缺席阻塞队列的提交侧门控缺陷已修复（合并 `4589611`，见 §2.1 与批次四 §10 注记），空目录重建节点流程已演练（`5f4aae7`）。本次修订只改文档，未随本轮重新运行测试；所引测试结论来自各实施分支及其后的独立验证。

存储后端为分布式引擎：单地域三节点，Raft 元数据状态机 +
RocksDB + 固定 Placement Group 三副本 ChunkStore + 节点间 gRPC。设计与状态模型见
[store-architecture.md](store-architecture.md)、[store-design.md](store-design.md)。

元数据在 Raft 日志驱动下写入各节点本地 RocksDB，块数据落在各节点 `STORAGE_ROOT`
的 ChunkStore；不使用外部数据库。

用 `sp admin` 处理在线管理，用 `sp offline` 处理首次引导、冷备份、恢复与本机诊断。用法见 [平台 CLI 手册](cli.md)。

> **实现范围提示**：已有 Raft 成员变更、停机备份/恢复 CLI 和手动 Placement 迁移。
> 节点重建、证书轮换及特定原型 cv=5 → cv=7 滚动升级已有本机演练；跨机、稳定版兼容与目标规模容量验收仍未完成（备份流程：
> [backup-restore-procedure.md](backup-restore-procedure.md)），见 §8 与文末“节点替换、证书轮换与滚动升级（现状与缺口）”；缺口全集见
> store-design §11。

## 1. 单节点起步

最小可用配置（单节点自身即为多数派）：

```bash
export STORAGE_ROOT=/var/lib/storage-platform
export NODE_ID=node-1
export CLUSTER_NODES=node-1
export LISTEN_ADDRESS=0.0.0.0
export PORT=8080
export TLS_CERT=/etc/sp/tls/server.crt      # 非回环监听必须配置
export TLS_KEY=/etc/sp/tls/server.key

# 引导项目与令牌：在约定节点停机入队一次，启动后经 Raft 应用。
./build/storage-server bootstrap-project demo
# 输出 project_id: <32hex>
./build/storage-server bootstrap-token <project_id> --write
# 输出 token: <64hex>
```

**引导前置条件**

- **以服务账号执行**（如 systemd 单元里的 `sp-storage`，例：`sudo -u sp-storage env
  STORAGE_ROOT=/var/lib/storage-platform ./storage-server bootstrap-project demo`）。若以 root
  执行，离线命令创建的 Raft 库、元数据或审计文件可能属主为 root，服务随后可能无法打开。
  误用后应停机核查实际受影响文件的属主，再恢复为服务账号，不能只检查 `meta/`。
- **需要的环境变量只有 `STORAGE_ROOT`**：`bootstrap-*` 在解析运行配置之前处理，不读取
  `NODE_ID`、`CLUSTER_NODES`、TLS 等变量；缺少 `STORAGE_ROOT` 直接退出（码 2）。`sp_admin` 的
  默认值为 `--storage-root` > `STORAGE_ROOT` > `/var/lib/storage-platform`，并用
  `SP_SERVER_BIN`/`--server-bin` 定位二进制。
- **服务必须已停止**：服务运行期间持有 RocksDB 的 LOCK，引导会因“RocksDB 打开失败”被拒绝。
- **重复执行同一命令的行为**（`src/engine/bootstrap.cpp`）：

  | 命令 | 重复执行 |
  |---|---|
  | `bootstrap-project <name> --id <32hex>` | 每次执行生成独立管理操作，业务冲突由 apply 判定；不带 `--id` 每次生成新的项目 ID |
  | `bootstrap-token <project_id> [--write] [--token-stdin]` | 不提供明文时每次生成新令牌；同摘要重签须按签发时间、撤销水位及 apply 规则核验，不承诺恢复已撤销令牌 |
  | `bootstrap-user <name> ...` | 用户名唯一性在 apply 时判定；入队成功不保证创建成功，重复执行不作为幂等重试手段 |
  | `bootstrap-grant-project` | 独立入队，依赖项目和用户先成功应用；结果按实际授权查询核验 |

- **依赖与部分失败**：用户创建及其项目授权分别入队，不承诺整个 CLI 调用原子成功。
  项目创建可先于用户/授权在同一节点排队；前置业务操作失败后须分别核验后续结果，勿盲目重跑。
- **日常管理**：已有在线[管理 API](api.md#管理接口)，使用有效管理员会话；离线命令用于初始化或应急。

`python -m sp_admin` 是离线管理命令的封装（`project`/`token`/`user`/`feature`/`queue`/
`gc`/`cluster`/`placement`/`repair` 九组，另有 `backup`/`restore`/`export-training` 三个顶层命令；
旧后端迁移仍不提供 CLI）。入队与停机只读命令同样要求服务处于停止状态；引擎巡检、回收与快照由服务端
维护循环自动执行。`sp_admin` 不是在线 HTTP 管理客户端；其 `token issue` 由引擎随机生成令牌。
需要显式令牌时使用原生子命令（§2.1），经 `SP_BOOTSTRAP_TOKEN` 环境变量或
`--token-stdin` 从 stdin 传入。**改状态命令不再直写本地状态机**：`bootstrap-*`
把一条离线管理命令写入本节点队列 `admin_queue/<seq>`（与 Raft 日志同库、独立键空间、不进
快照），节点启动后由消费器按序经 Raft 提交，随复制到全集群；因此有快照也能生效，且多节点
只需在约定节点（node-1）入队一次。离线队列与**在线** `/v1/admin/*`（有效管理员会话在线
调用，见 [api.md](api.md) 管理接口一节）是两条独立路径，不要混用或互相替代。

随后启动服务；`/health/ready` 还受管理队列等就绪条件约束，不能仅以选出 Leader 判断就绪。
命令退出成功仅表示本地入队成功；队列排空或就绪恢复不证明每项业务操作成功，须查询实际业务状态。

## 1.1 创建账号（用户名密码登录）

Web UI、SDK、Worker 使用**账号会话**认证
（见 [ui-username-password-auth-design.md](ui-username-password-auth-design.md)）。
首个管理员账号只能在服务停止时经引导子命令创建（避免默认口令与服务运行期竞态，
设计文档 §7）。密码经 **stdin** 传入，不出现在命令行与进程列表：

```bash
# 项目创建须先成功应用或先于授权入队；口令来自受保护环境变量。
printf '%s\n' "$SP_ADMIN_PASSWORD" | ./build/storage-server bootstrap-user alice \
    --project <project_id> --write --display-name Alice --admin
# 输出 user_id: <32hex>

# 追加项目授权（同一 --write 语义）：
./build/storage-server bootstrap-grant-project <user_id> <project_id> --write
```

三节点集群只在约定节点停机入队一次，不逐节点创建账号。密码哈希在入口生成后随命令经 Raft
复制，各节点应用同一记录；密码明文不写入命令。首次管理员使用原生命令 `--admin`，
不假定 `sp_admin user create` 已提供该参数。

**账号停用与会话撤销**（`python3 -m sp_admin user ...`，同样是离线命令，须停机）：

```bash
python3 -m sp_admin user disable --username alice          # 禁用并撤销其全部会话
python3 -m sp_admin user revoke-sessions --username alice  # 只撤销会话（浏览器/程序）
python3 -m sp_admin user list                              # 查看 user_id / 用户名 / 状态
python3 -m sp_admin user revoke-project --username alice --project <project_id>
```

上述改状态命令在约定节点入队，启动后经 Raft 生效；`user list` 是读取本节点已应用状态的
离线查询，不能查看排队结果。日常禁用与撤销会话优先使用在线管理 API，不要求逐节点停机修改。

Worker 的密码文件（`SP_PASSWORD_FILE`）权限必须是 `0600`（属主为运行用户）：Worker 启动时
检查，权限位含组/其他（`mode & 0o077`）即拒绝启动。

账号创建后，客户端用法：

- Web UI：直接打开登录页，输入用户名与密码。
- SDK/脚本：先 `login` 再 `select_project`（程序会话）。
- Worker：`SP_USERNAME` + `SP_PASSWORD_FILE`（0600）+ `SP_PROJECT_ID`。

旧项目 Token 在切换窗口内以 `AUTH_LEGACY_TOKEN_MODE=shadow` 继续可用（附
`Deprecation`/`Sunset`）；全部客户端升级后改为 `reject`（默认值），旧 Token
一律 401 `legacy_token_disabled`。

### 上传原子提交升级边界（cv=8）

新增分片使用 `put_upload_part_v2`；首次激活要求全部 voter/learner 明确支持 cv=8，
旧成员或未知能力会导致新节点返回 503 `cluster_version_too_old`。升级前暂停新增上传，
逐节点升级并核对 Membership 能力；全部成员具备能力后再恢复上传。
已应用 cv=8 的持久化水位是后续激活证明：换主或分区时，暂时无法查询能力的成员不再
阻断多数派上传；本节点或明确上报低于 8 的成员仍被拒绝。成员准入继续要求目标集合
全部成员明确支持已应用水位，不允许把未知/旧节点加入激活后的集群。
此规则只适用于 cv=8 原子分片，不放宽 cv=5/6/7 门控，也不回退双提交。
首次激活仍与成员变更互斥到日志应用完成；已激活后的普通原子分片不在全局拓扑
控制锁内等待复制/落盘，避免把并发上传串行化。其它协议操作保持原有排他规则。
已经应用 cv=8 后，旧二进制不可直接回退；必须按既有整集群冷备恢复流程处理。
本地回归、源码重建历史包和正式发布物兼容验收分别记录，不互相替代。

## 2. 三节点集群

拓扑为单地域三节点，每 PG 固定 3 个完整副本，写确认需至少 2 个副本持久化。
每个节点需要：一个 HTTP 端口（客户端接入）与一个节点 RPC 端口（节点间复制/Raft）。

> **必须配置节点证书**：只要 `NODE_RPC_ADDRESS` 不是回环地址（白名单仅 `127.0.0.1`、`::1`、
> `localhost`），就必须同时配置 `NODE_CERT`、`NODE_KEY` 与 `CLUSTER_CA_CERT`，否则服务**拒绝
> 启动**（`非回环 NODE_RPC_ADDRESS 必须配置 NODE_CERT/NODE_KEY 与 CLUSTER_CA_CERT`）。
> 只配 `CLUSTER_CA_CERT` 而不配 `NODE_CERT` **不会**启用 TLS。下面的示例已包含证书变量。

```bash
export STORAGE_ROOT=/var/lib/storage-platform
export CLUSTER_ID=prod-cluster
export NODE_ID=node-2                       # 每台不同
export CLUSTER_NODES=node-1,node-2,node-3
export CLUSTER_NODE_ENDPOINTS=node-1=10.0.0.11:9090,node-2=10.0.0.12:9090,node-3=10.0.0.13:9090
export NODE_RPC_ADDRESS=0.0.0.0             # 非回环：下面三项证书变量必填
export NODE_RPC_PORT=9090
export CLUSTER_CA_CERT=/etc/sp/cluster/ca.crt
export NODE_CERT=/etc/sp/cluster/node-2.crt  # 每台不同
export NODE_KEY=/etc/sp/cluster/node-2.key   # 每台不同
export LISTEN_ADDRESS=0.0.0.0
export PORT=8080
export TLS_CERT=/etc/sp/tls/server.crt       # 非回环 HTTP 监听必须配置
export TLS_KEY=/etc/sp/tls/server.key
```

配置校验（启动即失败，不静默降级）：`NODE_ID` 必须在 `CLUSTER_NODES` 内；每个节点
（除自身）都必须有 `CLUSTER_NODE_ENDPOINTS` 端点；`NODE_CERT`/`NODE_KEY` 必须成对，
且配了节点证书就必须提供 `CLUSTER_CA_CERT`；非回环 `NODE_RPC_ADDRESS` 必须配置节点证书。

### 2.1 引导一致性（重要）

**当前实现**：在约定节点（默认 node-1）停止服务，以服务账号执行改状态的 `bootstrap-*`，
将命令写入本地 `admin_queue/<seq>`。只在该节点入队一次，不要求其他节点重复执行。
启动后队列按序通过 Raft 应用；业务记录随日志和快照复制，队列本身不进入复制快照。
引导前提、重复执行及部分失败语义见 §1。

```bash
# 仅在 node-1 停机时执行。SP_BOOTSTRAP_TOKEN 已经由受保护通道注入。
./build/storage-server bootstrap-project demo --id <project_id>
./build/storage-server bootstrap-token <project_id> --write --token-stdin <<< "$SP_BOOTSTRAP_TOKEN"
```

令牌使用环境变量或 stdin；兼容保留的 `--token <token>` 不用于运维示例，也不将明文写入日志。
启动后通过现有[管理 API](api.md#管理接口)核验实际项目、用户及授权等状态。
以下只读离线命令须在节点停机时读取该节点**已应用**状态，不能在启动前用它们确认待办已生效：

```bash
./build/storage-server bootstrap-list-projects             # <project_id> <name>
./build/storage-server bootstrap-list-tokens <project_id>  # <令牌摘要> <write|read> <active|revoked>
./build/storage-server bootstrap-list-users                # <user_id> <username> <active|disabled>
```

（`python3 -m sp_admin project list` / `token list --project <id>` / `user list` 是等价封装。）
不能把本地退出码、队列为空或 `/health/ready` 返回 200 当成逐项业务成功的证明。
当前消费器对未提交/版本门控失败保留重试，对确定性业务失败也会消费队列项；没有可承诺的
逐项队列结果查询 CLI，须核验实际业务状态，应用层审计与去重记录不等于已有公开查询工具。

**已关闭（2026-10-15）**：投票成员永久不可达且不上报命令版本时，提交侧门控曾持续阻断离线
引导队列、使就绪无法恢复。门控已改为**投票成员多数派**判定：判定集合为投票成员，需 N/2+1 票，
已上报且 ≥ 命令 cv 计 1 票、**未上报计 0 票**；cv ≤ 1 的基线命令短路放行（避免新 Leader 上任、
peer 版本表未收敛的窗口误挡普通业务写入），apply 侧 fail-stop 未改。回归
`testCommitGateQuorumAllowsWithAbsentVoter`、`testCommitGateQuorumBaselineAndMajority`；端到端
`cluster_tls_negative_smoke.py` 的首个断言即"永久缺席投票成员不阻塞引导"，由必然失败转为
**ALL PASS**，`cluster_smoke.py` 与 `cluster_tls_smoke.py` 仍 ALL PASS。合并 `4589611`，
裁决与证据见批次 4 整改记录 §10 注记。
仍未交付的队列能力（逐项结果查询、失败确认 `ack-admin-queue-failure`）见该记录 §10.2，
不得当作当前实现。

### 2.2 双向 TLS（节点间）

节点证书由集群 CA 签发；服务端要求并校验对端客户端证书
（`GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY`）：

```bash
export CLUSTER_CA_CERT=/etc/sp/cluster/ca.crt
export NODE_CERT=/etc/sp/cluster/node-2.crt
export NODE_KEY=/etc/sp/cluster/node-2.key
```

**已实现：对端证书身份与请求头 `node_id` 绑定**（默认强制）。服务端除校验证书链
（须由 `CLUSTER_CA_CERT` 签发）、`cluster_id` 与 `node_id ∈ CLUSTER_NODES` 之外，还要求
对端证书的 **SAN 或 CN 至少有一个等于请求头里的 `node_id`**；不匹配即 `PERMISSION_DENIED`。
因此每个节点的证书必须把节点 ID 写进 SAN（例如 `subjectAltName=DNS:node-2`，或同值 CN），
签发脚本/证书模板要按这个约束生成。请求体里的 `candidate_id`/`leader_id` 与请求头
`node_id` 的一致性**始终强制**。

**滚动升级的过渡开关**：存量集群的证书若没有把节点 ID 写进 SAN/CN，升级后会被上述绑定
拒绝（全集群节点间 RPC 失败、选不出 Leader）。此时可在**所有节点**显式设置
`SP_RPC_CERT_IDENTITY_MODE=warn`：仅对"非回环自动强制"降级为告警放行（日志
`engine.node_rpc_cert_identity_weak`），完成证书轮换后改回 `enforce`（默认）。该开关**不会**
放宽回环明文例外之外的其它校验，也不会覆盖显式 `SP_RPC_REQUIRE_CERT_IDENTITY=1`；
非法值按 `enforce` 处理并告警。**warn 只是过渡期选项，不得作为长期配置**——它允许持同一 CA
证书的节点互相冒充 `node_id`。

请把集群 CA 只用于签发本集群节点证书，并妥善保管私钥。

**未配置节点证书时：非回环 `NODE_RPC_ADDRESS` 拒绝启动；仅在回环地址（127.0.0.1、::1、
localhost）下节点间才是明文**（单机/测试集群）。生产必须配证书。

## 3. 客户端接入

HTTP 契约对客户端保持稳定，SDK/Web UI/Worker 无需改动，只需把
endpoint 指向任一节点。开发环境的 Web 代理示例：

```bash
SP_API_ORIGIN=http://10.0.0.11:8080 npm run dev --prefix web
```

写请求可以发给任意节点：非 Leader 收到写后经 `ControlService.Propose` 转发给 Leader
提交；读请求经 `ReadIndex` 屏障保证新鲜度（Follower 先问 Leader 已提交索引并等本地
状态机追平，最长 2000 ms，超时返回 503）。客户端不必自行发现 Leader，可在前面放负载均衡。

**反代后的客户端来源（重要）**：`deploy/nginx-storage.conf.sample` 会设置
`X-Forwarded-For`，但服务端默认**不信任**任何代理头。用反代时必须显式配置
`TRUSTED_PROXIES`（nginx 与后端同机时写 `TRUSTED_PROXIES=127.0.0.1`），否则登录限流
的 IP 维度会把所有浏览器算成同一个来源，`WEB_LOGIN_RATE_LIMIT`（默认 10/min）会被
全站共享。取值是 IP 或 CIDR 列表；非法项在启动期直接报错，不静默跳过。补充细节（以
`src/common/netaddr.cpp`、`src/common/config.cpp` 为准）：

- **解析规则**：仅当 TCP 对端地址落在 `TRUSTED_PROXIES` 内才采信 `X-Forwarded-For`；然后
  **从右往左**跳过属于可信代理的地址，取**第一个不可信地址**作为客户端来源。多级代理时必须把
  **所有中间代理**都列入 `TRUSTED_PROXIES`，否则会把某个中间代理当成客户端；遇到非法 IP 项即停止回溯，取
  此前已验证的地址（链为空时即对端地址），未验证的字符串绝不成为来源。
- **IPv4-mapped IPv6 不命中 IPv4 CIDR**：`::ffff:127.0.0.1` 不会匹配 `127.0.0.1`。若
  `LISTEN_ADDRESS` 设为 `::`（双栈），本机 nginx 的对端可能以映射形式出现，此时
  `TRUSTED_PROXIES=127.0.0.1` 失效，需同时写 `::1` 等实际对端形式并实测。
- **对端地址不是合法 IP 字面量时**：不采信代理头，来源解析为空，**跳过 IP 维度限流**（只剩
  用户名维度），而不是把这些连接并进同一个限流桶。
- **列表上限 64 项**，超过启动失败。
- **nginx 样例**使用覆盖式 `proxy_set_header X-Forwarded-For $remote_addr;`（而不是
  `$proxy_add_x_forwarded_for`），即丢弃客户端自带的 XFF，避免伪造；若前面还有一层 LB，
  需相应改配置并把该 LB 加入 `TRUSTED_PROXIES`。
- **追加式代理（评审 3.13）**：若前置代理改用追加式（HAProxy `option forwardfor`、nginx
  `$proxy_add_x_forwarded_for`），请求会带**多条** `X-Forwarded-For` 头行（或一条含逗号的链）。
  服务端会把同名头行**按出现顺序用 `", "` 合并**后再按上面的"从右往左"规则解析，因此：
  代理必须**保留**客户端原有链路并把自己的来源**追加到链尾**（不得覆盖整条链）；`TRUSTED_PROXIES`
  必须精确列出所有直连的可信代理，否则伪造值会成为链尾真实来源。
- **单 IP 并发上限**：`MAX_CONNECTIONS_PER_IP`（默认 48）按**客户端 IP** 计桶，须小于
  `CONNECTION_LIMIT`（默认 64）才有意义。建桶时机取决于对端是否可信代理（`src/http/server.cpp`
  的 `acquireIpSlot` / `releaseIpSlot` 只做计数，桶键由调用方决定）：
  - 对端**不在** `TRUSTED_PROXIES` 内：`connectionLoop` 在 accept 阶段按对端 IP 占桶（既有行为）。
    超限的新连接**立即关闭**、不进入服务（日志 `http.ip_connection_limit`，指标
    `sp_connections_rejected_ip_total`），也不计入活动连接。
  - 对端**在** `TRUSTED_PROXIES` 内：accept 阶段**不占桶**（那时只看到代理自身），改为
    `serveConnection` 在解析出该连接**首个请求**的客户端 IP 后按**解析后的客户端 IP** 占桶
    （无 `X-Forwarded-For` 或解析失败时回退对端 IP），桶占用到连接关闭为止。超限时该请求返回
    **429 `concurrency_limit`**（带 `Retry-After: 1`）并关闭连接（日志
    `http.client_ip_connection_limit`，同一指标）——连接已经建立、请求头已读，无法像上面那样
    "accept 即关闭"。
  - **语义**：一条 keep-alive 连接只按其**首个**请求的客户端 IP 计一次，之后同一连接上的请求
    不换桶（不会退化成"按请求计数"）。因此代理后的不同客户端各有独立桶，"单个客户端经代理
    把并发推到全局上限"不再可能；登录/审计等**请求级**限流不受影响，仍按已校验的
    `X-Forwarded-For` 客户端 IP 计桶。
  - **代价**：(1) 可信代理对端在首个请求头解析出来之前不占桶，这段窗口只有全局
    `CONNECTION_LIMIT` 兜底——发半截请求头后拖延的客户端最多占用一个连接线程到
    `HEADER_TIMEOUT_SECONDS`；(2) 在解析出客户端 IP 之前就被拒的连接（请求头过大/格式错误）同样
    不占桶；(3) 前置代理既不追加/覆盖 `X-Forwarded-For`、自身又不在 `TRUSTED_PROXIES` 时，仍按
    代理 IP 计桶（与其它 IP 维度限流一致）。**建议**：代理侧仍应配置每源并发（nginx
    `limit_conn`）与总并发，本项不能替代代理侧防护。
  - 上一版本"对可信代理对端完全跳过单 IP 桶"的行为**已移除**；升级后代理对端也按客户端 IP
    受限，若代理后的单客户端合法并发确实超过 `MAX_CONNECTIONS_PER_IP`，应在代理侧合并连接或
    调整本项（仍须 `< CONNECTION_LIMIT`）。
- **`WEB_LOGIN_RATE_LIMIT` 必须写成 `<count>/min`**（默认 `10/min`，count 取值 1–1000，
  其他单位或格式启动失败）。计数键按“用户名”与“来源 IP”两个维度，窗口固定 60 秒；
  `TRUSTED_PROXIES` 没配好时所有浏览器共用一个 IP 桶，等于**全站每分钟共 10 次登录尝试**。
- **验证方法**：从客户端 A 在 60 秒内用 **10 个不同用户名**各做一次错误登录（避免触发单用户
  `WEB_LOGIN_MAX_FAILURES` 锁定），再从另一个 IP 的客户端 B 做一次登录。`TRUSTED_PROXIES`
  配置正确时 B 不受影响；配置错误时 B 的请求返回 **429 `rate_limited`**。同一来源在窗口内
  第 11 次尝试同样返回 429。自动化参考：`python/tests/test_login_rate_limit.py`。
- **nginx `client_max_body_size` 与 `PART_SIZE` 联动**：样例里 `client_max_body_size 128m`
  必须不小于 `PART_SIZE`（分片请求体）。`PART_SIZE` 默认 64 MiB，允许范围到 1 GiB，且服务端把
  整个分片读进内存（见 §9.1）；调大 `PART_SIZE` 时要同时调大 nginx 的该项，否则大分片会被
  nginx 以 413 拒绝，并按 §9.2 重算内存。

## 4. 一致性、故障与恢复

| 场景 | 行为 |
|---|---|
| Leader 提交前宕机 | 新 Leader 按日志重放，未提交对象不可见 |
| 两副本 durable 后客户端断线 | 幂等键可恢复成功结果 |
| 单从副本故障 | 多数派继续服务；读路径按副本列表回退（`sp_blobs_replica_fallback_total`） |
| Leader 故障 | 剩余两节点在选举超时后重新选主并恢复写入。选举超时按节点在排序成员表中的名次错开：**300 ms + 名次×200 ms + 0–99 ms 随机**，三节点约为 300–399 / 500–599 / 700–799 ms；心跳 100 ms。选出 Leader 前 `/health/ready` 返回 503 |
| 少数派分区 | 拒绝写入：对象/上传写入返回 503 `database_unavailable`，账号/会话相关请求返回 503 `service_unavailable`，恢复后追日志 |
| 摘要不一致 | 隔离损坏副本，从健康副本重建（修复巡检） |

**两种 503 的区别**（与 [api.md](api.md) 错误表一致，以代码为准）：

- `service_unavailable`：账号登录/会话/切项目/登出等**认证路径**上，Leader 不可用、元数据未跟上
  Leader（ReadIndex 屏障超时）或登录/会话状态未能经 Raft 提交；客户端应重试。
- `database_unavailable`：对象、上传、版本等**业务写入未达多数派**（Raft 未提交，或块副本持久化
  不足 2 份）；令牌鉴权读在 ReadIndex 屏障超时时也返回它。
- 状态机落盘失败**不会生成单独的 HTTP 码**：本节点 apply 会停在该条之前并重试同一条
  （不推进 `lastApplied`，见 store-design §3），表现为 `sp_raft_apply_lag` 持续增大，随后依赖
  本节点追平的读可能返回上面两种 503。

写入路径：分块 → 主副本落盘（临时文件→SHA-256→`fsync`→原子改名）→ 复制到从副本 →
达到 2 durable → Raft 提交对象 `COMMITTED`。只有 Raft 提交才改变可见性。

### 4.1 故障转移 RTO 演练记录（2026-10-21，P2-3）

计划 P2-3 要求"三节点故障转移演练 + 计时记录，证明 RTO ≤ 15 分钟"。演练脚本已入库：
`scripts/failover_rto_drill.py`（3 节点 gRPC 构建、kill -9 当前 Leader、观测新 Leader、
经新 Leader 完成一次写入、并从幸存节点读回故障前对象验证完整性；可重复执行）。

本机演练（三节点同机不同端口/数据根，`build-grpc/storage-server`，无外部负载）：

```bash
SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
    python3 scripts/failover_rto_drill.py --rounds 2
```

| 轮次 | 被 kill 的 Leader | 新 Leader | 观测到新 Leader | 写入恢复 | 故障前对象完整性 |
|---|---|---|---|---|---|
| 0 | node-1 | node-2 | 1.648 s | 3.244 s | 通过 |
| 1 | node-2 | node-1 | 0.863 s | 2.981 s | 通过 |

口径与边界：RTO_election 为"从 kill 到在幸存节点 `/metrics` 观测到 `sp_raft_is_leader=1`"，
指标刷新周期 1 s（`METRICS_REFRESH_SECONDS` 下限），故该值是**上界**；RTO_write 为"从
kill 到经新 Leader 完成 create+put+complete 全流程"，包含客户端重试窗口。kill -9 不经过
优雅退位，属于最坏的手工故障；单机回环、单客户端、无背景负载，多机生产环境的网络与
磁盘差异需按同一脚本在目标环境复测。实测 RTO 约 3 s，远低于 15 分钟目标。

## 5. 关键配置项

全部来自环境变量；默认值与范围以 `src/common/config.cpp` 为准（超出范围启动失败）。

**集群与节点 RPC**

| 变量 | 说明 | 默认 |
|---|---|---|
| `STORAGE_ROOT` | 数据目录（RocksDB + ChunkStore） | `/var/lib/storage-platform` |
| `CLUSTER_ID` | 集群标识，节点间校验 | `sp-cluster` |
| `NODE_ID` | 本节点 ID，须在 `CLUSTER_NODES` 内 | `node-1` |
| `CLUSTER_NODES` | 成员列表（逗号分隔；去重排序，上限 256）。首次启动播种到 `raft/conf_state`（`conf_index=0`），之后成员以持久化 conf 为准，环境变量只用于漂移诊断。 | 等于 `NODE_ID`（单节点） |
| `CLUSTER_NODE_ENDPOINTS` | `node=host:port` 列表（节点 RPC）；除自身外每个成员都必须有 | 空 |
| `NODE_RPC_ADDRESS` / `NODE_RPC_PORT` | 本节点 RPC 监听；非回环地址必须配节点证书 | `127.0.0.1` / `9090`（端口 1–65535） |
| `CLUSTER_CA_CERT` / `NODE_CERT` / `NODE_KEY` | 节点间双向 TLS；`NODE_CERT`/`NODE_KEY` 成对，配了证书必须有 CA | 空（仅回环下明文） |
| `SP_RPC_CERT_IDENTITY_MODE` | 对端证书身份绑定策略：`enforce`（证书 SAN/CN 必须等于请求头 `node_id`）或 `warn`（仅存量证书轮换期：非回环绑定失败只告警放行，不降级其它校验） | `enforce` |
| `REPAIR_BANDWIDTH_BYTES_PER_SEC` | 修复后台带宽上限，0=不限 | 0（范围 0–2^50） |
| `PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC` | 自动 Placement 总预算；0=关闭自动放置。生效带宽 = floor(预算×30/100)，且仅当修复上限 >0 时与修复上限取较小值；手动迁移不受影响 | 0（范围 0–2^50） |
| `SCRUB_BANDWIDTH_BYTES_PER_SEC` | 周期 scrub（本地副本强制整块校验）的读取带宽上限，与修复带宽独立；不提供不限速 | 16777216（范围 1–2^50） |
| `CHUNK_VERIFY_CACHE_TTL_SECONDS` | 已校验缓存（按文件身份 dev/ino/size/mtime/ctime 命中）存活秒数；命中即跳过整块 SHA | 300（1–86400） |
| `CHUNK_VERIFY_CACHE_ENTRIES` | 已校验缓存条目上限（有界 LRU，避免无界内存） | 4096（1–1048576） |
| `TRUSTED_PROXIES` | 可信反向代理的 IP/CIDR 列表（逗号分隔，最多 64 项）。对端在列表内时才按 `X-Forwarded-For` 解析客户端来源（登录限流的 IP 维度、审计，以及**单 IP 并发桶的桶键**）；反代后不配它会让所有浏览器共用一个限流桶 | 空（不信任代理） |

**快照、GC 与保留期**

| 变量 | 说明 | 默认（范围） |
|---|---|---|
| `SNAPSHOT_THRESHOLD` | 已应用条数超过上次快照多少条后才生成新快照 | 10000（100–10000000） |
| `SNAPSHOT_MIN_INTERVAL_MS` | 两次快照的最小间隔；快照检查随维护循环进行，实际不会比 `EXPIRE_SWEEP_SECONDS` 更频繁 | 60000（1000–3600000） |
| `SNAPSHOT_SEND_FORMAT` | 默认发送 v2；设为 3 仅允许 v3，仍须全体远端成员满足格式、分块 RPC 及 CF schema 能力；接收端兼容两种形状，无接收开关 | 2（2 或 3） |
| `SNAPSHOT_CHUNK_BYTES` | v3 分块发送大小；不代表已验证吞吐量 | 2097152（65536–2097152） |
| `EXPIRE_SWEEP_SECONDS` | 五个独立维护域周期（上传/GC/会话/修复/快照） | 300（1–86400） |
| `METRICS_REFRESH_SECONDS` | 运行时指标刷新与后台目录采样周期；Raft 水位、引擎目录/pending、HTTP tmp 分开刷新，抓取只读缓存 | 5（1–300） |
| `GC_GRACE_SECONDS` | 孤儿块**记录**的年龄宽限（与 trash 无关） | 60（1–86400） |
| `VERSION_RETENTION_DAYS` / `VERSION_RETENTION_SECONDS` | 已删除版本墓碑的保留期；秒级变量大于 0 时优先 | 7（0–3650）/ 0（0–315360000） |
| `UPLOAD_TTL_DAYS` / `UPLOAD_TTL_SECONDS` | 上传会话存活期；秒级变量大于 0 时优先 | 7（1–3650）/ 0（0–315360000） |
| `ASSEMBLING_TTL_SECONDS` | 装配中的上传会话 TTL（秒） | 3600（1–315360000） |
| `UPLOAD_ASSEMBLY_LEASE_SECONDS` | 装配租约窗口（秒） | 30（1–3600） |
| `UPLOAD_ASSEMBLY_RENEW_SECONDS` | 装配续租间隔（秒，不得超过租约窗口） | 10（1–3600） |
| — | `BLOB_RETENTION_DAYS` 与 `INSPECT_BATCH_LIMIT` 当前**无消费点**：样例保留并标注“未接线”，代码不读取；接线前修改它们不会生效 | — |
| —（固定 7 天，不可配置） | trash 保留期，`reclaimTrash(7*24*3600)` 写死在代码里 | 7 天 |

**容量水位**

| 变量 | 说明 | 默认（范围） |
|---|---|---|
| `MIN_FREE_RATIO` | 写后可用空间/容量低于该值则拒绝新增写入（507；检查点见 store-design §10） | 0.10（[0,1)） |
| `WARN_FREE_RATIO` | 须 ≥ `MIN_FREE_RATIO`；当前在分布式路径上**无运行期效果**（告警靠 Prometheus 规则里写死的 0.15） | 0.15（[0,1)） |

**事件标注（`ANNOTATION_*`，见 [lerobot-annotation-design.md](lerobot-annotation-design.md)）**

| 变量 | 默认（范围） |
|---|---|
| `ANNOTATION_LEASE_SECONDS` | 90（30–3600） |
| `ANNOTATION_MAX_LABELS` | 64（1–1024） |
| `ANNOTATION_MAX_EVENTS_PER_EPISODE` | 500（1–10000） |
| `ANNOTATION_MAX_NOTE_BYTES` | 512（1–65536） |
| `ANNOTATION_MAX_DRAFT_BYTES` | 1 MiB（4096–32 MiB） |
| `ANNOTATION_MAX_EPISODES` | 1000（1–100000） |
| `ANNOTATION_PREVIEW_INDEX_MAX_BYTES` | 8 MiB（64 KiB–256 MiB） |
| `ANNOTATION_PATH_PREFIX` / `ANNOTATION_PATH_PREFIX_V2` | `annotations/lerobot_events/v1/` / `annotations/lerobot_events/v2/`（非法前缀启动期拒绝） |
| `ANNOTATION_MEDIA_MAX_RANGE_BYTES` | 8 MiB（64 KiB–256 MiB） |

（v2 前缀缺省由 v1 推导；`config.cpp` 读取两个环境变量并在启动期校验。）

**接入层超时（批次 5 §2）**

| 变量 | 说明 | 默认（范围） |
|---|---|---|
| `HEADER_TIMEOUT_SECONDS` | 请求头阶段总截止（首字节起算）；keep-alive 空闲等待也复用它 | 10（1–86400） |
| `RECEIVE_TIMEOUT_SECONDS` | 单请求总时长上限（头 + 正文接收） | 900（1–86400） |
| `RESPONSE_TIMEOUT_SECONDS` | 最终响应发送的**绝对**截止：覆盖响应头与全部正文，部分进展不重置；超时按 `http.response_failed` 记录发送阶段失败（不发第二个 JSON 错误）并释放连接与下载许可 | 900（1–86400，不提供无限） |
| `IDLE_TIMEOUT_SECONDS` | 空闲连接上限（与头阶段预算取较小值） | 60（1–86400） |
| `HANDSHAKE_TIMEOUT_SECONDS` | TLS 握手总时长上限 | 10（1–300） |
| `SHUTDOWN_GRACE_SECONDS` | `stop` 后已开始请求的完成宽限；到期强制 shutdown 全部活动 socket | 10（0–3600） |
| `IDEMPOTENCY_TTL_SECONDS` | 幂等键记录的保留期 | 604800（1–315360000） |
| `MAX_MANIFEST_ENTRIES` | 单版本清单条目上限 | 10000（1–1000000） |

接入层（`PART_SIZE`、`UPLOAD_CONCURRENCY` 等）与账号会话（`WEB_*`）变量见 §9 与
[ui-username-password-auth-design.md](ui-username-password-auth-design.md)。

## 6. 构建开关

节点间 RPC 依赖 gRPC + Protobuf，构建期自动探测：

- 找到依赖：编译多节点复制路径，`storage-server` 链接 `libgrpc++`。
- 未找到（或 `-DSP_ENABLE_NODE_RPC=OFF`）：引擎按单节点构建，复制跳过，仍可单机运行。

## 7. 数据布局

```text
<STORAGE_ROOT>/raft/                      Raft 日志、term、投票、快照
<STORAGE_ROOT>/meta/                      RocksDB 状态机（meta/placement/chunks/tasks/idempotency 列族）
<STORAGE_ROOT>/chunks/<id[0:2]>/<id[2:4]>/<id>.chunk
<STORAGE_ROOT>/staging/<request_id>/      写入中的临时文件
<STORAGE_ROOT>/trash/<generation>/        待回收（删除先入 trash，固定 7 天后回收）
<STORAGE_ROOT>/trash/corrupt/             摘要校验失败而被隔离的副本（同样按 trash 规则回收）
```

## 8. 已知边界

- **备份/恢复提供停机 CLI**：`sp-admin backup` / `sp-admin restore` 取
  `STORAGE_ROOT/instance.lock` 的同一把 flock，流程与限制见
  [backup-restore-procedure.md](backup-restore-procedure.md)；自动调度、热备与跨地域复制
  仍未提供。只有与数据同故障域的 Raft 快照不足以做灾备。
- **成员变更已进入 Raft**：投票成员持久化在 `raft/conf_state` 并随快照携带，`cluster` 子命令
  经离线队列入队、由节点启动后的消费者按序提交（一次只允许一条未完成变更）；加入走
  「learner → 追平 → promote」。成员变更本身不改 Placement；手动迁移和退休见下节。
  复合变更（一次多台）仍未提供，驱逐窗口沿用 store-design §11；变更后**不可原地降级**；
  promote 要求目标 learner 在线并已追平。迁移期间拒绝成员变更，缩容先迁移、后移除。
- 容量/升级与多机目标环境验收仍未完成；本机 kill Leader 的 RPO/RTO 历史证据见 §4.1，
  不能推广为多机、分区、时钟偏移或磁盘满的已验证承诺。
- 节点证书**已绑定**节点 ID（默认强制，SAN/CN 须等于 `node_id`；存量证书可临时用
  `SP_RPC_CERT_IDENTITY_MODE=warn` 过渡，见 §2.2）；令牌已有环境变量/stdin 通道，运维不得
  使用明文命令行参数。
- **早拒答的收尾已覆盖头部阶段与 TLS**（明文正文阶段见 v2.39，合并 c3d7690；本分支补齐另两条入口）：
  鉴权/CSRF/限流在**读正文之前**拒答时，服务端原先写完响应即 close，而客户端仍在写请求 →
  内核回 RST → **响应可能丢失**。现在统一走一个入口 `drainBeforeEarlyClose()`
  （`src/http/server.cpp`）：先在写侧半关（明文 `shutdown(SHUT_WR)` 发 FIN；TLS `SSL_shutdown`
  发 close_notify，非阻塞 fd + poll 绝对截止续做 WANT_READ/WANT_WRITE），再在
  **≤64 KiB / ≤2 s**（`kLingerDrainMaxBytes` / `kLingerDrainMaxAge`）内丢弃对端仍在写的字节，
  然后才 close；不设 `SO_LINGER=0`，fd 仍只在连接注册表锁内 close（排空在锁外执行，期间条目已
  移除但 fd 未 close，编号不会被复用 → 无 ABA）。三条调用入口：
  1. **正文阶段早拒答**：`!bKeepAlive` 且正文未读完（`!m_bBodyConsumed && Content-Length > 0`）——
     按 Content-Length 确知还有正文才排空，已读完的连接不白等预算。
  2. **头部阶段**：431（请求头 > 32 KiB）与头解析失败（请求行/头语法错误、`Content-Length` 非法、
     414 等）这两条早退**无条件**排空——此时连请求头都没解析完，无从得知是否还有正文。
  3. **TLS**：`TlsTransport::drainBeforeClose` 已实现（`src/http/tls.cpp`），状态机为
     "`SSL_shutdown` 发 close_notify（`SSL_SENT_SHUTDOWN` 置位）→ 继续 `SSL_read` 丢弃应用数据"；
     `SSL_ERROR_ZERO_RETURN`（对端 close_notify）、预算用尽、`WANT_*` 等待超时都正常结束，
     其它错误只记日志（`http.tls_drain_shutdown_failed` / `http.tls_drain_read_failed`）、
     **绝不抛出**；析构在 close_notify 已发出时不再二次 `SSL_shutdown`（否则会转去等对端
     close_notify，在阻塞 fd 上等到 `SO_RCVTIMEO`，把有界收尾变成无界等待）。
  仍存边界：预算固定 64 KiB / 2 s，超出且客户端不停写时仍可能 RST；CORS 预检 OPTIONS（204 无正文）
  **不纳入**排空（否则会把客户端紧随其后的真实请求一起排掉，破坏预检）；`http.request_timeout`、
  读错误、连接空转关闭这些"未写出响应"的路径也不排空（没有要保护的响应）。**Slowloris 取舍**：
  头部阶段无条件排空意味着"发了半截头/超大请求头后继续慢速灌数据"的客户端最坏可占用其连接线程
  2 s（每连接一次，不随其发送量延长）。**取证口径**：v2.39 的字节级取证（100 轮原始 socket 分批写
  正文，见 [store-design.md](store-design.md) 变更记录 v2.39）只覆盖**明文正文阶段**；头部阶段与 TLS
  的修法本轮实施，**未重新运行那套取证脚本**，故此处不为它们引用任何复现率数字。同一族修法此前在
  `feature/p-httptail`（`a93a314`）实现过、未合入本分支（`git merge-base --is-ancestor a93a314 HEAD`
  为否），本分支按同一语义另行实现，不是 cherry-pick。
- 离线引导已采用单节点队列与 Raft 应用；队列的版本门控缺陷（投票成员永久缺席即阻断）已关闭（`4589611`，见 §2.1），仍不承诺逐项结果查询或跨命令原子性。

**第三方库不在系统前缀时的 sp-admin**：`sp-admin` 会剥离引导子进程的 `LD_*`（防止动态库注入），
因此从非系统前缀（例如 `~/opt/sp-grpc`）构建的 `storage-server` 被它直接调用时会报
`libupb_wire_lib.so… not found`。用**固定变量名**显式开启：
`SP_ADMIN_LD_LIBRARY_PATH=/path/to/lib`（只映射成子进程的 `LD_LIBRARY_PATH`，不继承 shell 里
任意 `LD_*`）。系统前缀安装无需设置。

## 9. 容量规划（内存与磁盘）

> 说明：下面的上界由代码路径**推导（未做压测）**，用于给容器内存限额、`PART_SIZE` 与并发
> 配置定标；改动这些配置前先按本节重算。

### 9.1 单请求内存上界

| 路径 | 内存上界 | 依据 |
|---|---|---|
| 分片上传 `PUT /v1/uploads/{id}/parts/{n}` | **`PART_SIZE`**（默认 64 MiB，范围 1 MiB–1 GiB）+ 64 KiB | 接入层把整个分片累积进一个 `std::string`（`src/api/gateway.cpp` 的 parts 分支），随后整片交给引擎 |
| 其它（JSON 等）请求体 | `BODY_MEMORY_LIMIT`（默认 1 MiB），超出溢写临时文件 | `src/http/server.cpp` 请求体处理 |
| 下载 / Range 读取 | 64 KiB/块（流式） | 接入层按块拉取，整段对象不入内存 |
| 副本回退读（本地副本缺失/损坏） | **一个对象块 ≤ 256 MiB** | 读回退把整块读进 `cache.m_strRemoteData`（`src/engine/distributed_engine.cpp` 读回退段） |
| 装配上传对象（`POST /v1/uploads/{id}/complete`） | **一个对象块 256 MiB**（`reserve(k_u64ChunkSize)`，`k_u64ChunkSize = 256 MiB`），外加正在处理的一个分片 | `assembleUploadToObject` |

### 9.2 并发与峰值估算

创建上传、分片上传与完成上传共用 `UPLOAD_CONCURRENCY` 个许可（`src/api/service.cpp`
`acquirePermit`），所以上传侧同时在内存里的请求数 ≤ `UPLOAD_CONCURRENCY`，每个取
“分片 `PART_SIZE`”或“装配 256 MiB + 分片 `PART_SIZE`”中的较大者。

峰值 ≈ 连接数 × 请求体上界 + `UPLOAD_CONCURRENCY` × max(`PART_SIZE`, 256 MiB + `PART_SIZE`) +
`DOWNLOAD_CONCURRENCY` × 回退块 256 MiB + RocksDB 与进程自身开销（未测量）。

按默认值（`PART_SIZE=64MiB`、`UPLOAD_CONCURRENCY=4`、`DOWNLOAD_CONCURRENCY=16`、`CONNECTION_LIMIT=64`）粗估（**推导值，未压测**）：

- 分片上传：4 × 64 MiB ≈ **256 MiB**
- 装配上传（上传许可全部用于完成请求的最坏情形）：4 × (256 MiB + 64 MiB) ≈ **1.25 GiB**
- 下载回退（最坏情况全部命中）：16 × 256 MiB ≈ **4 GiB**
- 请求体：64 × 1 MiB ≈ 64 MiB
- 合计：仅分片上传时 256 MiB + 4 GiB + 64 MiB ≈ **4.3 GiB**；计入装配上传最坏情形时
  1.25 GiB + 4 GiB + 64 MiB ≈ **5.3 GiB**，二者均未含 RocksDB 与进程自身开销。

**内存预留建议**：最坏情形下不应低于约 **5.3 GiB**（推导值）并再为 RocksDB/进程留余量；
若实测或策略上不会出现大量并发副本回退读（回退读只在本地副本缺失/损坏时发生），最小起步值
可按“无回退”估算：装配最坏 1.25 GiB + 请求体 64 MiB ≈ 1.3 GiB，再加余量，即 **≥2 GiB 起步**。
内存吃紧时优先同时下调 `UPLOAD_CONCURRENCY` 与 `PART_SIZE`（两者是乘积关系），并考虑下调
`DOWNLOAD_CONCURRENCY`（回退最坏值的主因），而不是下调 `MAX_FILE_SIZE`。

### 9.3 磁盘

- 三副本：有效数据容量 ≈ **裸容量 ÷ 3**。
- 水位：`MIN_FREE_RATIO=0.10` 拒绝新增写入；`WARN_FREE_RATIO=0.15` 目前**没有运行期效果**
  （仅启动校验 `MIN ≤ WARN`），低水位告警由 `deploy/prometheus-rules.yml` 的
  `sp_disk_available_ratio < 0.15` 规则提供。创建上传及标注准备做预检；分片、对象装配、
  副本接收、HTTP 溢写、修复与迁移另有实际写入预约。容量不足按稳定错误码区分 507，
  普通 I/O 故障仍为 500/503；预算不覆盖外部进程和全部元数据开销。判据与边界见
  [store-design.md §10](store-design.md#10-容量水位与-507-语义)。
- 删除不立即释放：已删除版本先保留 `VERSION_RETENTION_DAYS`（默认 7 天）；之后块文件移入
  `<STORAGE_ROOT>/trash/<generation>/`，再**固定保留 7 天**（代码常量
  `reclaimTrash(7*24*3600)`，不可配置）才物理删除；`GC_GRACE_SECONDS`（默认 60 s）只是
  孤儿块**记录**的年龄宽限，与 trash 无关。过期上传的分片块同样经 trash 的 7 天。
- 规划公式：**所需裸容量 ≈ 3 × (活跃数据 + 删除后仍占盘的数据量) ÷ (1 − `MIN_FREE_RATIO` − 余量)**，
  其中“删除后仍占盘的数据量”按“版本保留期（`VERSION_RETENTION_DAYS`）+ trash 固定 7 天”
  的窗口内被删除/过期的数据量估算（上传会话过期的数据则按 `UPLOAD_TTL_DAYS` + 7 天）。

### 9.4 观测与后续项

- 可观测：`sp_active_connections`、`sp_active_uploads`、`sp_active_downloads`、`sp_tmp_bytes`、
  `sp_staging_files`、`sp_disk_available_ratio`；进程 RSS 由容器/主机侧监控（服务端未暴露内存 gauge）。
- `sp_tmp_bytes`：`STORAGE_ROOT` 下 **tmp、HTTP 溢写目录与 staging** 三处的普通文件字节合计
  （符号链接不跟随、不重复计入）。**任一目录扫描失败时该 gauge 输出 Prometheus 的 `NaN`**，并把
  `sp_tmp_bytes_collection_errors_total` 加一——**`NaN` 不是 0**，告警规则不要把它当“没有占用”。
  上传完成或清理使枚举到的条目消失时忽略该条目，使用目录 fd 与不跟随链接的单次属性读取，
  避免正常 rename/unlink 产生未知样本；权限与 IO 错误仍算采集失败。
- `sp_chunkref_reference_decodes_total`：权威引用扫描实际执行 JSON 解码的累计记录数；
  同键、完整原始值相同的缓存命中不增加。此计数不表示索引回填完成，也不替代读取错误监控。
- 尚未改成流式（记为后续项，改之前先更新本节）：
  1. 分片上传在接入层整片累积（注释与实现不符，`PART_SIZE` 是硬上界）；
  2. 副本回退读整块入内存（≤256 MiB/次），可改为按范围拉回、边校验边重写本地副本。

## 训练交付导出（sp-admin export-training）

训练交付导出是**停机只读**命令：取 `STORAGE_ROOT/instance.lock` 的同一把 flock，
服务运行中拒绝（退出 2）；只读暂存目录与 `STORAGE_ROOT/chunks`，不打开 RocksDB、
不写业务键、不访问网络。输出按
[训练流水线设计](training-pipeline-design.md) §4.1 的离线交换目录生成，同一输入
两次导出逐字节相同（时间戳取自记录，不读当前时钟）。

**前置（在线阶段）**：通过公开 API 读取明确版本
（`GET /v1/packages/{p}/versions/{v}`）与标注/QC/审核记录，冻结到本机暂存目录；
人工复核 `snapshot.json`/`splits.json`/`instructions.jsonl` 与证据。导出不提供
“从 RocksDB 猜最新版本”的路径。

暂存目录：

```text
<staging>/
├── transfer.json          # schema_version/transfer_id/created_by/created_at/raw_hdf5_included
├── snapshot.json          # snapshot_id/created_at/created_by/episodes[]（episode_id、批次、来源组、evidence_file）
├── splits.json            # train/val/test 冻结名单；可选 batch_assignment
├── instructions.jsonl     # 每行含 instruction_id/original/english/source/verified_by/verified_at
├── manifests/             # GET version 的原始响应（含 manifest_digest 与带 size/sha256 的 entries）
└── evidence/              # 逐 episode 证据与标注/QC/控制/转换记录
```

`manifests/` 里的每条来源版本必须是 `PUBLISHED`；导出会重算
`manifest_digest`（响应里的 `size`/`sha256`/`chunks` 由服务端补齐、不参与摘要），并检查
每个交付文件与 Manifest 条目逐字节一致。

**跨块 Blob（有序块映射）**：对象正文按引擎块切分，块 ID 是各块**自身内容**的 SHA-256，
所以大于单块（256 MiB）的文件不可能用整文件摘要定位块文件。版本响应为每条 entry 给出
`chunks`（`index`/`chunk_id`/`length`，见 [API 契约](api.md)「GET version」），冻结
`manifests/` 时必须原样保留；导出按该顺序逐块复制、逐块复核摘要，再用整文件 `sha256`
与 `size` 复核重组结果。缺 `chunks` 的遗留记录只有在"必然单块"（空文件或 `size <= 256 MiB`）
时才按"块 ID == 整文件摘要"成立；跨块条目缺映射一律退出 **4** 并说明需要重新冻结，
**不再**误报成"块缺失（历史版本已被回收）"。

```bash
python3 -m sp_admin export-training \
  --input /srv/transfer-staging/snapshot-dr02-20261014-001 \
  --output /media/usb-001/transfer-train-20261014-001
```

常用参数：`--storage-root`（缺省 `STORAGE_ROOT`）、`--force`（覆盖已存在输出目录）、
`--json`（机器可读摘要）。

**判据**

- 退出码 0：成功；人类输出含“已导出训练交付包”，`--json` 的 `status=EXPORTED`
  并给出 `episode_count`、`file_count`、`checksums_sha256`。
- 退出码 2：服务运行中（stderr 含“实例锁被占用”）、参数或暂存目录校验失败；
  不会创建输出目录。
- 退出码 3：输出目录已存在且未加 `--force`。
- 退出码 4：来源版本 `manifest_digest` 不符、块缺失/大小或 SHA-256 不符、
  跨块条目缺少 `chunks` 映射、重组后的整文件摘要/大小与条目不符、
  标注/QC 摘要与来源版本不一致、快照声明的摘要与实际文件不符。
- 退出码 5：写输出失败（临时目录会清理）。
- 导出后在交付目录执行 `sha256sum -c checksums.sha256` 必须退出 0；
  `payload-index.json` 的 `size_bytes`/`sha256`/`source`（包 ID、版本、
  Manifest 条目）必须与真实文件及 `manifests/` 记录一致。
- 复跑同一 `--input` 到两个不同 `--output`，两份目录的每个文件 SHA-256 必须相同。

**边界**

- 空快照（`episodes=[]`）允许导出为可校验的空交付包，README 会明确标注
  “不可用于正式训练”；训练准入仍要求 train/val/test 三个非空集合。
- 原始 HDF5 只做血缘校验：来源版本必须存在且块可读，但**不复制**到交付目录；
  `transfer.json` 的 `raw_hdf5_included` 必须与实际交付内容一致。
- 导出不判断 QC/审核是否足以准入，也不生成 train/val/test 划分；这些是冻结快照
  前的人工/上游职责。缺字段、版本不可读或摘要不符一律停止，不回退最新版本。
- 当前输入需要人工从公开 API 冻结；尚未提供“在线平台上一键生成暂存目录”的工具。

## 容量与回收

> 本节标题刻意不带编号，使 `deploy/prometheus-rules.yml` 中的锚点
> `docs/distributed-operations.md#容量与回收` 有效。内容只覆盖代码与现有 deploy 能支撑的部分。

**观测**

- `sp_disk_available_ratio`：`STORAGE_ROOT` 所在文件系统的 `available/capacity`（不含特权保留
  块），由后台周期采样；缓存过期为 NaN。
- `sp_write_rejected_capacity_total`：HTTP 507 的累计次数（由“创建上传”的空间检查与标注 prepare 的预览产物估算产生）。
- 回收类：`sp_uploads_expired_total`、`sp_versions_deleted_total`、`sp_chunks_gc_total`、
  `sp_objects_gc_total`；`sp_staging_files`（staging 残留文件数）、`sp_tmp_bytes`。
- 跨节点 GC v2（批次 5，D4）：`sp_chunk_gc_pending_tasks`（待确认任务数）、
  `sp_chunk_gc_oldest_pending_age_seconds`（最老任务年龄；**没有任何已知时刻的任务时输出 NaN**）、
  `sp_chunk_gc_pending_unknown_time_tasks`（时刻未知的任务数）、`sp_chunk_gc_pending_query_failures_total`
  （查询失败次数——**查询失败时两个 gauge 都是 NaN，不是 0**，告警不要把 NaN 当健康）、
  `sp_chunk_gc_backfill_remaining_tombstones`（回填剩余墓碑，**从未核对时为 NaN**）、
  `sp_chunk_gc_unrepresentable_tombstones`（不可规范化的旧墓碑数）。这些指标不带 chunk/node 标签。
- 事件计数由维护任务推进；pending/目录 gauge 后台周期采样，周期
  METRICS_REFRESH_SECONDS。上传/GC/会话/修复/快照五域各按 EXPIRE_SWEEP_SECONDS 调度，
  同域仍串行。孤儿候选有内存游标，但权威引用集合仍全量扫描。

**跨节点 GC v2 的迁移顺序**（批次 5，决策 D4；`feature/chunk_gc_v2` 标记缺失即未启用）：

1. **能力升级**（标记仍 false）：先把所有节点升到支持 cv=3 的版本；旧命令在此期间保持历史语义。
2. **Raft 启用保留意图**：用 cv=3 的 `enable_chunk_gc_v2` **单向**启用（不提供关闭命令）。启用
   **不要求**全量回填完成；但一旦启用，GC **只消费 pending 任务**，尚未迁移的旧墓碑由**回填**与
   保留辅助函数接管——**不得**再让旧的本地 purge 处理它们。
3. **分批回填**：`backfill_chunk_gc_pending` 按复制墓碑的键序分页（**每页 ≤128**），换 Leader 或重启
   可从页首续做；同值 CAS 幂等且**保留原 `deleted_at_ms` 与副本集合**。全量扫描后用
   `sp_chunk_gc_backfill_remaining_tombstones` 核对**未迁移为 0**（从未核对时该值为 NaN）。
4. **稳态**：GC 逐副本调用 `RetireChunkGeneration` 确认，收齐确认后由完成命令清墓碑。

`cv=3` 门控：这些 op 的最低命令版本固定为 3，**对端只支持 cv=2 时提交侧拒绝**
（`cluster_version_too_old`）且不留下半状态；水位升到 3 后**禁止直接降级**。

**不可规范化墓碑的处置**（`generation=0` 或缺字段的旧墓碑）：它们**不能**被推断成可删除任务——
没有代际与副本集合就没有可确认的删除范围，自动删墓碑会丢掉一次真实的清理义务，按 0/缺字段
推断删除范围则会删掉更新代的在线副本。因此只提供**可审计的显式处置**：

```bash
# 1) 只读盘点（停机；脱敏样本 + 计数，不当作异常，不会自动修复）
./build/storage-server inspect-state        # 看 chunk_gc_v2 分项：unrepresentable / unmigrated / ...
# 2) 确认后入队处置（delete 删墓碑只留只读记录；quarantine 保留只读记录）
./build/storage-server bootstrap-dispose-chunk-gc-tombstone <chunk_id> <delete|quarantine> <理由...>
python3 -m sp_admin gc dispose-tombstone --chunk-id <id> --action delete --reason <文本> --confirm
```

处置写**只读记录** `chunkgc_disposed/<chunk_id>`（不可删、GC/回填/完成/旧 purge 都不认领）并删墓碑，
**不动任何块文件**；重放幂等。
- **同盘容量是共享预算**（批次 5）：对象 Blob（`BlobStore`）与块文件（`ChunkStore`）在**同一文件系统**
  上共用一份 `WriteBudget`，在途写入先预约再落盘——两份文件不会各自承诺同一块剩余空间。容量不足
  一律按**稳定错误码**分类（`insufficient_storage`，底层 `ENOSPC`/`EDQUOT` 归并），不再靠错误串
  文本匹配；HTTP 溢写与最终块是**两份文件、各计一次**预约。

**507 处置**（容量不足时系统优先保留读取、拒绝写入，**不会自动删除任何业务数据**）：

1. 确认是容量而非其他：507 `insufficient_storage` 且 `sp_disk_available_ratio` 低于
   `MIN_FREE_RATIO`（默认 0.10）；各节点分别查看（磁盘按节点计，三副本各占一份）。
2. 读取不受影响，可继续对外服务；先停止或限制上传流量（降低 `UPLOAD_CONCURRENCY`），避免
   盲区写满（分片/副本写入没有预检，写满时表现为 500/503，见 store-design §10）。
3. 释放空间只能靠**回收**或**扩容磁盘**：
   - 已删除版本在 `VERSION_RETENTION_DAYS` 后才会被回收；过期上传在 `UPLOAD_TTL_*` 后才过期。
     调小这些保留期需修改环境变量并重启生效，且会缩短误删恢复窗口，请先评估。
   - 回收后的块文件还要在 `trash/` 里再保留**固定 7 天**，期间不释放磁盘。`trash/` 子目录是已被
     Raft 删除的块文件或被隔离的损坏副本，代码本身就会在 7 天后整目录删除它们；因此人工删除
     已超过 7 天的目录与代码行为等价，提前删除较新的目录则放弃了“读取中的请求不失败”的缓冲
     （推导，未验证的应急手段，操作前确认该节点没有进行中的读取，且 `trash/corrupt/` 里的
     副本已被修复巡检重建）。
   - 增加节点不可用（成员静态，见 §8）；扩容手段仅限扩大各节点的文件系统（本文未验证流程）。
4. 处置后确认 `sp_disk_available_ratio` 回升到 `MIN_FREE_RATIO` 以上，创建上传不再返回 507。

**trash 与 GC**：维护循环依次执行过期上传回收、版本墓碑回收、孤儿块回收（含 trash 回收）；
孤儿块回收只由 PG 副本持有者发起并有记录年龄宽限（`GC_GRACE_SECONDS`），详见 store-design §6.4。
`deploy/prometheus-rules.yml` 的 `StorageReclaimFailing` 依赖 `sp_blobs_reclaim_failed_total`，该
计数在代码中只初始化为 0、没有递增点，目前不会触发（见交付汇报，规则文件不在本文范围内）。

## 巡检与修复

> 本节标题同样不带编号，对应 `deploy/prometheus-rules.yml` 的 `#巡检与修复` 锚点。

**机制**（store-design §6.3）：每个节点的维护循环本地遍历全部已提交对象，对“本节点按 PG 应
持有”的块检查是否存在且摘要校验通过；缺失/损坏的块从其他副本拉回并重写，每轮最多修复 256 块，
带宽受 `REPAIR_BANDWIDTH_BYTES_PER_SEC` 限制（默认不限）。读取路径检出损坏副本时会先把它隔离到
`trash/corrupt/` 并回退到其他副本。没有手动触发修复的接口，修复在每个维护周期自动进行。

**离线清单路径审计（`audit-manifests`，批次 5）**：D1 对**新提交**的 Manifest 路径强制校验
（绝对路径、结尾斜杠、反斜杠、冒号、控制字符含 DEL、空路径段、`.`/`..` 段、非合法 UTF-8、空或
超过 1024 字节 → `400 invalid_path`；完全重复或文件与后代前缀冲突 → `422 invalid_manifest`）。
历史版本读取、旧日志重放与快照恢复**不追溯拒绝**。上线前用停机只读子命令盘点影响面：

```bash
# 必须先停服务（取本节点实例锁）；输出只含脱敏计数，不含业务值
./build/storage-server audit-manifests
```

服务运行中执行会以退出码 2 结束（`instance_lock_held:false`）。**强制校验要在所有接入节点升级完成
后才对外宣告生效**（决策设计 D1）——本仓库提供工具与契约，滚动升级的宣告属于发布流程。

**验收脚本（需启用节点 RPC 的构建）**：`python/tests/cluster_nonpg_access_smoke.py` 起**四个真实**
节点，经固定接入节点反复上传，并用与 `placement.cpp` 相同的 Rendezvous 放置独立复算 PG，断言
「接入节点不在 PG 时不落 committed 块、PG 三副本齐全、无游离副本、经接入节点仍可完整读出」。

**写路径压测（P0-1 的改前/改后证据）**：`python3 scripts/bench_write_path.py` 起三个回环节点
（每节点独立数据根，需启用节点 RPC 的构建），按 1/4/16/64 并发各跑 `--duration` 秒的 1 KiB
上传写，输出 ops/s、客户端 P50/P99/P999、`sp_raft_apply_lag` 峰值与 `sp_raft_term` 增量、
按 peer 的复制 P99。**单 peer 延迟注入**用于复现「一个慢 peer 拖垮整集群」：设置
`SP_RPC_BENCH_DELAY_MS`（1–2000）与 `SP_RPC_BENCH_DELAY_PEERS`（如 `node-2`）即可在
`NodeRpcTransport` 发往该 peer 的复制 RPC 前 sleep，等价于 RTT 增加 2×delay。本机没有
root 时 `tc qdisc netem` 不可用，这是文档允许的「应用层 sleep 注入」；**两个变量只在压测时
设置，生产环境必须为空**（默认不注入）。

压测的 `telemetry.jsonl` 在磁盘采样中同时保存 `monotonic`、`wall_time` 和可用时的
`boottime`；结果中的 `clock_observation` 汇总采样间隔、墙钟与单调时钟的差分，
以及 boot clock 与单调时钟的差分。前者可提示校时或休眠，后者用于辅助区分
包含休眠的经过时间；超过 1 秒的差分另列原始事件。该字段只补充执行条件证据，
不单独确认宿主故障、不豁免超时或 503，也不改变既有性能基线和门禁。

**指标**（以 `/metrics` 实际输出为准；Raft 角色/索引类 gauge 由**独立的指标刷新循环**刷新，
默认周期 `METRICS_REFRESH_SECONDS`=5 s。快照与装配类 gauge 由事件路径或采集时即时刷新。
写路径直方图（复制/副本写入/锁等待/apply/last_applied fsync）由采集点即时观测，不依赖轮询）：

| 指标 | 含义 |
|---|---|
| `sp_raft_is_leader` | 本节点当前是否 Leader（1/0）；三节点之和应恒为 1 |
| `sp_raft_term` | 当前任期；持续快速增长说明反复选举 |
| `sp_raft_commit_index` / `sp_raft_applied_index` | 已提交 / 已应用索引 |
| `sp_raft_apply_lag` | `commit − applied`；持续 >0 说明本节点状态机落盘/应用停滞 |
| `sp_write_budget_reserved_bytes` / `sp_write_budget_sample_valid` | 本节点共享 WriteBudget 的在途预约字节；由 `collectMetrics` 采集，valid=1 才可使用。它不是已落盘字节或整个进程的队列长度 |
| `sp_raft_non_member_rpc_rejected_total` | 非成员/被移除节点的节点 RPC 被身份层拒绝的次数（不抬任期） |
| `sp_raft_election_attempts_total` | 本节点发起竞选的次数；被移除节点**不得**增长（身份门生效的证据） |
| `sp_membership_conf_index` / `sp_membership_committed_conf_index` | 生效 / 已提交的成员配置索引（0 = 由 `CLUSTER_NODES` 播种） |
| `sp_membership_drift` | `CLUSTER_NODES` 与持久化配置不一致（1/0）；不一致只告警，不改投票行为 |
| `sp_blobs_replica_fallback_total` | 读取时本地副本不可用而回退到其他副本的次数 |
| `sp_chunks_scrub_corrupt_total` | 巡检/读取检出摘要不一致的副本数 |
| `sp_chunks_repaired_total` | 修复巡检成功重建的块数 |
| `sp_chunks_rebuild_failed_total` | 读路径从健康副本取回内容后重建本地坏副本失败的次数（本次读取仍由远端内容满足，但该副本会持续走远端回退；失败原因见日志 `engine.read_chunk_rebuild_failed`） |
| `sp_chunks_gc_total` / `sp_objects_gc_total` | 回收的块 / 对象数 |
| `sp_staging_files` | staging 目录残留的临时文件数 |
| `sp_conversions_lease_recovered_total` / `sp_conversions_lease_recovery_stale_total` | 租约回收生效 / 因 CAS 拒绝（持有者已续租或任务已被重新领取）的次数 |
| `sp_annotation_preview_index_rejected_total` | 预览索引超过单次读取上限而被拒绝的次数（日志 `annotation.preview_index_too_large`） |
| `sp_auth_login_state_clear_failed_total` | 登录成功后失败计数清理未生效的次数（日志 `auth.login_state_clear_failed`） |
| `sp_raft_replicate_duration_seconds`（histogram，`peer`） | 每次 AppendEntries 的往返耗时；按 peer 的 P99 用于定位慢节点（告警 `RaftReplicationSlowPeer`） |
| `sp_raft_tick_interval_seconds`（histogram） | ticker 相邻轮次的间隔，包含 Raft、引导队列和能力查询；与锁等待分开定位心跳调度延误。间隔 ≥250 ms 记录 `engine.ticker_delayed`，单轮工作 ≥250 ms 记录各阶段耗时 |
| `sp_node_rpc_handler_seconds`（histogram，`method=AppendEntries`） | AppendEntries 服务端入口至 Raft 后端返回；慢处理日志同时给出入口剩余期限、身份检查和后端耗时，不能把 RPC 往返超时一概判为慢盘 |
| `sp_raft_log_append_persist_total` / `sp_raft_log_append_replays_total` | 日志追加同步写尝试数 / 全部条目与 durable 日志完全一致的重放次数；重放省去正文重写须同时匹配任期和正文，若带来新提交边界仍须持久化，缺条目及冲突仍写入 |
| `sp_raft_replicate_failed_total`（counter，`peer`/`reason`） | 复制失败次数；`reason` 有界枚举：`unreachable`（传输层无应答，无法再区分超时/不可达）、`stale`（对端任期更高，本轮作废）、`rejected`（同任期被拒，正常追赶） |
| `sp_raft_replica_write_duration_seconds`（histogram，`peer`） | 三副本 ChunkStore 写入（`m_pWriteChunk`）耗时；与日志复制分开，用于区分"网络慢"与"对端 fsync 慢" |
| `sp_raft_replica_write_failed_total`（counter，`peer`/`reason`） | 副本写入失败次数；`reason=capacity` 表示目标节点容量不足（HTTP 507 的来源），`unavailable` 为其它保守归类 |
| `sp_raft_lock_hold_seconds`（histogram，`site`） | 协议锁持有时长；除 `propose_append` 记录追加入口串行锁外，其余 `tick`/`propose`/`readindex`/`apply`/`apply_publish`/`snapshot`/`rpc`/`replicate_dispatch`/`replicate_prepare`/`replicate_merge` 记录 Raft 状态锁。`snapshot` 只统计持锁段，锁外序列化不计入 |
| `sp_raft_lock_wait_seconds`（histogram，`site`） | 取 `m_mtxRaft` 的等待时长（同一组 `site`）；P99 高说明锁争用，对照 hold 判断是慢操作还是锁粒度问题（告警 `RaftLockContended`） |
| `sp_raft_propose_to_commit_seconds`（histogram，`op`） | `propose()` 入口到该索引被 commit 的端到端时延；`op` 取命令表的算子名（基数 < 50，无需裁剪）。apply 与返回结果不计入 |
| `sp_raft_propose_append_duration_seconds`（histogram，`op`） | 成功追加命令从入口到派发的耗时，含排队、容量等待、批次同步追加及复制派发；不是单次磁盘写耗时 |
| `sp_raft_propose_append_batches_total` / `sp_raft_propose_appended_entries_total` | 成功同步追加的批次数 / 条目数；每条仍独立等待多数派与自己的施加结果 |
| `sp_raft_propose_failed_total`（`reason`） | `admission_timeout` / `commit_timeout` / `apply_timeout` 的请求数；不包含全部早期拒绝。容量等待超时也计失败，不自动视为合格背压 |
| `sp_raft_apply_duration_seconds`（histogram） | 每条命令 `apply`（状态机执行）的耗时，不含 `last_applied` 落盘 |
| `sp_metastate_mutex_wait_seconds`（histogram） | 元数据状态机全局锁等待（P1-5 取证）；mean 微秒级说明单锁不是瓶颈，>1 ms 时再评估分片/读写锁 |
| `sp_raft_last_applied_sync_seconds`（histogram） | `RaftLog::setLastApplied` 单次同步落盘（RocksDB `sync=true`）耗时；由 apply worker 在 Raft 锁外执行，与 `apply_publish` 锁等待分开判断磁盘慢和发布争用 |
| `sp_raft_snapshot_persist_duration_seconds`（histogram，`format`/`phase`） | 快照原子批次的准备与同步写入耗时；`format=2/3`，`phase=prepare/write`，用于区分日志压缩/构造与 RocksDB WAL/fsync。压缩用同批范围墓碑，不逐条扫描日志 |
| `sp_raft_snapshot_send_queue_depth`（gauge） | 快照发送队列深度（入队/出队两处维护）；持续 >0 说明发送跟不上或 learner 慢 |
| `sp_raft_snapshot_send_active`（gauge） | 正在发送快照的 peer 数（P1-6：每 peer 一个发送线程）；持续等于成员数且队列 >0 说明整体发送慢 |
| `sp_raft_snapshot_send_inflight`（gauge） | 在途快照发送的 peer 数（同一 peer 同时最多一个） |
| `sp_upload_assembly_inflight`（gauge） | 在途装配会话数（`assembleUploadToObject` 的并发执行数） |
| `sp_upload_assembly_bytes`（gauge） | 在途装配会话的**声明大小之和**。口径是内存占用**上界**而非进程 RSS：装配是流式合并，实际常驻缓冲为"一个对象块（`kChunkSize`）+ 一个分片" |

**常见判读**

节点 RPC 按 peer 分别缓存控制与大块数据连接，并使用独立 gRPC subchannel pool：
RequestVote、AppendEntries、ReadIndex、Membership 与提交转发走控制连接；块复制/读取、
repair 和快照走数据连接。这样大块 RPC 的 HTTP/2 排队与流控不占用心跳连接。
该隔离不放宽 100 ms Raft RPC 截止、300 ms 复制等待或 quorum 规则，也不等于
磁盘延迟可以无限增加。定位超时应同时核对 RPC 往返、入口剩余期限、处理器耗时、
Raft 锁与 ticker 间隔；仅看到最终 ready/lag=0 不能抵消运行期失败。

Leader 的 ReadIndex 前置提交、读取后派发的 quorum 确认和本地 apply 共用入口
起算的 1 秒总期限；不会为各阶段重新计时，也不套用写复制的 300 毫秒等待窗口。
Follower 向 Leader 请求 ReadIndex 的 RPC 保留既有 1500 毫秒截止；新鲜性屏障、
多数派及同一任期/领导代际/成员配置的检查不变。`sp_raft_read_index_failed_total`
按 `reason="quorum_timeout"` / `reason="apply_timeout"` 区分失败阶段。

普通副本复制将新日志与本次消息已经确认的提交前缀放入同一个 `sync=true`
WriteBatch；成功落盘才发布两者的内存边界。成员配置条目或 pending 配置仍按原先
顺序逐项采纳和提交。`sp_raft_log_append_commit_batches_total` 统计成功合并的批次，
`sp_raft_commit_index_persist_total` 统计单独提交边界的同步写入尝试；相同日志重发
若带来新提交位置仍须持久化，不能把正文已存在当作该边界也已经 durable。

`last_applied` 同步写入使用独立串行锁，既不持 Raft 锁，也不持日志主锁；
日志查询、同任期心跳及 RocksDB 的其它线程安全操作不等待该应用层主锁。该字段
仅在 `sync=true` 写成功后原子发布。数据库关闭/重新打开、快照安装收尾同时排斥
applied 写入，不能提前释放 DB 或让较早写入覆盖安装后的新边界。磁盘本身停顿
仍可能影响并发写；该拆分不保证任意慢盘下的可用性，也不放宽超时或持久性规则。

- 某节点 `sp_chunks_scrub_corrupt_total` 增长：该节点磁盘或文件被改写；确认随后
  `sp_chunks_repaired_total` 同步增长。日志事件：`engine.scrub_corrupt`、
  `engine.repair_chunk_restored`、`engine.repair_chunk_failed`（无健康副本可拉）、
  `engine.repair_no_space`（修复写盘前空间不足，跳过该块等下一轮）。
- `sp_blobs_replica_fallback_total` 持续增长：本地副本缺失或损坏，回退读会整块进内存（§9.1）。
- 无 Leader / 反复选举：`/health/ready` 返回 503；检查 `sp_raft_term` 增长、节点间网络与 TLS 证书
  （日志 `engine.node_rpc_*`、`engine.raft_leader`）。
- 落后节点追不上：`sp_raft_apply_lag` 与日志 `engine.raft_snapshot*`；快照与 `InstallSnapshot` 的已知
  疑点见 store-design §11。

**告警规则与指标的对应**：`deploy/prometheus-rules.yml` 里 `StorageBlobUnavailable`、
`StorageInspectionInconsistent`、`StorageReclaimFailing` 使用的计数器（`sp_blobs_unavailable_total`、
`sp_blobs_inconsistent_total`、`sp_blobs_reclaim_failed_total`）在代码中只初始化为 0、没有递增点；
副本损坏请以上表的 `sp_chunks_scrub_corrupt_total` 为准。`sp_raft_*` 的告警见
`storage-platform-availability` 组的 `RaftApplyLagGrowing`（apply_lag 10 分钟单调增长且 >100）、
`RaftReplicationSlowPeer`（按 peer 的复制 P99 > 500ms）与 `RaftLockContended`（按 site 的取锁等待
P99 > 100ms）。

**离线管理队列的诊断与确认处置**（批次 4 R08）

引导类改状态命令是**先入本节点队列**（`admin_queue/<seq>`）、待节点启动后才按序经 Raft 生效。
若某条命令被判定为**确定性业务失败**或**无法解析**，它会被标记为 `failed`/`blocked` 并
**停止自动重试**——此时后续入队的命令会被它堵住。诊断与处置都必须**停机**执行（取本节点实例锁）：

```bash
# 运行中执行会以退出码 2 结束（instance_lock_held:false）
./build/storage-server inspect-admin-queue                  # 人类可读：状态/原因码/时间/是否队首阻塞
./build/storage-server inspect-admin-queue --status blocked --json
./build/storage-server ack-admin-queue-failure --seq 7 [--admin-op-id <id>]
python3 -m sp_admin queue inspect --json
python3 -m sp_admin queue ack-failure --seq 7
```

- 输出**脱敏**：只给序号、op、状态、原因码、时间与脱敏目标（令牌摘要与明文都不打印）。
- 状态派生：`pending`（条目在、无诊断）/ `applied`（条目在且状态机 `adminop/<id>` 有成功首结果）/
  `failed` 或 `blocked`（有诊断）/ `acked`（条目与诊断已移除、归档在）。
- 退出码：`0` 完成 / `2` 未取得实例锁（服务在跑）/ `1` 未完成或被拒。
- `ack` 只接受 `failed`/`blocked`（`pending`/`applied` 拒绝），**幂等**且不改首次确认时间；
  它把「移除条目 + 删诊断 + 写归档 `admin_queue_archive/<seq>`」放在**同一 sync WriteBatch**。
- **确认处置不等于业务成功**：原命令的失败没有被修复，归档里写明
  `disposition=acknowledged_failure`、`followup=new_admin_op_id_required`——重做必须用**新的
  `admin_op_id`** 重新入队；`ack` 不会自动重试、也不会丢弃业务命令。

**撤销的顺序语义（credential_order_v1，批次 4 R05）**

批量撤销（`revoke-all-tokens`、禁用用户等）按 **Raft apply 顺序**裁决，**不再用墙钟**：凭据记录带
签发/创建的 apply 索引，水位记录被撤销到的索引，**索引 ≤ 非零水位的凭据一律拒绝**。因此"先签发
（墙钟很晚）、后撤销（apply 索引更早）"这类节点时钟差与迟到请求都被正确处理。

启用步骤（**必须全量升级后再启用；启用后禁止旧版原地降级**）：

```bash
# 1) 先看影响面（只读，只含计数，不含 id/摘要/正文）
curl -s .../v1/admin/features | jq '.credential_order_v1.impact'
# 2) 在线启用（管理员会话 + CSRF + Idempotency-Key）
#    POST /v1/admin/features/credential-order-v1
# 3) 或停机入队（二者等价，走同一个 apply 分支）
./build/storage-server bootstrap-enable-credential-order-v1
python3 -m sp_admin feature enable-credential-order-v1
```

`impact` 的六个字段（`tokens_total`、`tokens_requiring_reissue`、`sessions_total`、
`sessions_requiring_reauth`、`projects_with_legacy_token_water`、`users_with_legacy_session_water`）
用于提前安排重新登录与令牌替换。**legacy 迁移是保守的**：目标范围已有旧墙钟水位时，该范围内没有
顺序索引的旧凭据会被拒绝（要求重新登录或重新签发）；没有旧水位时可继续使用，但**下一次顺序撤销
会覆盖它**。单独 `revoked`、用户 `disabled`、过期与项目授权检查始终生效。

**管理去重记录与审计的保留期（批次 4 §5.9.4）**

`adminop/<id>` 是**幂等去重**记录：只要对应命令还可能被重放，它就是唯一屏障。因此它的回收
**只按 Raft 日志压缩边界**判定——记录带 `apply_index`，只有 `apply_index + 64 ≤ 快照 lastIncludedIndex`
才删（此时重放区间 `(snapshotIndex, lastApplied]` 已不含该命令）；**时间不参与**，"停机队列很久以后
再重试同键"靠边界兜住。`admin_audit/` 走显式保留期 `ADMIN_AUDIT_RETENTION_DAYS`（默认 0 = 不回收）。
删除动作写独立留痕族 `admin_reclaim/<kind>/<apply_index>`（可审计，且不被自身递归回收）。

**滚动升级注意**：这两条回收命令是 cv=3 的内部维护命令，而**旧二进制同样上报 cv=3**，提交侧门控
分辨不出"支持 cv=3"与"支持这两条 op"——新 Leader 一旦提交，尚未升级的节点会因未知 op **fail-stop**。
因此两条回收**默认关闭**，必须等所有节点升级完成后显式打开：

```bash
ADMIN_RETENTION_ENABLED=1          # 只认字面量 1；默认关闭
ADMIN_AUDIT_RETENTION_DAYS=180     # 0 = 不回收审计（默认）
```

指标：`sp_adminop_reclaimed_total`、`sp_admin_audit_reclaimed_total`、两个 `*_reclaim_failed_total`、
`sp_adminop_reclaim_eligible`、`sp_admin_audit_reclaim_eligible`（读取失败输出 **NaN，不是 0**）、
`sp_admin_audit_retention_days`。没有快照（`SNAPSHOT_THRESHOLD=0`）时 `adminop/` **永不回收**。

## 成员变更运维（P3-1 W5）

成员变更（voters/learners）由 Raft 的配置条目承载（store-design §11、raft-membership 设计
W1–W5）。运维入口是 `sp-admin cluster` 的四个子命令（status / add-learner / promote /
remove，底层入口是 set），**全部须停机执行**（引擎持有实例锁）：

| 命令 | 语义 | 退出码 0 的含义 |
|---|---|---|
| `cluster status` | 只读已提交配置：`conf_index`/`committed_conf_index`/`voters`/`learners`/`drift` | 读取成功（不代表集群健康） |
| `cluster add-learner <node>` | 入队：把节点加入 learner 集（只接收复制与快照，不计 quorum） | **只表示已入队** |
| `cluster promote <node>` | 入队：把 learner 升为投票成员 | **只表示已入队** |
| `cluster remove <node>` | 入队：从投票集或 learner 集移除节点 | **只表示已入队** |
| `cluster set --voters ... --learners ...` | 入队一个完整目标集合（底层入口） | **只表示已入队** |

三条单步命令按**当前已提交配置**算出目标集合，再写入本节点 `admin_queue`；节点启动后由
Leader 经 Raft 提交。入队成功不等于已生效：必须启动节点让消费器提交，再停机用
`cluster status` 复查 `voters`/`learners` 与更大的 `conf_index`。一次完整往返：

```bash
# 1) 停机入队（退出码 0 = 已入队，不代表已生效）
sp-admin cluster add-learner node-3 --storage-root /var/lib/storage-platform
#    已入队（status=QUEUED，admin_op_id=<32hex>）；服务启动后由 Leader 经 Raft 提交，入队成功不等于已生效。
# 2) 启动节点并等待 /health/ready 200（就绪门控要求队列已清空），然后再次停机
# 3) 复查
sp-admin cluster status --storage-root /var/lib/storage-platform
#    source=conf conf_index=1 committed_conf_index=1 drift=False
#    voters: node-1,node-2
#    learners: node-3
```

**一次只能有一条未完成变更。** Raft 单步变更不允许两条在途配置条目；入口侧也拒绝在本节点
队列还有 `pending`/`applied`/`failed`/`blocked` 的成员变更时再次入队（退出码 2）——后一条
命令按**旧**已提交配置算出的绝对集合会覆盖前一条。失败/阻塞条目先用 `queue inspect` 查看、
`queue ack-failure --seq N` 处置，然后重新入队。

**加入流程：learner → 追平 → promote。** 先 `add-learner`：节点只接收复制与快照，不参与
投票、不改变多数派；等它追平后再 `promote`。learner 必须有可达的节点 RPC 端点
（`CLUSTER_NODE_ENDPOINTS`），否则永远追不上日志。

`promote` 已入队但 Leader 观测到 `matchIndex < committed_conf_index` 时，
`membership_learner_not_caught_up` 是尚未追加配置日志的可重试等待：原条目保留为 pending，
自动退避重试，不越过它执行后续条目，readiness 继续不就绪；追平后才追加升票配置。
learner 的日志/快照复制与能力查询不依赖 `/health/ready`，纯 learner 本身也不应返回就绪。
旧实现若已将该错误持久化为 blocked，升级不会自动撤销原诊断；须停机核对
`queue inspect`，以 `queue ack-failure` 归档旧条目，再用新的 `admin_op_id` 重新入队。
确认处置只归档失败，不证明升票成功；最终仍须核对已提交成员配置。

**提交侧核对保留在目标投票集中的现任 voter 是否已上报 cv≥4。** 最高已应用水位达到 5
后，还要求全部目标 voter/learner 当前可达，并上报不低于该水位的能力。保留在目标集中的
离线成员会使原请求继续 pending，readiness 不就绪；本次移出的离线成员不再需要上报，
但提交仍须满足原配置多数派，不能绕过 quorum。promote 还须目标 learner 连接并追平，
尚未追平时只保留队列等待，不提前把它加入投票集。

未知/曾上线后离线候选、离线 learner 升票、四 voter quorum 与离线移除的本机回归入口
见[候选可达性与升票边界](backend-regression-tests.md#候选可达性与升票边界2026-10-24)。
该专项同时记录历史配置批量追平修复及未覆盖的崩溃持久化窗口。

**移除后的节点被拒（终态）。** 配置条目提交后，被移除的投票节点立即退位、不再竞选；其写请求
返回 **503 `node_not_member`**（正文固定，见 `docs/api.md`「被移除节点（503 node_not_member）」），
`/health/ready` 不就绪，`/health/live` 仍 **200**。客户端不得重试该答复；恢复只能以新身份重新
加入。

**成员变更与 Placement 迁移分别触发。** 成员变更只改已提交的 voters/learners；首次迁移前
Placement 仍从配置节点派生，之后使用持久节点集合与 ChunkRecord。工作区新增的手动迁移
见下文「手动 Placement 迁移与修复任务」，尚未验证。因此**不得把 add-learner/promote
当作扩容、把 remove 当作缩容完成**；也不要只改 `CLUSTER_NODES` 期待副本迁移。

**不可原地降级。** 没有 voter → learner 的子命令：`add-learner` 对已是投票成员的节点直接
拒绝（退出码 2）。确实需要降级时只能 `remove` 后重新 `add-learner`；`remove` 也拒绝移除
**最后一个投票成员**（会让集群失去 quorum，退出码 2）。

**`CLUSTER_NODES` 只用于首次播种与诊断。** 首次启动把 `CLUSTER_NODES` 播种进
`raft/conf_state`（`conf_index=0`），之后成员以已提交 conf 为准。完成成员变更后环境变量与
conf 通常不再一致：`inspect-state` 把这种漂移记为异常（`membership` 分项 abnormal、退出码 2），
`cluster status` 显示 `drift=True` 并仍能读出配置（只读查询放行退出码 2，退出码 1「检测未完成」
仍失败）。投票始终以 conf 为准，但建议变更后同步更新各节点的 `CLUSTER_NODES` 与
`CLUSTER_NODE_ENDPOINTS`，避免持续告警。

**节点间上报字段（proto 只增字段、不改号）。** `MembershipResponse` 新增 `conf_index`、
`committed_conf_index`、`voters`、`learners`；旧 `nodes`/`leader_id` 语义不变。新增字段只描述
**已提交**配置；未启用（节点没有成员配置视图）时分别保持 0 与空列表，不用 `CLUSTER_NODES`
配置表冒充已提交配置。旧二进制不填这些字段，接收方按 proto3 默认值（0/空）处理。
`cluster status` 走离线 `inspect-state` 而非 RPC，两处都只描述已提交配置。

**仍未验证。** A1/A2/A8/A9（变更中 Leader 崩溃、提交后 step-down、三节点变更 smoke 与跨机
演练）尚未演练；本节的回环证据不得外推为「生产可用的节点替换」。

## Raft 初始设种模式（RAFT_SEED_MODE）

Raft 的首个成员配置由启动期播种决定；之后一律以**磁盘上已持久化的配置**为准。
`RAFT_SEED_MODE` 是外部显式声明的设种策略，只有两个有效值：

| 取值 | 使用条件 |
|---|---|
| 未设置 / 空白 | **单节点**首次初始化可用；**全新的多节点集群 fail closed**（启动期拒绝），必须显式选择下面的模式 |
| `bootstrap` | 仅在**真正首次组建**已规划的多节点集群时临时设置；初始化完成后必须从该节点环境文件中移除 |
| `join-learner` | 新节点用**全新空 Raft 数据目录**加入既有集群（见下） |

其它任何非空取值在启动期被拒绝，不会静默降级。

**`bootstrap` 只用于首次组建。** 组成完成后各节点已持有持久化的成员配置；此时即使环境里还留着
`bootstrap` 也不会重新播种（播种对已播种库是空操作），但不要依赖这一点：初始化后请移除该变量，
避免后续以空白环境误判"可以重新组建"。

**`join-learner` 用于把新节点接入既有集群。** 要求：

- 本节点使用**全新的空 Raft 数据目录**（不能用旧数据目录"假装"新成员）。
- `CLUSTER_NODES` 填**当前 voter 的 ID 集合，加上本新节点自身**；并为每个 ID 配好
  `CLUSTER_NODE_ENDPOINTS`（含新节点自己的端点），否则新节点追不上日志。
- 启动时 Raft 把**其余 ID 播种为 voter、把自身播种为 learner**。这只是"以 learner 身份连上"，
  正式成员资格仍须用上面的成员变更运维补齐（`add-learner` 幂等，`promote` 在追平后才生效）。

**已播种节点重启是权威的。** 重启时沿用原 `NODE_ID` 与原数据目录；成员配置从磁盘恢复，
不会因为环境变量变化而改写集群。**不得**在同一主机上用空白/`bootstrap` 环境"重建"一个已经在
集群里的身份——那会让同一 `NODE_ID` 出现两份互相竞争的状态。

## 节点替换、证书轮换与滚动升级（现状与缺口）

以下逐项区分本机演练与目标环境验收；本机多进程证据不能外推为跨机生产可用：

- **节点替换 / 增删节点**：成员变更已进入 Raft（`raft_conf` 日志条目，W3/W4/W5），运维入口与
  约束见上面「成员变更运维」：`sp-admin cluster status/add-learner/promote/remove/set` 在停机时把
  变更写入本节点 `admin_queue`，节点启动后由 Leader 经 Raft 提交；入队成功不等于已生效，重启后
  用 `sp-admin cluster status` 复查（`conf_index`/`committed_conf_index`/`voters`/`learners`）。
  **成员变更不会自动迁移副本**：工作区新增手动 epoch/逐块迁移/退休，须单独触发，
  见下文未验证操作清单；因此**不得把成员变更当作扩容/缩容完成**。A1/A2/A8/A9（变更中 Leader 故障、
  被移除节点拒服务、三节点变更 smoke）尚未演练，节点替换流程仍未验证。
  未初始化Placement时修改配置节点集合仍会改变Rendezvous派生结果，必须保持旧集合直至
  手动迁移初始化完成，不能用配置变更代替迁移。**历史做法（仅作记录，不是当前推荐）**：以相同
  `node_id`、空数据目录重建故障节点，在代码路径上依赖 Raft 追日志/
  快照安装与修复巡检拉回块，已按 `scripts/rebuild_empty_node_drill.py` 实测三场景（记录见
  `scripts/rebuild_empty_node_drill.record.md`，提交 `1118cf9`，合并 `5f4aae7`；仍属回环环境证据，
  跨机与跨数据规模未验证）。该同 ID 重建只说明历史演练，不覆盖当前"以新身份替换"场景
  （见「P5 已批准：以新身份替换节点」）；P5 只有本机回环门禁证据，未做生产上线。已应用的项目/令牌/用户随 Raft 日志及快照恢复，
  不在重建节点重跑业务引导；故障节点尚未提交的本地管理队列不属于复制快照，需单独核查。
- **证书轮换**：节点证书、私钥与 CA 文件在建立 gRPC 监听/通道时读取，代码中没有热加载逻辑，
  需逐台重启才生效。本机已用 `scripts/rotate_node_certificates_drill.py` 验证同 CA 换证、
  双 CA 信任窗口、新 CA 证书切换、最后删除旧 CA，详见下节；跨机、真实部署账号/权限、
  证书过期及重启瞬间的连续请求成功率仍未验收。
- **滚动升级**：2026-10-24 已以真实历史原型 `v0.0.0-dev` cv=5 和当前未提交工作区 cv=7 做
  三投票节点回环 h2c 演练，覆盖基础上传、逐节点升级、Leader 替换、启动中断恢复、功能门控、
  启用前单节点回退、旧版重放 fail-stop 与整集群冷备恢复，见[专项记录](backend-regression-tests.md#真实历史二进制滚动升级2026-10-24)。
  停机阶段的基础上传实际执行；cv≥5 的发布/迁移/质检命令仍要求全部 voter/learner 上报能力，
  不得外推为全业务无停顿。后续已补同一真实版本组合的节点 RPC mTLS 演练，使用独立测试 CA、
  节点身份绑定及六类拒绝控制，包含 learner 准入与旧冷备恢复，见[mTLS 专项](backend-regression-tests.md#节点-mtls-混合版本升级2026-10-24)。
  业务 HTTP 仍为回环明文；稳定版组合、跨机、证书轮换叠加升级、快照格式互通和完整业务兼容仍**未验证**。
  后续以第四真实 cv=5 候选验证 cv=7 水位的 learner 准入：配置与索引保持不变，原请求 pending；
  同一候选升级为 cv=7 后原请求接纳，重启仍为 learner，再正式移除。见[准入专项](backend-regression-tests.md#旧版本-learner-准入2026-10-24)。
  **装配前置条件**：当前演练在首笔上传和升级前冷备之前，连续观察全部节点至少支持 cv=3，
  通过管理员会话与固定 `Idempotency-Key` 调用
  `POST /v1/admin/features/resumable-upload-assembly`，再逐节点查询 `GET /v1/admin/features`
  确认 `resumable_upload_assembly.enabled` 为布尔 `true`。重启、升级与旧冷备恢复后都复核该标记。
  这改变了演练协议前提，不代表未启用功能的旧集群已自动修复。旧协议会话的
  `begin_assemble` 不带 epoch/租约，装配请求中断后 complete 可持续返回 409；无复制边界时
  不得自动抢占旧装配者。仅在所有成员确实支持相关命令并评估现存会话后显式启用；
  缺可证明时间字段的旧会话仍需迁移，不能靠延长重试期限恢复。两个历史失败现场的副本
  已验证启用后恢复同一 Blob、三份物理副本及重启持久性，详见
  [装配中断专项](backend-regression-tests.md#混合版本装配中断与续租分类2026-10-24)。
  当前新构建的连续写入完整验收仍在换主/升票窗口收到版本能力门控拒绝；末轮 mTLS
  虽通过主升级及旧候选阶段，仍不能标记为全流程通过。上述前置条件不等于可用性保证。
  已知的一处具体不兼容：标注提交命令在 H1 修复后新增了 `created_at` / `submission_id` /
  `max_manifest_entries` 三个字段（这三个值原本由 apply 内的本机时钟与随机数产生，因此老节点之间
  本就可能分叉）。对“已入日志、尚未 apply 即崩溃”的**旧格式在途条目**，现在的 apply 会按可推导的
  确定性值补齐（`created_at` 取命令的 `published_at`；`submission_id` 由 项目/包/episode/基准发布
  版本/标注 Blob 摘要 的 SHA-256 前 32 位派生；缺条目上限时不做容量判定），所以新版本节点之间
  不会再因缺字段而各写各的。但**混合版本**下老节点仍按自己的时钟/随机数落盘（与 H1 缺陷同源），
  本次基础上传演练不覆盖上述标注提交语义，发布前仍须专门验证。

缺口登记在 store-design §11。

### P5 已批准：以**新身份**替换节点（步骤；已过独立门禁，仅本机证据）

以下是设计上批准的换人流程：旧节点以**新 ID + 新证书**替换，而不是同 ID 原地重建。
本仓库已在**本机回环**环境跑通 C++ 与 Python 两段门禁（证据见本节末尾），但**没有**任何生产
上线或真实多机执行，下列步骤仍是操作约定。

1. **先退役旧实例。** 停止旧节点进程；它不再持有实例锁，也不再参与复制。旧节点的数据目录、
   证书与私钥按生产 CA 政策**保护留存**（取证/回归），不要覆盖。
2. **保证现存集群健康。** 替换前确认既有多数派在位且已提交：剩余节点能选出 Leader，
   `sp-admin cluster status` 的 `voters`/`committed_conf_index` 与你预期一致。
3. **移除旧节点。** 停机入队 `sp-admin cluster remove <OLD>` 并在**同一停机窗口**提交：
   从 voter 与 learner **两个**集合中移除旧 ID，同时按正常变更更新 Placement、节点端点与
   运维配置。**副本迁移与数据可用性必须在第 1 步停止旧进程之前就确认完成**——旧进程一旦
   停止就不再可达，任何"等它停下后再靠它拉回分片"的想法都不成立；若迁移/修复尚未完成，
   应先保持旧实例运行并完成迁移，再回到第 1 步。
   **同一时刻只能有一条在途成员变更**；新旧步骤不能并行入队。
4. **准备新节点。** 生成**新 `NODE_ID`** 与**新证书/私钥**（不得复用旧节点证书）。以
   `RAFT_SEED_MODE=join-learner` 和空 Raft 数据目录启动，此时它**非服务**：
   readiness 不就绪，也不计 quorum。
5. **加为 learner。** 用**当前**配置执行 `sp-admin cluster add-learner <NEW>`，启动消费器提交，
   再停机用 `sp-admin cluster status` **确认已提交**的 learners 里出现新 ID。
6. **追平。** learner 经 AppendEntries 从 Leader 拉日志；落后过多时由 Leader 发送**权威快照**。
   注意：这个 snapshot 以 Leader 当时的已提交状态为准，**可能暂时不包含新成员自己**——
   不得据此在本地"补写"成员配置，也不得手工合成已提交成员资格。追平后新节点
   `matchIndex` 应追到 `committed_conf_index`。
7. **确认 learner 仍非 voter，且不就绪。** 纯 learner 不应返回 `/health/ready` 200；
   它是成员但**不投票**。
8. **专用提升入口。** 用当前配置执行替换式提升：

   ```bash
   # 停机入队；退出码 0 = 已入队，不代表已生效。
   # Python CLI 只接收 --retired 与 --target，自己从当前已提交配置推导 expected conf index
   # 与目标 voters/learners；--json 输出机器可读回执。
   sp-admin cluster promote-replacement --retired <OLD> --target <NEW> [--json]
   ```

   （原生二进制另有 `bootstrap-cluster-promote-replacement --retired … --target …
   --expected-conf-index <uint64> --voters <csv> [--learners <csv>] [--json]`，
   需调用方自带期望索引与绝对目标集合；走 Python CLI 时**不必**再单独调用原生命令。）

   该命令写入专用队列 op `cluster_promote_replacement`；**旧二进制不认识它**，
   混跑/回退时旧消费者可能对未知 op fail-stop（见下方注意）。

9. **只允许"同多数派阈值"的替换。** 例如 3→2 先把旧节点 `remove`（剩 2 个 voter 仍满足 3 节点
   多数派门槛 2），再在 2→3 时把新节点 `promote`——每一步都不能让存活 voter 低于当前多数派阈值。
   **普通 `promote` 不能替代这条流程的守卫**：它只改 voter 集合，不带 retired/expected 约束，
   用它绕过等于放弃替换前的一致性前提。
10. **收尾。** 确认成员配置已提交并应用到所有节点、`/health/ready` 正常、副本数恢复；
    随后由运维按生产 CA 政策**移除/吊销旧证书与私钥**（旧私钥必须失效，不能继续可用）。

#### 本节点何时具备投票资格

本节点必须同时是**已生效（active）与已提交（committed）**配置中的 voter，才能授票或竞选，
并满足就绪检查的投票资格条件。普通成员变更也受此限制，不只是替换流程。

**只有专用替换入口会因晋升提高多数派门槛而拒绝请求**。普通 CLI 仍可提出扩容。Raft 仍按
已生效配置的投票成员总数 `N` 计算门槛 `floor(N/2) + 1`，不会因节点离线而降低门槛。普通扩容
期间的换主与故障切换未验证，不能从本机回环结果外推。

#### 证据（仅本机回环，非生产上线/非多机）

- C++：`/tmp/opencode/p5-cpp-20261120T022348Z/` 五个套件通过（storage **380**、core **467**、
  snapshot **149**、admin **253**、command **247**）；`/tmp/opencode/p5-membership-20261120T023222Z/`
  的成员套件 **207/207**，此次仅修正测试夹具；服务器和其余五个测试二进制均未改动。
- Python：`/tmp/opencode/p5-py-20261120T024309Z/` **71/71**、**零跳过**，服务端 SHA
  `3e0f8cfcf51e5147b6e2b9db4d9e9ac30f30007c5dbb8289a9e2921d262dc6ad`；raw 第 78–81 行记录
  本机回环上的"移除旧成员 → 新 learner → 专用 2→3 提升"，以及空白模式被 auto 拒绝。
- **独立门禁的结论是"本机范围内的验收"**：它只覆盖上述本机回环路径，**不构成**生产上线依据，
  也不替代跨机验收。

#### 未验证项（不得据此宣称通过）

**激活后的 cv≥5 替换**（真实多方能力门控下的替换）、**多主机/mTLS/证书生命周期**、**Leader 在
提升尚未提交时丢失**、以及**普通 pending 的 readiness/voter 转换**均**未验证**。
因此**不保证**故障切换行为，也**不构成**任何认证/合规结论。

#### 通用注意（离线队列/重启共用）

- 停某节点做离线入队或重启前，必须确认**剩余节点的多数派仍可用**；否则停机期间无法提交配置
  或升级，队列会一直 pending。
- **保护旧实例与其凭据**：替换完成前不要把旧数据目录/证书交给新节点，也不要在旧节点上
  用新 ID 启动。
- **原盘同 ID 重启**是唯一允许的"同 ID"用法：停机后仍用**原 `NODE_ID` + 原数据目录**重启已存在
  的实例。P5 流程**不允许**同 ID 空目录重建；要回来只能走新身份。
- **混跑/回退不支持**：新 P5 队列 op（如 `cluster_promote_replacement`）只有新二进制认识；
  旧二进制消费到未知 op 可能 fail-stop 而不是静默成功。部署前先停服务再入队，由新二进制消费。
  该行为**尚未验证**，不得假定旧消费者会安全忽略。

**未验证项（如实）：** 上述端到端替换尚未在真实多机执行；专用本地流程（脚本/演练）有自身的
配置与资格前置条件，不能由此外推"任何主机都能安全生成全新 ID"或"证书吊销已自动完成"。
证书吊销仍须按生产 CA 政策人工执行。

### 节点证书轮换：本机演练流程与证据（2026-10-22）

`scripts/rotate_node_certificates_drill.py` 在全新临时根生成两套 CA 和三节点证书，
不读取或替换部署证书。证书 SAN 包含本节点 ID 与回环服务地址，身份绑定保持 `enforce`。
通过的顺序为：

1. 同一 CA 重新签发节点证书，逐台停止、替换证书与私钥、重启并验证。
2. 所有节点先逐台安装“旧 CA + 新 CA”信任包并重启；全部完成后才切换叶证书。
3. 逐台换为新 CA 签发的节点证书；混合叶证书阶段仍保留双 CA 信任。
4. 所有节点均已换证并验证后，再逐台只保留新 CA、重启并验证。

每次只重启一个节点，完成一步后再进入下一步。每步都写入新的独立对象，核对三份物理
块及 SHA，并从每个节点读回所有历史对象；读回的瞬时 503 最多等待 30 秒恢复，其它错误
或内容不一致直接失败。额外把一个 Follower 换回旧 CA 证书：健康多数派
仍完成写入，发往旧证书节点的失败计数增加且该节点不落新块；换回新证书后修复补齐三份。
证据：永久回归 `test_cluster_certificate_rotation.py` **1 passed、0 skipped**，14 个验证阶段。

```bash
SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
python3 scripts/rotate_node_certificates_drill.py --out /tmp/sp-cert-rotation.json
```

该流程已验证的是单机回环、每步完成后的读写和副本完整性，不是重启瞬间零错误承诺；
不包含 CA 私钥托管、证书吊销、过期场景、目标主机权限和跨机网络故障验收。

## cv=6 发布协议的升级与回滚

`publish_version_v3` 将派生 Blob 的授权依据改为实际已发布输入版本的清单，支持多代 carry；
历史 `publish_version` / `publish_version_v2` 的重放裁决保持原样。HTTP 路径和请求体不变。

1. 升级前保存整集群停机冷备份。先升级全体 voter 和 learner，确认均上报 cv≥6，再恢复发布；
   新版本的发布请求在混跑窗口返回 `cluster_version_too_old`，不会偷偷退回旧授权规则。
2. 新命令应用后，`sp_commands_max_version` 水位达到 6，并随快照持久化；后续成员准入也按
   该实际水位校验目标 voter/learner，不能重新纳入仅支持 cv=5 的节点。
   新增候选节点须先启动节点 RPC，供现任 Leader 查询能力；此时不要求候选节点已经 ready。
   若候选节点离线或尚未上报，管理操作保留等待；不要只启动旧节点并等待 add-learner 生效后
   才启动候选节点。候选节点没有因此提前获得投票资格，仍须经配置提交、learner 追平与 promote。
3. 水位到 6 后禁止只回退二进制。需要回滚时，停机并恢复升级前的整集群冷备份。
   Placement/repair 自身的命令仍固定 cv=5，不因最高支持版本上升而改变历史命令最低版本。

本轮验证包含新旧发布命令的不同裁决、三代 carry、未授权输入拒绝及版本门控回归；
另有真实原型 cv=5 → cv=7 的本机基础上传升级演练，见[专项记录](backend-regression-tests.md#真实历史二进制滚动升级2026-10-24)；
后续已补 cv=7 水位下旧候选 learner 准入的真实正反对照，见[准入专项](backend-regression-tests.md#旧版本-learner-准入2026-10-24)；
混跑期间发布、cv=6 水位的独立准入边界与跨机仍未验收。冷备回滚仅恢复备份时点内容，不含之后的确认写入。

演练脚本 `scripts/failover_rto_drill.py` 的上传重试每次都查询实际会话：COMPLETE 直接复用结果，
OPEN 核对并跳过已有分片（长度与 SHA-256），ASSEMBLING 只重试完成。创建接口返回的幂等缓存
不代表当前状态，不能据此向已完成会话重发分片。真实服务回归覆盖分片与完成响应丢失后重试。

## 快照格式 v2 的升级与检测（评审 P0-1）

已提交日志由独立 apply worker 顺序施加。状态机和 lastApplied 已落盘但尚未发布时，
追加入口让出 Raft 锁；每条仍立即发布结果，全局广播在批次末尾合并，
有提案排队时也在每 4 条发布边界唤醒，以便下一批复制与剩余施加重叠。
已排队命令按最多 4 条/1 MiB 合并同步追加，在途新日志窗口仍为 8 条，不等待凑批。
本地容量等待与本条施加共用固定 1000 ms 期限，不能误用实际复制的 500 ms 窗口，
也不在后续阶段重开期限。`sp_raft_propose_failed_total` 的 `reason=admission_timeout`
表示本地或活跃投票副本的施加容量未及时释放；对应 `engine.raft_propose_timeout` 的 `phase=admission`
保留批次大小、日志/提交/施加水位及等待时间。它不等同于已经发起复制后多数派超时，
仍计入失败，不能直接作为合格背压豁免。
`engine.raft_propose_timeout`（`phase=apply`）中的 `apply_completed_index` 用于区分尚未落盘
与已落盘待发布，结合 `site=apply_publish` 的锁等待诊断。复制发送者保留每 peer
最大入队序号，拒绝锁外迟到的旧作业，并在瞬时 RPC 失败后按当前参数重新派发；
冲突回退或成功 ACK 使 nextIndex 实际变化、且尾部尚未追平时，主动继续下一批，
不依赖 ticker 或新客户端写入触发。该已确认进度可以绕过 20ms 重复派发节流；
nextIndex 不变的拒绝不会忙重试。sp_raft_replication_catchup_dispatch_total
记录这种续传派发次数。提交与 RPC 超时未放宽。具体语义见 store-design §9.3。
施加反馈提供额外软容量：已追上且持续前进的投票副本最多保留16条未施加日志，
500ms不前进则释放背压；learner、追赶副本和未声明能力的旧节点不约束入口，不改变多数派规则。
`engine.raft_peer_apply_admission_slow` 在每批等待≥50ms时最多记录一次，包含双方水位、
批次大小、窗口、发布状态和等待耗时；`engine.raft_peer_apply_capacity_expired` 记录 peer、
进度停留时间和释放动作。结合 `sp_raft_peer_apply_capacity_blocked_checks_total`、
`sp_raft_peer_apply_capacity_expired_total`、`sp_raft_peer_apply_capacity_activations_total`
区分持续容量约束与降级释放。`engine.raft_replication_stale_reply` 记录被拒绝的低任期应答及派发序号；
它不推进 matchIndex、容量反馈或读取确认。日志不包含命令正文。

当前任期的排队作业已有有效前缀并覆盖全部剩余尾部时直接复用，
sp_raft_replication_catchup_coalesced_total 记录复用次数；冲突回退后前缀
过高或仅覆盖前一批的作业不能代替主动续传。

生产 v2 导出与 v3 共用两阶段 MVCC 视图：Raft 锁内只捕获一致性边界与视图，
锁外生成 JSON/注入成员配置，重新取锁后验证未被更新的安装或发布取代，再持久化
正文、边界与日志压缩。发送格式仍遵循原有协商，不要求为规避长锁而强行开启 v3。
全量 c64 长跑曾观测到旧锁内 JSON 导出导致心跳受阻、任期变化及 503；旧结果拒收，
修复后的长跑与 Chaos 验收以 [现有检查实跑证据](../scripts/existing_checks_evidence.md) 为准。

v2 正文仍与 Raft 小键存放在同一 RocksDB 库；SST 写入时将大值单独分块，避免一次
小日志点读连带加载整份 MB 级快照。此调整只改变标准 SST 数据块的划分，不新增 CF、
不改变快照格式。日志末索引在打开库时重建，追加/截断/快照 sync 批次成功后才更新
缓存；压缩区和末条之后的确定空区不查库，启动也不扫描已压缩的历史条目。
快照压缩以 RocksDB 标准范围墓碑与正文/描述符、边界及配置索引同批 sync，
避免持 Raft 锁读取每条待删日志。正常压缩保留边界后缀，安装冲突时整段后缀仍丢弃；
范围只覆盖 log/ 键，不触碰管理队列或快照元数据，重开后的原子性判据不变。

元数据快照的键值自 v2 起一律 base64 编码（`format:2`）。旧格式（无 `format` 字段）把
RocksDB 原始键直接当作 JSON 对象的键，而键里含大端整数——版本号 ≥128、标注 episode/review
序号 ≥128、单对象 ≥32 GiB（第 128 个块起）时出现非 UTF-8 字节，被替换成 U+FFFD：
两个键可能撞成同一个（恢复时重复键 → 节点拒绝启动），不撞的键被写错（版本/episode/块引用
静默丢失）。而安装标记的 sha256 是对已损坏的 JSON 算的，**校验发现不了**。

**升级前先只读检测**（停机后执行，也可对数据目录的冷备份执行）：

```bash
STORAGE_ROOT=/var/lib/storage-platform ./storage-server inspect-state
```

输出两行 JSON：`meta_state`（各键族计数、`bad_suffix_total`、`keys_with_ufffd_total`）与
`raft_log`（`snapshot_index`/`commit_index`/`last_index`/`install_pending`）。只读，不写任何键。

`meta_state.status` 有三种取值：`healthy`、`abnormal`（发现坏键/坏值）与
**`not_completed`**（扫描未完成：RocksDB 迭代器读失败或内部一致性检查未能跑完）。
`not_completed` 时报告额外带 `scan_failed_families` 与 `error`，**不得**按 "A 情况全为 0"
升级——此时 `M`/计数都只是已读到的部分值；先修磁盘/重跑检测。同类约定：`audit-manifests`
在扫描未完成时输出 `overall.status=incomplete` 且退出码为 1（不是 `complete`）。

**判定与处置**（`bad_suffix_total` 记作 M）：

| 情况 | 条件 | 处置 |
|---|---|---|
| A | 所有节点检测全为 0 | 直接升级二进制。旧格式快照按代码策略自动接受，下一次快照自然转 v2 |
| B | 有节点快照损坏但**所有节点 M = 0** | 升级后用 `rebuild-snapshot` 从本节点**完好的 MetaState** 在 `lastApplied` 处重新导出 v2 快照再启动（合并 `be58617`）；含 U+FFFD 的旧快照会被拒绝启动，不能只重启了事 |
| C | 部分节点 M > 0，健康节点仍构成多数派 | 健康节点先按情况 B 处理并启动、选出 Leader。被污染节点**不再**沿用"以相同 `node_id` 清空后重新加入"作为当前做法：那只是上面的**历史**演练口径（`scripts/rebuild_empty_node_drill.py`，回环三节点、同 ID 空目录），**不**覆盖当前故障场景，也不保证安全。当前批准方向是**以新身份替换**（新 `NODE_ID` + 新证书：先 `remove`、再以 `RAFT_SEED_MODE=join-learner` 加入并 promote，见「P5 已批准：以新身份替换节点」）。该流程目前只有**本机回环**门禁证据（非生产上线、非多机），**不**证明本故障场景已被验证 |
| D | C 的前提不满足 | 优先用停机冷备份按情况 B 处理；无备份时用 `repair-snapshot` 从容忍重复键的解析结果重建 4 个键族的数值键（差异报告 + **默认 dry-run**，合并 `c580088`），**残余风险须业务方确认后才启用** |

**修复版本上线前**：受影响的集群**不要重启任何节点**（每次重启要么拒启，要么把 MetaState
污染成含错误键的内容，后者不可逆）；必须停机时先冷备份整个 `STORAGE_ROOT`。

**不可降级**：快照格式 v2 与后续的键空间迁移不可回退，回滚需要恢复备份。

## 项目记录键空间迁移（评审 §5.1）

项目记录此前与数据包元数据共用 `package/<seg(project_id)>/meta` 键（值
`{"project_id":…,"project_name":…}`，无 `package_id`）。包写路径会用 `packageToJson`
覆盖该键，导致项目名丢失。自本版本起项目记录改存独立键 `project/<seg(project_id)>`，
引擎启动时（Raft 快照恢复 + 日志重放**之后**、对外服务**之前**）自动把存量旧键迁移到
新键，全部记录放进同一个 WriteBatch（要么全搬完、要么一条不动）。迁移是启动时的**本地**
动作，不经 Raft（旧的未知 op 会被旧二进制静默吞掉，造成确定性分叉）。

**升级检查清单**（停机执行）：

```bash
# 1) 迁移前记录项目记录数（meta_state.legacy_project_records）与快照状态。
STORAGE_ROOT=/var/lib/storage-platform ./storage-server inspect-state

# 2)（可选）先看将迁移的清单、不写任何键：
STORAGE_ROOT=/var/lib/storage-platform ./storage-server migrate-state --dry-run

# 3) 升级二进制并启动服务：启动迁移自动执行，日志出现 engine.keyspace_migrated。

# 4) 停机核对：legacy_project_records 应归零，meta_keys.project.keys 与步骤 1 的项目数一致。
STORAGE_ROOT=/var/lib/storage-platform ./storage-server inspect-state
STORAGE_ROOT=/var/lib/storage-platform ./storage-server bootstrap-list-projects
```

也可在停机时用 `storage-server migrate-state` 显式迁移（与启动迁移等价、幂等；第二遍
扫描为空、零写入）。三节点集群须在**同一停机窗口内逐台**完成。

**不可降级（重要）**：迁移删除旧键后，**旧二进制读不到项目记录**——
`bootstrap-list-projects` 输出为空、`bootstrap-issue-token` / `bootstrap-user` 报"项目不存在"。
运行时鉴权与会话不读项目记录，不受影响。**回滚 = 恢复升级前的冷备份**；执行前务必先对
整个 `STORAGE_ROOT` 做冷备份。

**过渡期双读**：读取路径新键优先，旧键回退（仅当值仍是项目记录：含 `project_name`
且无 `package_id`）。因此运行中安装旧快照把旧键带回来的节点仍能正确读取，直到下次重启
迁移收敛。

## 运行期维护行为（2026-10-19）

- 文件式快照安装在 staging、描述符落盘、恢复收尾三个边界都必须有可验证的根保护；保护失败
  返回失败并保留可重试状态，不能继续发布未受保护的描述符。无 `SnapshotFileRegistry` 的嵌入式
  测试模式不提供回收能力，按“无设施”处理。
- 装配恢复由独立线程运行，服务停止时先 join；需要等待确定性结果的运维/验收入口必须显式等待
  该线程完成，不能依赖维护循环恰好执行。
- Blob 引用索引在所有版本键变更和快照恢复后失效。GC 列举包版本遇到 RocksDB 读取错误时
  fail-closed：返回数据库不可用或跳过本轮，绝不能以部分列表继续删除。
- 幂等冲突不会覆盖 `admin_audit/<admin_op_id>`，每个冲突另写
  `admin_audit_conflict/<admin_op_id>/<request_fingerprint>`，便于审计和排障。

## 变更记录

| 日期 | 内容 |
|---|---|
| 2026-10-20 | 新增“训练交付导出（sp-admin export-training）”：停机只读、确定性输出、payload-index/checksums 判据与暂存目录契约；同步修正 sp-admin 子命令清单（七组 + backup/restore/export-training）。 |
| 2026-10-16 | 口径修订复核（文档纠偏）：门控缺陷"投票成员永久缺席阻塞队列"改记为已关闭（`4589611`）；空目录重建流程改记为已按脚本演练（`5f4aae7`）；P0-1 情况 B/C/D 的处置补上已交付工具（`rebuild-snapshot` / `repair-snapshot`）；同步补登记 store-design 变更记录 v2.15–v2.23。本次只改文档，未重新运行测试。 |
| 2026-10-15 | 统一离线单节点入队/Raft 生效、在线管理员接口及 v2/v3 快照；区分入队与业务结果，保留队列门控及升级验证缺口。本次未重新运行测试。 |
| 2026-10-13 | 新增"项目记录键空间迁移"（评审 §5.1）：`project/<seg>` 独立键、启动自动迁移、`migrate-state` 与 `inspect-state` 检查清单、不可降级与冷备份约束。 |
| 2026-10-12 | 新增"快照格式 v2 的升级与检测"：`inspect-state` 只读检测、A–D 四种情况判定表、修复前的停机/冷备份约束与不可降级说明（评审 P0-1）。 |
| 2026-10-08 | 评审修订：§1/§2 补引导前置条件、重复执行语义、一致性校验与 `bootstrap-token` 命令行警示，示例加入节点证书变量并纠正“明文”描述；§1.1 补账号停用/会话撤销与逐台执行约束；§3 补反代细节；§4 补选举超时与两种 503；§5 环境变量默认值与范围对齐代码；§9 修正 trash/空间检查/内存估算；新增“容量与回收”“巡检与修复”“节点替换、证书轮换与滚动升级（现状与缺口）”。 |


## 手动 Placement 迁移与修复任务

本节对应 store-design v2.58。已有构建与本机三到四节点迁移、正常退休及两个崩溃恢复边界的
回归证据，见本机验证记录。跨机与混合版本 Placement/repair 语义仍未验收；
静态配置的节点 RPC 端点、证书身份和可达性仍须事先配置。

### 升级与回滚

1. 保留升级前的整集群停机冷备份。先升级所有 voter 和 learner；新 cv=5 命令要求全部成员
   报告支持，未知/不可达会拒绝提交。旧 cv≤4 命令保留原门控。
2. 新增 placement_begin/advance/retire_ack/retire_complete、repair_control 与修复 v2
   claim/report。普通业务仍按操作最低 cv 编码。首次新命令应用后禁止旧版原地降级；
   回滚须恢复升级前整集群备份，不能只回退二进制或恢复单节点旧元数据。
   既有最高已应用版本水位随快照保存；达到5后，后续成员目标中的voter/learner均须
   可达并上报cv≥5，未知或旧版不能加入。待加入节点应先启动RPC，准备匹配的端点与身份。
3. 旧 Repair RPC 字段号与方法保留，新字段只增；新节点缺少 supports_resume 时不执行新传输。
   混合版本互通与 descriptor 对账仍待验证。

### 扩容与缩容顺序

所有 sp-admin 命令均需停止**被查询或入队的本节点**；其它节点可保持运行以维持 quorum。
环境沿用该节点 NODE_ID/CLUSTER_ID/STORAGE_ROOT；不要只指向目录却用别的节点身份。
下面的 CSV 为示例节点 ID，运行前应替换为当前真实配置。

```bash
python3 -m sp_admin placement status --json
python3 -m sp_admin placement migrate --base-nodes node-1,node-2,node-3 --nodes node-1,node-2,node-3,node-4 --json
python3 -m sp_admin repair status --json
python3 -m sp_admin repair status --task '<next_cursor>' --json
python3 -m sp_admin repair retry --task '<task_id>' --json
python3 -m sp_admin repair cancel --task '<task_id>' --json
```

扩容先 add-learner → 追平 → promote，确认配置稳定后再入队 placement migrate。
首次必须显式给出原 Placement base-nodes；后续从持久状态读取。目标至少三个 voter，
入队携带 expected_epoch 和 expected_conf_index，执行前成员已变化会拒绝，不能静默
改用另一个拓扑。退出码 0 只表示已入队；启动后经 Raft 生效，查看 queue 的逐项结果。
遇到业务拒绝，ack-failure 只表示处置确认，重做须新 admin_op_id。

状态：RUNNING 暂停块登记（在途上传可能得到可重试失败），每批最多32块，先确认三个
目标 durable，再完整值 CAS 切换权威副本；读继续按 ChunkRecord 选副本。扫描完进入
RETIRING 并恢复新块登记，旧副本凭已 apply 的 epoch/generation 授权移入 trash。
只有 remaining 全部确认、退休任务全空才 COMPLETE；旧节点离线会阻塞退休完成，应修复
连接/节点，不能手工删 RocksDB 授权键冒充成功。trash 仍固定保留七天。

status 的 processed 是已扫描块数；retire_pending_sample 最多200，truncated 为真时只
是样本数。sp_placement_migration_running 在 RUNNING/RETIRING 都为1。状态/游标与退休
授权随快照持久化，Leader 切换后从游标重试；旧值冲突不推进。RUNNING/RETIRING 期间
成员变更被拒绝。缩容先迁移到不含待删节点的至少三节点目标，等 COMPLETE 后再 remove；
仍在 Placement.nodes 的节点不能移出投票集。

本实现持久化节点集合和逐块副本，不物化4096 PG，不自动重平衡，也不提供无写暂停迁移；
待评审 Placement 草案的其它阶段仍未交付。与旧后端的数据迁移是不同功能，后者仍无CLI。

### 自动 Placement（P3，默认关闭）

`PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC=0`（默认）时自动放置完全不启动，手动
`sp-admin placement migrate` 与既有 `REPAIR_BANDWIDTH_BYTES_PER_SEC` 语义不变。

开启后，Leader 只从**全部已提交 voter** 采集容量（Membership 扩展字段，响应方自报
node_id，Leader 用单调时钟给接收时刻盖章；每次采集阶段 ≤5s）。目标集合是已用比例严格
<80% 的 voter（`used=capacity-available`），按节点 ID 升序。主机 CPU 只用于观测：
`sp_host_cpu_busy_ratio` 持续 5 分钟严格高于 70% 发出告警，未知样本不触发；它不参与放置、
限速或拒写。

自动尝试使用 cv44 的 `placement_auto_begin/start/abort`。begin 用命令冻结源节点
（不写本机 CLUSTER_NODES 默认值）并进入 `PLANNING`，暂停所有新块登记（preflight 与
apply 都拒绝 put_chunk/put_chunk_v3）。Leader 先用持久化目标集合完整扫描 committed 块
（安全上限 1,000,000 块；超限/读错误/坏记录/溢出都 abort），再重新采样、要求目标集合
不变并复核 leader term/配置未变；worker 会重写每个目标副本，因此按 `groupForPg` 对每个
目标计入一次块长（缺失=新增，已存在=临时覆盖峰值），不把已记录副本当免费，再校验投影
严格 <80% 且可用/容量 ≥ `MIN_FREE_RATIO`。start 持久化 post-scan 样本摘要；生效带宽必须
>0 且不超过 30% 预算（预算 1–3 的 floor=0 不得启动或变成不限速）。通过后才 RUNNING；
任一失败都回到 prior IDLE/COMPLETE 且活动节点不变。abort 后 `plan_seq` 防止迟到重复 begin
重开同一计划；扫描期间删除只会减少投影。

自动迁移复用既有迁移/退休 worker，但使用独立限速器：换 Leader/重启后以**冻结计划
预算**和**当前 Leader 的** `REPAIR_BANDWIDTH_BYTES_PER_SEC` 重算本地 cap =
floor(预算×30/100)，仅当当前修复上限 >0 时再取较小值；不沿用前任更严格的 repair 派生
值，持久化 effective cap 只作为计划证据。等待令牌按最多一秒额度分段，每段复核运行状态
与当前 Leader 任期，完成后写文件前再复核一次，避免低带宽下停机/换主后继续复制。
COMPLETE/abort 后释放；手动迁移继续使用修复限速器。

abort 的提交版本门控是窄例外：只有**已持久化 CV44 计划且水位>=44** 时，未知能力的已提交
成员可按“此前完整成员集已通过 CV44 门控 + 准入水位”证明支持计票，使多数派能在 peer
离线时清除 PLANNING；显式低版本报告仍拒绝，begin/start 不放宽。

观测：`sp_placement_auto_planning`、`sp_placement_auto_running`、
`sp_placement_auto_effective_bandwidth_bytes_per_sec`、
`sp_placement_auto_begin_total`、`sp_placement_auto_start_total`、
`sp_placement_auto_abort_total`、`sp_placement_auto_scanned_chunks`。成员变更在
PLANNING/RUNNING/RETIRING 仍被拒绝。

### 修复续传与人工处置

任务 ID 为 repair/<chunk>/<generation>/<target_node>，同块两个目标独立。60秒租约，
重领递增 lease_epoch，分段持久化后回报偏移并续租；三次失败为 FAILED，不自动重领。
RUNNING 须租约结束后才接受 retry/cancel；retry 保留检查点并清零失败次数，cancel
隔离旧代回报。status 的 next_cursor 是不透明键，分页可能是空 items 但仍有下一页。

本地检查点在 repair-checkpoints/<sha256(task_id)>/checkpoint.part，失败后保留，
不计入 staging，也不受通用临时清理。完成校验/durable/report 后删检查点文件；
若 SUCCEEDED 已持久化而文件残留，维护在确认任务身份、完成偏移及本地块 SHA 后清理并同步目录。
FAILED/CANCELLED 的遗留检查点暂须停机确认任务后清理，勿删除运行中任务的目录。
修复会暂时占约两倍块长空间，带宽与迁移共用 REPAIR_BANDWIDTH_BYTES_PER_SEC。

指标：sp_repair_tasks_active 为本节点执行中数量，sp_repair_tasks_failed_total 为失败
执行累计数（不是 FAILED 状态任务总数），sp_repair_tasks_duration_seconds 为执行耗时。
完整文件但最终回报丢失时维护补报；同长度坏文件仍由 scrub 隔离后修复。

### 指标新鲜度

/metrics 请求不扫描DB、staging、HTTP临时目录或磁盘水位。后台按
METRICS_REFRESH_SECONDS 采样，首次/失败/超过三倍周期的临时字节显示 NaN；
sp_staging_files_sample_valid=0 时 staging_files 的旧 gauge 不可作为当前事实。
sp_storage_metrics_sample_age_ms=-1 表示没有成功的引擎样本；
sp_temporary_metrics_sample_age_ms=-1 表示HTTP侧尚未采样。采样失败次数由
sp_tmp_bytes_collection_errors_total 记录，sp_temporary_metrics_sample_valid=0表示临时字节未知或过期。
Raft水位刷新与目录采样分开，慢扫描不阻塞它。告警样例新增修复执行失败、迁移游标
30分钟无进展与样本持续无效规则；尚未执行promtool或告警演练。
P99<50ms 与262k pending场景仍需实测；本轮不填写延迟数字。


## cv=7 标注质检与固定交付升级

见[流程契约](annotation-quality-delivery-workflow.md)。先备份，全部 voter/learner 升级到支持命令版本7，
再部署 Web 与配套 Worker。管理员在用户管理页启用新流程（POST /v1/admin/features/quality-workflow）；
首次保存细分项目授权也会写入 cv=7。能力不足时拒绝提交，不回落到旧语义。新语义生效后不能
直接降级，恢复旧二进制须使用升级前完整备份并另行评审数据回退范围。
历史标注通过管理员补检接口逐批纳入（每次100集），历史 REJECT_DATA 先待进一步确认，不直接隔离。

训练页下载 ZIP 解压后可作为 export-training 暂存目录。沿用停机锁和只读 ChunkStore 的导出方式，
在线清单标记 immutable=true；导出保持 snapshot.json、splits.json、instructions.jsonl 原始字节，
不修改已批准成员或摘要，物化的大文件由外层交付 manifest/payload-index 校验。
在线停用阻断后续正式下载，不解除版本保留。已有离线副本/暂存目录无法远程撤回，必须以清单号
通知接收方停用；离线导出没有在线状态核验，运维交付前需核对清单的当前停用状态。

## cv=9 评审整改升级与恢复（2026-11-10）

对应 [cv=9 发布门槛](release-acceptance.md#2026-11-10-评审整改cv9的发布门槛) 与
[定向回归记录](backend-regression-tests.md#2026-11-10-src-评审整改定向回归)。新生产工作流写请求显式使用
命令版本 9；旧日志 cv≤8 保留原执行路径。提交侧要求全部已提交 voter/learner 明确支持 9，
未知、离线未确认成员返回 503 `cluster_version_too_old`，不追加日志。

**健康集群升级**

1. 保存全部节点冷备、成员配置、二进制摘要与已持久化命令版本水位；暂停全部工作流写入口与
   触发相关流转的 Worker 回调，避免旧节点继续写 cv=7。停写窗口写入操作单。
2. 逐节点替换二进制；确认 voter/learner 全部支持 9 后才恢复应用层写入。用合法、可核验的
   工作流命令建立版本 9 水位，核对全部成员跟上该索引与水位，确认旧候选准入被拒绝。
3. 执行五项最小冒烟：配置类型错误返回 422、清单身份保护（同键重发 409/410）、含 `/` 的
   游标完整翻页、审核历史无遗漏、撤回时间与 purge 保留期；检查错误日志、readiness、
   apply 进度与交付摘要。
4. 只读扫描旧清单：缺失撤回时间的清单、身份边界、异常证据/pin 形成处置清单。缺失撤回时间的
   清单由管理员用现有 `snapshot-withdraw` 重新确认停用（按此次命令时间起算完整保留期），
   不从 `created_at` 猜测原停用时间。

**已因错误配置停止的集群（R01）**

1. 停止业务和后台写入，统一停止全部成员，分别冷备原目录及问题日志。
2. 在备份副本上验证精确触发形状与新版恢复路径；不得手改 RocksDB、删除问题日志或跳过任意 index。
3. 全部成员换成完整新版后统一启动；核对问题 index 的确定性拒绝结果、后续 apply、持久化
   最低解释版本 9、readiness 与业务配置。
4. 验证合法配置更新、新写入与完整重启后再恢复流量。无法归类为本次类型错误的故障继续保留
   停机调查。

**回滚边界**

| 状态 | 允许的回滚方式 |
| --- | --- |
| 仅部署 R03/R04（请求解析、审核分页），未改变持久写入语义 | 可换回旧二进制；旧分页及编码缺陷会重新出现 |
| 新二进制已部署，但未施加 cv=9、也未执行旧错误日志恢复 | 校验水位与备份后按既有过程回退；不能只凭“尚未启用功能”判断 |
| 已施加 cv=9，或已按新版解释器恢复旧错误日志 | 禁止直接回退版本 8 二进制；保留新版服务或整集群恢复到激活前一致冷备，并明确恢复点之后的数据损失 |

发布前必须确认：两项 P1 的新增复现已转为永久回归；三项 P2 均通过真实接口验证（R04 证明
完整序列而非只检查单页长度）；旧合法日志重放等价，新语义在全部成员支持前不落日志；
WriteBatch 失败不留半状态，共享 pin 不误释放；普通构建、实际 gRPC 构建与更新后的全量 CTest
通过，跳过项与环境缺口单独列出。
