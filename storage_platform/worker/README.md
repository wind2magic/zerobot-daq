# sp-worker：Linux Conversion Worker

依据设计文档 `docs/superpowers/specs/2026-09-25-client-architecture-design.md`（§3.3、§4.3、§5.2、§7）
实现。独立进程，只通过公开 API 与平台交互，不访问数据库与服务端文件系统。
**与 C++ 后端代码分离**，部署在 Linux 主机并由 systemd 管理（资源限制见 §8）。

## 数据流（§3.3 / §5.2）

1. `POST /v1/conversions/claim` 领取 QUEUED 任务（服务端 `FOR UPDATE SKIP LOCKED`，
   多 Worker 并发领取互不重复），任务进入 RUNNING 并获得租约；
2. 固定读取输入版本 Manifest，把输入文件下载到任务临时目录（SHA-256 校验）；
3. 调用转换器插件（`sp_worker/converters.py`，内置 `jsonl-compact`）；
4. 校验并上传输出 Blob（carry 条目直接引用输入 Blob，不复制字节）；
5. 创建**新数据包**（`source` 指向输入版本）、设置 Manifest 并自动发布；
6. `POST /v1/conversions/{id}/complete` 回报输出包版本；失败回报 `fail`，
   收到停止请求后回报的失败会被服务端记为 CANCELED。

carry 授权取自本项目实际已发布的输入版本清单，支持 A→B→C 多代转换；Blob 的首次归属不变。
新发布命令要求全体 voter/learner 支持 cv=6，升级顺序见 `docs/distributed-operations.md`。

心跳线程按租约的 1/3 周期续租并上报进度；服务端心跳响应携带 `cancel_requested`，
Worker 据此协作中止。租约到期未续的 RUNNING 任务由服务端维护流程重新排队
（重试次数用尽则 FAILED，SP-CLIENT-ARCH-001 §4.1）。

## 上传与错误分类（与 SDK 一致）

Worker 通过 `sp_client` 上传输出 Blob，因此重试分类由 SDK 统一决定，Worker **不得**自行
放开：

- 可重试：网络错误与 429/502/503/504；另有 **409 `assembly_in_progress`**——服务端另一代
  装配者仍持有有效租约时，稍后会收尾或被接管，SDK 以**有截止时间**的退避重试（默认 30 秒）。
  这是唯一允许自动重试的 409。
- 不重试：其它 409（`part_conflict` / `invalid_state` / `assembly_epoch_mismatch` /
  `assembly_lease_expired` 等）是业务冲突，先读服务端状态再决定；`401` 交给会话刷新；
  `410 upload_expired` 是终态（同一个 `upload_id` 恒为 410，需要新的上传会话）。
- 整文件校验失败（`422 checksum_mismatch`）后服务端结束该会话（后续为 410）：Worker 应把
  任务标 FAILED 并报告原因，**不要**对同一个 `upload_id` 反复重算——重试同一会话不会
  产生第二次校验。

发布不成功不写结果（§4.3）：发布失败任务标 FAILED，已上传未引用的 Blob 交由
生命周期巡检回收。complete 网络失败时先查询任务状态确认，禁止盲目重建输出版本（§7）。

## 运行

```bash
export SP_ENDPOINT=http://storage.internal
export SP_TOKEN=<项目写令牌>      # 用环境变量传入，避免令牌出现在进程命令行
export SP_PROJECT=<32hex>
python3 -m sp_worker --worker-id worker-01 --poll-seconds 3
```

systemd 部署见 `deploy/sp-worker.service`：参数由 `EnvironmentFile` 注入，
`ExecStart` 不携带 `--token`（/proc 命令行同机可读）。

Worker 使用受限服务账号（只拥有目标项目的写令牌），不持有数据库凭据（§8）。

## 严格沙箱（决策设计 D7）

Linux Worker 默认且**始终**使用严格路径，本版没有"告警后继续运行"的开关，也不自动降级到
容器或独立转换单元：

1. 参数解析与日志初始化之后、读取 `SP_TOKEN`/密码文件与登录之前：设置 `PR_SET_DUMPABLE=0`；
   平台不支持或 prctl 失败即以配置错误退出（退出码 2），不领取任务。
2. 用清理后的子进程环境探测 `unshare --user --map-root-user --net` 与真实 Python 运行环境：
   缺工具、权限拒绝、命名空间未生效、探测超时都非零退出；不得先领取任务再探测。
   探测**覆盖真实入口**：`sandbox_child --probe <workdir>` 在临时工作目录上建立 Landlock
   allowlist，实际写入并读回文件、断言 `/tmp` 与 `/dev/shm` 可写、`/etc/passwd`/`/etc/group`
   可读、`/etc/sp`（若存在）被拒、网卡只剩 `lo`；只建 ruleset 的空探测曾让缺少 `/tmp`
   的 allowlist 通过检查，直到真实转换器 EACCES 才暴露。
   探测限时 10 秒；超时后向独立进程组发送 SIGKILL，不再无期限等待回收。
   若内核中的不可中断睡眠使进程暂时无法退出，Worker 仍以退出码 2 拒绝启动，
   由运维恢复主机；不将该情况视为隔离可用。
3. 转换命令每次都以同一组 unshare 参数启动（探测成功不构成省略隔离的理由），任务参数不能
   关闭隔离或改用宿主网络；实际隔离启动失败即拒绝执行转换器，不上传、不发布，也不重试未隔离
   版本。进程组终止、硬超时、取消与租约心跳语义保持不变：收到停止请求（含 SIGTERM）时中止
   在飞转换；心跳允许瞬时失败重试，连续失败超限或本地租约截止才中止任务；运行期隔离失效
   （而非单个任务失败）则停止领取、进程非零退出，由 systemd 判定重启。
   超时或取消后的有界清理若仍无法回收直接转换子进程，同样按隔离失效退出，
   不回报“进程已终止”或继续领取下一条任务。

### 文件系统边界（Landlock）

父进程保护由 `sp_worker/sandbox.py::harden_parent_process` 提供：CLI 在接触凭据前调用，
嵌入 `WorkerRunner` 的使用方也必须如此（`run_forever` 再做一次兜底与能力检查）；转换启动前
核验未处于保护状态即拒绝。文件系统边界由转换子进程入口 `sp_worker/sandbox_child.py` 建立
（Landlock，需内核 ABI ≥ 3，能力不足 fail-closed）。allowlist：

- **只读可执行**：Python 解释器/`sys.prefix`/`sys.path` 解析后的目录、`/usr`、`/bin`、
  `/lib`、`/lib64`；
- **只读**：`/etc/ld.so.cache`、`/etc/passwd`、`/etc/group`、`/etc/localtime`（存在时；
  通常是 `/usr/share/zoneinfo` 的符号链接，按解析后的 inode 生效），以及 spec 指向的插件
  定义文件（只放行该文件的读，不放行整个目录）；
- **读写**：任务工作目录（参数/输入/输出/结果文件都在这里，随任务删除）、`/tmp`、`/dev/shm`；
- **读写**：`/dev/null`。

未被列入的路径对转换器不可见：`/etc` 其余内容（`/etc/sp` 的 `EnvironmentFile`、
`/etc/shadow`）、`$HOME`、`/var/lib/sp-worker` 与其它同 UID 文件都会以 `EACCES` 失败。

保留的残留风险（不以"文件已隔离"或"网络已隔离"标记为已解决）：

- `/tmp` 与 `/dev/shm` 是**同机共享**目录，转换器可读写，因此能读到其它进程（含其它任务）
  留在那里的明文。本 Worker 自己的任务参数与产物都放任务工作目录，不落共享 `/tmp`；生产单元
  用 `PrivateTmp=true` 把它缩小到本服务实例范围。这是为兼容 ffmpeg/tempfile/multiprocessing
  而接受的取舍，不是隔离漏洞的遗漏。
- `/etc/passwd` 可读意味着转换器能枚举本机用户名；它不含密码哈希（哈希在 `/etc/shadow`，
  仍被拒）。
- Landlock 只管文件系统：网络由 network namespace 负责，`/proc`、`/sys` 等伪文件系统不受
  Landlock 限制——同 UID 进程对 `/proc/<pid>/environ` 的窥探由 `PR_SET_DUMPABLE=0` 覆盖
  （root 进程不受 dumpable 约束，不要以 root 运行 Worker）。
- 放行目录里若缺少插件需要的其它文件，插件会以 `EACCES` 失败（`ConverterError`：插件加载
  失败），不会静默回退到注册表里的另一个实现；部署时把插件装到运行时路径或在任务工作目录
  内提供依赖。

`deploy/sp-worker.service` **不得**配置 `PrivateNetwork=yes`（会同时切断任务 API 与数据传输）。
目标主机的服务账号 + 实际 systemd 单元 + Python 环境验收（namespace 可建立、转换子进程连不
出去、父进程环境不可读、`/tmp`/`/dev/shm` 可写而 `/etc/sp` 不可读、主进程仍可领取与传输）
属于发布前置，未验收不启用本版。

## 转换器插件

实现 `Converter.convert(input_entries, input_dir, output_dir, parameters)` 并注册到
`sp_worker/converters.py` 的 `_REGISTRY`。内置：

- `jsonl-compact` v1.0.0：把 `.jsonl` 输入压缩为紧凑 JSON；其余文件按原 Blob 携带；
  输入无 raw 条目时无法满足发布规则，任务以明确原因失败。
- `lerobot-v3-preview` v1.0.0：已发布 LeRobot v3 版本 → 独立预览包（标注工作台用）。
- `hdf5-to-lerobot-v3` v1.0.0（阶段 0）：HDF5 归档 → LeRobot v3 派生包。帧时间轴取采集端
  真实时间戳（禁止按 fps 重建）、按采集器版本注册表分支、固定 episode 映射、产出转换报告与
  `provenance`（`hdf5_digest`/`lerobot_digest`）；阻断级问题使任务 FAILED 且不发布版本。
  实现见 `sp_worker/hdf5_lerobot.py` 与 `sp_worker/hdf5_profile.py`。
- `lerobot-event-qc` v1.0.0（阶段 B）：READY LeRobot 派生包 + 标注 JSONL → 独立 QC 派生包
  （报告/索引/审核快照）。规则 R01–R24 与三态判定见 `qc/`（`io`/`profile`/`sync`/`features`/
  `event_qc`/`scoring`/`decision`/`report`/`sampling`/`versions`）。输入必须是 HDF5 内转的
  READY 版本（服务端在创建任务前经 §7.0 闸门校验）。

QC 在同步完整性检查通过后，才从相对 episode 起点的时间轴推导时长；末帧时间戳为
null/NaN/±Inf 时该 episode 输出 REJECT，不因预先转换时长导致整包任务崩溃。
R03 重复与 R04 互斥检查按臂覆盖范围判断：`both` 及未区分臂的历史事件覆盖左右两臂，
独立的 left/right 事件可并行；相邻半开区间 `[a,b)` 与 `[b,c)` 不算互斥重叠。

RELEASE 的证据时刻：文档语义是"窗口内首次显著上升的左端采样时刻"，而**金标未验收前生产
规则保持旧算法**（最后一次上升），首次上升只作离线对照（门槛 G2：无数据不启用）。对照入口
`python3 -m qc.event_qc.release_golden <golden.json> [--report <out.json>]`：按 τ_pass/τ_severe
与标定偏移 `b` 比较两规则的有符号误差与 R05/R06/R07；附件不全或五类实例（单次/断续反复上升/
噪声/窗口边界/不规则采样）缺失都记未验收，`verified` 不为真时非零退出。切换生产规则必须先有
该结论并单独提高 `qc_rule_version`，不得为凑通过改阈值或 `b`。

帧边界与加载（开发设计 §6.2）：只用**完整键对**（v3 `dataset_from_index/dataset_to_index`，
兼容旧式 `data_from_index/data_to_index`，不混搭前后键）；半缺、两对不一致、负值/非整数、to<from
都是任务级输入错误，不静默退成全量扫描。帧数据必须含全局 `index`，按 `[from,to)` **先过滤再按
`v_columns` 投影**；还校验 episode_index 一致、区间内 index 不重复、帧数符合 meta，空 episode 只在
`length=0` 时合法。整包一轮只建一份分片范围索引（pyarrow row-group 统计；缺统计时每段只扫一次
index 列），episode 按全局边界顺序读取、每个段只解码一次，不把整仓 DataFrame 留在内存。
读取 LeRobot parquet 需要 **pyarrow + pandas**（`worker/pyproject.toml` 声明）：缺任一项都以明确
原因失败，不静默跳过、不退化。

抽检/验收比例（`pass_ratio`/`reject_ratio`/`blind_ratio`/`acceptance_upper`）：只在缺键或
`None` 时取默认，0 与 1 保留原值；NaN/Inf、非数字（含布尔与数字字符串）及 [0,1] 外的值让任务
带明确原因失败（pipeline 开工前 `validate_options`，报表入口 `resolve_ratio` 再校验一次）。
`blind_ratio=0` 输出权威 `blind: []`，字段不删、不改口径。

Manifest 路径解析（§6.3）：下载落盘是 `下载根 / entry["path"]`，所以标注与转换报告一律按**完整**
相对路径解析（不剥数据集根），数据集根只用于拼 `meta/`、`data/`、`videos/` 这类内部路径。共享
函数 `qc/io/manifest_path.py::resolve_manifest_path` 拒绝绝对路径、`.`/`..`/空段，以及解析后
越出下载根的逃逸链接。

转换参数经 `POST /v1/conversions` 的 `parameters`（JSON 对象）传入，任务行保存原文与摘要。

## 测试

```bash
python3 -m pytest worker/tests/ -q                       # 转换器 + QC 单元测试
python3 -m pytest python/tests/ -q                       # 含真实 Worker 端到端（需已编译 storage-server）
```

> QC/转换器中依赖 pandas/pyarrow 的用例在系统 python 下会 skip；用装了 LeRobot 依赖的
> python（如 `~/opt/lerobot-venv`）运行可完整覆盖。

QC 整链 `python/tests/test_qc_e2e.py` 默认通过 `make_hdf5_fixture.py --qc-e2e`
在临时目录生成小于 1 MiB 的 HDF5，真实执行上传、Worker 内转、QC 与独立派生包发布，
不依赖 `data/episode_386.hdf5`。运行时用 `SP_E2E_WORKER_PYTHON` 指定装有 LeRobot 的
Worker 解释器；额外验证真实录制可设置 `SP_QC_E2E_HDF5=<录制绝对路径>`，显式路径无效会失败。
缺少 Worker 解释器仍会明确跳过；CI 尚未安装 LeRobot，也尚无真实 runner 验收。


## 单集提交后的自动检查

启用 cv=7 流程后由后端原子入队 lerobot-event-qc，Worker 不创建审核结论。
parameters.episodes 固定本次已提交集，不能扩成整包；规则/本体/提取器/profile 版本不匹配必须失败，
不能悄悄换新配置。报告保存 effective_config（绑定、模板、profile），服务端核验来源、任务、版本、
集号、标注和报告摘要后才进入人工确认。执行失败仅为检查未完成；重试不计标注返工轮次。
使用既有 claim/heartbeat/complete/fail 与严格沙箱，源码不访问 DB。
完整契约见[标注质检与交付流程](../docs/annotation-quality-delivery-workflow.md)。

## AI 网关合成验收（不启用工作台）

以下命令从仓库根目录运行。每次只发送一张内置合成图和一条短提示词，最多发出一次可能计费的
请求；不读取平台项目，不保存原始响应，不重试，也不在两个协议之间自动切换。

先在本机终端创建临时密钥文件。配置命令通过终端无回显读取密钥；不要把密钥放在命令行、环境变量或日志里。

```bash
key_dir=$(mktemp -d "${TMPDIR:-/tmp}/sp-ai-probe.XXXXXX")
key_file="$key_dir/key"
trap 'rm -f -- "$key_file"; rmdir -- "$key_dir"' EXIT
PYTHONPATH=worker python3 -m sp_worker.ai_configure_key --key-file "$key_file"
```

R4 的 [Responses](https://r4.codes/docs/openresponses/text-generation) 和
[Chat Completions](https://r4.codes/docs/openai-chat-completions/chat-completions) 文档未承诺接收
服务端 JSON Schema 约束。下面先用 `prompt_json`，由本地执行严格校验，不把它误报成服务端保证。分别运行：

```bash
PYTHONPATH=worker python3 -m sp_worker.ai_responses_probe \
  --base-url https://api.r4.codes/v1 --approve-base-url \
  --model deepseek-v4.1-flash --expected-response-model deepseek-v4.1-flash \
  --key-file "$key_file" --output-mode prompt_json --shape circle --confirm-billable-synthetic

PYTHONPATH=worker python3 -m sp_worker.ai_chat_completions_probe \
  --base-url https://api.r4.codes/v1 --approve-base-url \
  --model deepseek-v4.1-flash --expected-response-model deepseek-v4.1-flash \
  --key-file "$key_file" --output-mode prompt_json --shape circle --confirm-billable-synthetic
```

对每个候选协议，把 `--shape circle` 改为 `--shape square` 单独验收第二张图。两张图均须通过
模型名、响应结构、闭合 JSON Schema 及视觉答案校验。HTTP 200 或合法 JSON 本身不等于通过。
如需比较服务端约束，可单独运行 `--output-mode json_schema`（两种协议）或 `json_object`（Chat）。
探针通过不能证明网关转发了这些约束。模式由操作者显式选择，不是失败后的自动回退。

Responses 只对已批准的 `r4.codes` 允许在顶层 `status=completed` 时省略 assistant 消息的
`status`；显式 `null`、未完成、拒答和不合格输出仍失败。Chat 使用 `finish_reason` 核验完成性。
即使两个探针均通过，也只建立协议和合成读图证据，不代替隔离项目的标注和逐段质检验收。

`episode_386` 隔离试点只发单路相机抽帧，没有独立的离桌证据。对试点标签「提起插排」，
模型的 `SUPPORTED` 会在写回前改为 `INSUFFICIENT_EVIDENCE`，保留证据跳转供人工核对，
但不展示模型的确定性结论或置信度。明确矛盾的 `PROBLEM`、其他标签和规则 QC 不变。
这是试点的保守结果规则，不代表模型能稳定识别离桌，也不用于自动审批。

### 单项目辅助标注

正式标注默认关闭，不使用 `--serve-recorded` 或隔离夹具开关启用。升级到新版服务和 Worker 后，
管理员在网页 **AI 模型设置 → AI 项目激活** 中按名称选项目，配置或停用该项目的 AI 标注权限。
启用前须确认所选相机的图像可以发往 R4；页面登记 Worker 不会启动进程，也不签发凭据。
管理员在 **AI 模型设置** 里选择 OpenAI 官方或 R4 命名端点，手填模型名（例如 `deepseek-v4.1-flash`）、
响应模型与可选容量；页面不接收任何供应商 key，也不查询网关目录。模型是否具备图像或结构化输出
能力不在页面验证，也不等同于已经批准用于项目。供应商 key 由运维在部署机用 `ai_configure_key`
本地文件配置，不经过浏览器或服务端配置。保存的上下文长度和最大输出窗口以 token 为单位，表示
模型容量而非单次任务预算；项目实际输出仍受项目授权与 Worker 上限约束。
下面是对应的运维接口及同机执行方法（写请求均带 `Idempotency-Key`）：

1. 用 `/v1/admin/ai/openai-config` 配置具名 R4 端点、`deepseek-v4.1-flash`（模型和期望模型一致）、
   `chat_completions`、`prompt_json`、`max_tokens`。随后 GET 取得当前 `revision` 与 `activation_sha256`。
2. 用 `/v1/admin/ai-workers` 登记该项目的非管理员专用账号（需要 `data.convert`）。
   `PUT /v1/admin/projects/{id}/ai-activation` 绑定该配置及其摘要、Worker 登记及 revision、单个相机键、
   项目的真实标签 ID 与类型，以及人工批准记录。首次 `expected_revision` 为 `0`，
   `authorization_generation` 为 `"1"`；后续改变外发范围必须使用新的授权代际。
3. `POST /v1/admin/ai-workers/{id}/credential` 接收 `expected_registration_revision` 和 `expires_at_ms`。
   仅首次成功响应有 `token`；把它直接放入 Worker 所有者专用的 `0600` 文件。供应商 key 仍由
   `ai_configure_key` 单独放入另一个本地文件，不把任一明文写入命令行或日志。
4. 标注员在工作台领取、确认 AI 外发后取得任务 ID。首版由操作员给同机 Worker 指定该任务，不自动扫队列：

   ```bash
   PYTHONPATH=python:worker python3 -m sp_worker.ai_task_cli \
     --production --live --api-url http://127.0.0.1:18080 --protocol chat \
     --task-id "$task_id" --project-id "$project_id" --user-id "$worker_user_id" \
     --session-file "$worker_token_file" --r4-key-file "$r4_key_file" \
     --data-dir "$worker_private_dir"
   ```

   单任务最多一个 5 秒窗口和一次调用。结果只进入带来源的草稿；人可调整、说明修改理由再明确提交。
   标注激活不开放 AI 质检；已有规则质检与人工审核照旧。

需要停止时，调用 `POST /v1/admin/projects/{id}/ai-activation/disable`（`expected_revision` 为当前值），
并可撤销专用 Worker 凭据。关闭阻止新的模型调用，不删除已保存的草稿来源，也不能撤回已经发出的请求。

### 单项目 AI 分段质检

先把服务端集群全部升级到支持正式 QC 命令的版本；不要用旧二进制打开已写入新命令的数据目录。
通过 API 配置时，使用新登录且未选择当前项目的管理员会话，目标项目由激活路径和登记请求指定。
继续使用标注所用的具名 R4 Chat 模型配置，不为质检切换模型。另为目标项目登记专用 Worker，确认
获准外发的相机、窗口、调用预算和有效期，并通过 `PUT /v1/admin/projects/{id}/ai-qc-activation`
保存 `profile.kind=qc` 的独立授权。然后使用该登记的凭据签发接口发送 `purpose: "qc"`。
Worker 令牌和模型密钥分别使用
Worker 所有者专用的 `0600` 文件，不能写进环境示例、浏览器或命令参数。

在后端同机以专用账号运行持续消费模式（由部署系统管理进程与凭据到期）：

```bash
PYTHONPATH=python:worker python3 -m sp_worker.ai_task_cli \
  --production --live --serve-qc --api-url http://127.0.0.1:18080 --protocol chat \
  --project-id "$project_id" --user-id "$worker_user_id" \
  --session-file "$worker_token_file" --r4-key-file "$r4_key_file" \
  --data-dir "$worker_private_dir"
```

`--serve-qc` 与 `--task-id` 互斥，且必须同时给出 `--production --live`。它只轮询项目专用凭据可读的
`GET /v1/ai-tasks/next-qc`（无查询参数、无项目覆盖），候选用 `x-ai-queue-after` 游标推进，到队尾
（204）后重置游标；精确 claim 状态冲突会跳过该候选，避免饿死后续任务。每次轮询只发一次 GET，
标注/质检任务都只做一次 begin 和一次模型调用，不自动补发；lease、授权、replay 或不确定结果会
停止本次运行。默认常驻轮询、每 2 秒一次；`--serve-qc-max-polls` 设为正数只用于有界测试
（0 表示常驻直到 SIGTERM/Ctrl+C），`--serve-qc-poll-interval-ms` 可调间隔，0 仅为测试用途。

审核员打开有规则报告的待审核工作台，取得审核租约后，在左侧播放器旁点 **AI 质检**。确认默认窗口
（也可在时间轴下方切换窗口）后，Worker 自动领取任务。点击播放器旁的 **查看 AI 质检结果**，可在
时间轴下方查看逐段结论、建议和定位证据。未检查的段不算通过，AI 证据不替代人工决定。
停用使用 `POST /v1/admin/projects/{id}/ai-qc-activation/disable`，然后停止质检 Worker；不影响标注授权。

旧单路整集模式需要 cv=36 和新的项目批准：`window.window_us` 设为大于 5 秒且不超过 20 秒，审核台一次
确认整集，一个请求包含固定提交的全部标注，并为每段返回独立结论。Worker 对批准的相机按约 0.5 秒取样，最多 40 张，
仍受 2 MiB 请求预算限制；相机没有覆盖某个标注段或超出预算时停止，不裁掉段落重发。夹持看夹爪与物体，
拔出看插头相对插座的位移；只有标注确实是提起物体时才用离面证据。不把片段标签当成完整、已验证的任务说明。

三路同步整集模式需要 cv=37 和支持领取协议 3 的 QC Worker。升级服务端和 Worker 后，由管理员在独立 QC
授权里用 `camera_keys`（恰好三个预览相机键）取代 `camera`，批准可覆盖目标集的时长（最多 20 秒），并签发
新的授权代际。审核台应显示三路相机、整集范围与全部已发布段落。Worker 对共同预览时基上的
采样时刻各取三路实帧，与所有标注合入同一个模型请求；不是上传视频，也不承诺独立相机曝光时钟同步。
缺路、时序不一致、段落未覆盖或请求超过 2 MiB 时停止，不切回旧单路策略、不补发请求。
两种整集均不再使用固定试点段数，请先升级 QC Worker 再开放扩大后的整集任务；共享任务协议容量与模型预算仍有效。
