# LeRobot v3 事件标注详细设计

> **后续设计（2026-10-24，主体已实现）**：[三路相机、关节与夹爪质检](annotated-multimodal-qc-design.md)补充已提交事件的证据检查、视频与曲线复核、返工呈现；不增加操作分组，也不要求标签名称逐字匹配固定六阶段。下文历史实施记录不包含这项新设计。

> **口径修订（2026-10-15）**：自动 QC 基础链路与人工审核均已实现，依据见文末扩展清单及既有测试；本次未重新运行测试。原始首期范围不代表后续扩展仍未实现。

- 文档编号：SP-ANNOTATION-001
- 状态：主体已实现；与代码的差异清单已在 2026-10-08 第十轮全部清空（见文末“实现状态”
  与“已知差异（2026-10-08 评审）”，余下仅有自标的容量风险待评估）。预览转换器运行依赖
  Worker 主机的 LeRobot v3 解析库与 FFmpeg
- 扩展已落地（**2026-10-09**）：上游 HDF5 内转前置与源时间戳口径（§3.1）、JSONL v2 与事件
  `attrs`/episode 记录（§4.2、§4.3）、审核记录与 `review` 上下文（§4.4、§5、§6）均已实现并有测试覆盖；
  数据与 JSONL/审核上下文契约见[标注数据契约](annotation-data-contract.md) §4.0、§11.1、§11.5、§11.6
  与本文末“扩展清单”。自动化 QC 基础链路（转换器 `lerobot-event-qc`、QC 派生包见契约 §11.2、
  任务与 API 见 [HTTP API](api.md)）已实现，
  依据包括 [QC 测试](../worker/tests/test_qc.py)、[转换器测试](../worker/tests/test_converters.py)、
  [QC 闸门测试](../python/tests/test_qc_gate.py)与[标注审核测试](../python/tests/test_annotation_smoke.py)。
- 适用范围：标准 LeRobot v3.x 数据包的浏览器事件标注
- 关联文档：[HTTP API](api.md)、[存储引擎设计](store-design.md)、
  客户端与转换架构、
  [用户会话设计](ui-username-password-auth-design.md)、
  [AI 标注与 QC 模型接入设计](ai-annotation-qc-design.md)

后续 AI 标注只生成候选事件，必须引用固定输入包、模型 Profile revision、Prompt revision 和输入摘要；
人工 `ACCEPT`/`ADJUST` 后才形成正式 annotation revision。AI QC finding 是 advisory 证据，不能直接
改变 QC 三态或替代人工审核。具体任务、建议包和过期规则见[AI 标注与 QC 模型接入设计](ai-annotation-qc-design.md)。

## 1. 目标、边界与术语

一个已发布数据包包含一个 LeRobot 数据集。标注员按 episode 领取编辑权，在所有相机
预览上定位事件，自动保存草稿；每次提交一个 episode，原数据包立即产生一个新的不可变
版本。事件以时间区间为主，也允许瞬时标记。标注结果为 JSONL，不改写 LeRobot 原始文件。

首期验收数据集不超过 1000 个 episode（默认上限，`ANNOTATION_MAX_EPISODES` 可配；
超过即拒绝）、每个 episode 有 1 至 3 路相机。只展示相机视频，
不绘制数值传感器曲线。浏览器直接请求后端；Worker 只通过公开 API 访问
数据包。离线编辑、多人同时编辑同一 episode、跨项目共享预设和外部标注格式导入不在首期范围内。
审核流原不在初始首期范围，但已于 2026-10-09 扩展落地，现行契约见 §4.4、§5、§6 与文末扩展清单。

本文将原始 LeRobot 包称为**源包**，用于播放的独立派生包称为**预览包**，项目内针对
一个源包的可变领取与草稿状态称为**工作区**。`source_version` 是首次准备预览时固定的
已发布版本；`latest_version` 是源包当前发布头。源包的 `raw` 路径到 Blob 映射由现有
版本规则冻结，因此后续标注版本共用同一套原始数据。

## 2. 方案与组件职责

采用“转换任务准备预览 + 专用标注工作区 + 服务端提交发布”：

1. Web 从现有版本详情进入标注工作台。能力接口返回数据集准备状态，不以 HTTP 200
   推断能力已启用。
2. 服务端为源包建立唯一工作区，用现有转换任务队列调用内置
   `lerobot-v3-preview` 转换器。Worker 解析源版本并发布预览包。
3. Web 通过带会话 Cookie 的媒体接口播放预览，通过标注接口领取 episode、保存草稿。
4. 提交由服务端生成 JSONL Blob，并在一次元数据提交中合并最新 Manifest、发布源包
   新版本、更新 episode 发布状态和记录幂等结果。

预览包与源包分离，避免预览生成本身推进源包版本。直接让浏览器调用“创建版本、设置
Manifest、发布”会把并发合并和断线恢复留给客户端，因此标注提交必须是一个专用服务端
操作。预览仍使用已有转换任务的领取、心跳、取消与重试机制；标注提交不排入转换队列。

边界如下：

| 组件 | 职责 | 禁止事项 |
| --- | --- | --- |
| Web | 视频播放、时间轴编辑、草稿保存、状态展示 | 不持有程序令牌，不直接读数据库或本地源文件 |
| Worker | 解析 v3、裁切并转码、上传预览、发布预览包 | 不修改源包，不访问服务端 DB 或 ChunkStore |
| API/领域层 | 鉴权、校验、租约、草稿、提交编排 | `gateway.cpp` 只做协议翻译，不读引擎 RocksDB 键、不拼存储路径（兼容层契约见 `store-design.md` §7） |
| StorageEngine | 分布式引擎（Raft + RocksDB + ChunkStore）上的元数据操作、Blob 访问和发布原子性 | 本地 ChunkStore 文件状态不能决定对象可见性 |

## 3. LeRobot v3 识别与预览准备

### 3.1 输入识别与固定来源

候选版本必须为当前项目可读的 `PUBLISHED` 版本。其 Manifest 的 `raw` 条目中必须能
找到唯一数据集根目录下的 `meta/info.json`；根目录可以是 Manifest 根，也可以是统一
前缀。所需 `meta/episodes/chunk-*/file-*.parquet`、
`data/chunk-*/file-*.parquet` 与视频 `chunk-*/file-*.mp4` 均须属于同一根目录和
`raw` 角色。视频目录同时支持两种布局：`videos/{camera}/chunk-*/file-*.mp4` 与
LeRobot v3 实际使用的 `videos/observation.images.{camera}/chunk-*/file-*.mp4`
（Worker 按 `meta/episodes` 元数据中实际存在的列选择）。不猜测 v2 的“每 episode 一个
视频”布局。

**上游前置与时间基准（2026-10-09 已实现）**：

- 候选版本必须是由 HDF5 归档源经 `hdf5-to-lerobot-v3` 内转换发布的 **READY LeRobot 派生包**；
  HDF5 不得直接送入本接口。能力检查另须读取转换报告，且该派生包 `source` 指向 HDF5 版本、
  `hdf5_digest` 与 `lerobot_digest` 同时存在；缺任一项即 `enabled=false` 并给出原因（不属准备
  阶段失败）。详见[标注数据契约](annotation-data-contract.md) §3.0 与 §7.0。
- 帧时间轴必须取自采集程序写入的**源时间戳**：`observations/timestamps` 为该行的对齐键，
  `observations/state_timestamps` 与 `observations/state_time_offset_ms` 为同步证据；**禁止按 fps
  重建时间轴**。采集器版本缺少对齐键时，只能按采集器版本注册表声明的替代源重建，并由转换报告
  标注“非规范时间轴”。同步窗为采集端常量 **20 ms**，时间容差不得小于它（详见[标注数据契约](annotation-data-contract.md) §4.0、§4.2）。

不支持原因按“谁能判断”分为两类：

- **能力接口（服务端仅凭 Manifest）**：版本非 `PUBLISHED`、缺 Manifest、无
  `meta/info.json` 或存在多个数据集根、`raw` 条目跨根、`videos/` 路径缺相机键或
  相机键非法（服务端仅接受 `[A-Za-z0-9_.-]` 且非 `.`/`..`）、缺
  `meta/episodes` 或 `data` 的 chunk parquet、缺视频 mp4；准备 `READY` 后另可由预览索引的
  episode 数判定超出首期规模。`enabled=false` 并返回 `reason`。
- **只能在准备阶段由 Worker 失败暴露**：`codebase_version` 非 v3.x、相机数不在 1–3、
  `info.json` 非法或 `fps` 非法、缺 `meta/tasks.parquet` 或 `meta/stats.json`（官方解析库
  打不开数据集）、episode 元数据为空或形态不受支持、episode 长度为 0、帧时间戳读取失败或
  数量不符/非有限/乱序重复/越界、缺视频文件、缺解析库或 FFmpeg、转码失败。这类原因经任务
  错误进入 `preparation.error`，状态为 `FAILED`。

Worker 打开数据集所需的 `raw` 文件为整个 `meta/`（`info.json`、`tasks.parquet`、
`stats.json`、`episodes/**`）、`data/**` 与 `videos/**`；缺 `meta/` 下任一文件，官方库会
回退访问 Hub，离线环境直接失败。服务端能力识别并不检查 `tasks.parquet` 与 `stats.json`。

服务端仅用 Manifest 做候选识别；Worker 使用锁定版本的 LeRobot v3 Python 解析库读取
元数据及帧时间戳，以官方解析结果确定 episode 在共享 Parquet/MP4 中的位置。Worker
记录解析库版本与 FFmpeg 版本。原始帧时间戳是事件时间轴的依据，统一转换为从 episode
开始的整数微秒；输入时戳乱序、缺失或视频范围越界则准备失败，不静默重排。

`duration_us` 口径：索引中每个 episode 的 `duration_us` 取**最后一帧的时间戳**
（从 episode 开始的微秒），即 N 帧均匀采样时为 `(N-1)/fps`，而不是 `N/fps`；事件时间
的合法上界（`end_us ≤ duration_us`）即由它决定。它与相机段时长不同：
`camera_durations_us[相机]` 是该相机视频段（`to_timestamp - from_timestamp`）的时长，
仅含实际生成了视频的相机，可短于 `duration_us`，用于“超出可播放范围后保持末帧”。

工作区以 `(project_id, source_package_id)` 唯一。建立时保存首次选定的
`source_version` 和冻结 `raw` 映射的 SHA-256 指纹，此后不再改写。此后从源包任一仍
可读版本进入，均复用同一预览；如果源包原始映射指纹不匹配，则停止使用该工作区并
报告数据不一致。准备请求的幂等键由客户端通过 `Idempotency-Key` 提供；同键回放首次
结果。多个浏览器同时发起准备时，工作区已处于 `QUEUED/RUNNING/READY` 即只得到现有
任务。准备失败（`FAILED`）后允许重试：服务端把工作区的尝试序号并入有效幂等键，同一次尝试内的并发准备共享同一任务，重试开启新尝试，客户端无需换键；
已发布的有效预览包可直接复用。
准备状态的设计转移为 `UNPREPARED -> QUEUED -> RUNNING -> READY`，`QUEUED/RUNNING`
也可进入 `FAILED`；显式重试使 `FAILED -> QUEUED`。转换任务的终态只是输入，只有
预览 Manifest 和索引校验通过才能进入 `READY`。状态推进采用“惰性”方式：能力接口、
领取、提交等读取工作区时按转换任务当前状态推进，而非任务回报时推送，因此在任何人
读取之前任务已 `SUCCEEDED` 的话，工作区可从 `QUEUED` 直接变为 `READY`，不经过
`RUNNING`。这是对上述状态机的允许的跳变（`RUNNING` 仅是进度展示态，不是 `READY` 的
前置条件）。任务 `CANCELED` 与 `FAILED` 同按失败处理（见 §3.3）。

### 3.2 预览包产物

转换器输出独立数据包，`source` 指向源包固定版本。Manifest 包含：

```text
meta/info.json                                  raw（引用源 Blob，不复制字节）
previews/index.json                             auxiliary
previews/episodes/000000/{camera_key}.mp4       auxiliary
previews/episodes/000001/{camera_key}.mp4       auxiliary
...
```

`camera_key` 是从原始相机名生成的稳定、安全标识（非字母数字/`_`/`-` 的字符替换为
`_`），只用于预览文件名。索引实际结构为：`schema_version=1`、`source`（源包 ID、
版本、原始映射指纹）、`converter`（名称、版本）、`runtime`（`lerobot_version` 与
`ffmpeg_version`：本次转换实际使用的解析库与 FFmpeg 版本）、顶层 `cameras`（原始相机名列表，已
排序），以及按 `episode_index` 升序排列的 `episodes[]`，每项含 `frame_count`、
`duration_us`、`frame_timestamps_us`（原始帧相对时间戳微秒数组）、
`camera_durations_us`（原始相机名 → 该路可播放时长）和 `cameras`（**原始相机名 →
预览包内相对路径**）。某 episode 缺某路相机时该相机不出现在 `cameras` 与
`camera_durations_us` 中（无独立“可用性”字段）。媒体接口路径中的 `{camera}` 取
`cameras` 的键（原始相机名），不是 `camera_key`。所有路径都须精确对应预览包 Manifest；
不接受索引指向外部 URL 或任意 Blob。

浏览器不直接整包读取 `previews/index.json`：`GET …/annotation/preview` 返回去掉每集
`frame_timestamps_us` 的轻量摘要，`GET …/annotation/episodes/{episode}/preview` 只返回
当前集完整元数据。服务端仍整读索引（受 `SP_PREVIEW_INDEX_MAX_BYTES` 约束），但网络与
前端内存不随总集数线性增长。旧服务端缺少端点时前端可回退整包索引。
准备完成前，服务端校验任务结果属于同一项目、是已发布且未删除的预览包，并检查
Manifest 与索引的一致性，随后才把工作区置为 `READY`。

每个 episode、每路相机输出一个无音轨 H.264/yuv420p MP4，使用 `faststart`。裁切需
解码后重编码，不能只依赖关键帧快速 seek；输出时间戳从零开始。相机缺帧或末帧早于
episode 终点时，索引标记可播放范围，前端在超出范围后保持末帧并提示该路已结束，
不得挪动其他相机的共同播放头。视频画质以可读性为先，具体码率可由 Worker 配置，
但默认产物与临时磁盘用量必须在准备前估算并接受容量检查。

Worker 对预览转换只下载 v3 必需的 `raw` 条目（见 §3.1 文件清单），转换在子进程组内
运行，取消时终止整个进程组，输出发布使用由任务 ID 派生的幂等键。设计要求另有：针对
预览的专用超时配置，以及默认产物与临时磁盘用量在准备前估算并接受容量检查。预览包只
携带一个 `raw` 锚点，故最多需要 `2 + episode_count * camera_count` 个 Manifest 条目；
准备前按当前 `MAX_MANIFEST_ENTRIES` 检查。

### 3.3 预览生命周期约束（待明确）

以下场景当前没有定义完整行为，仅记录约束与待决事项，不构成已有契约：

- 预览包 `READY` 之后被删除或回收：媒体接口返回 410 `version_deleted`，工作区仍
  记为 `READY`，没有恢复（重新准备）路径。
- 转换任务已发布预览包、但回报 `complete` 前崩溃或回报失败：产生孤儿预览包；§6 要求
  经任务来源与幂等发布找回，孤儿包的回收策略未定义。
- 转换任务被取消（`CANCELED`）：与 `FAILED` 合并为工作区 `FAILED`，不区分原因。
- `QUEUED` 长时间无 Worker 领取：没有超时，也没有向用户提示“无可用 Worker”。
- 惰性推进（§3.1）：`QUEUED` 可直接变为 `READY`；`RUNNING` 与进度仅在有人读取时刷新。

## 4. 标注数据与状态模型

### 4.1 项目标签预设

预设记录包含 `label_id`、名称、`#RRGGBB` 颜色和 `active`（以项目为键归属，无独立的
创建/更新时间字段）。项目维护单调递增的 `revision`。名称在同项目内按 Unicode 大小写
折叠后唯一；已使用标签只能停用，不能复用 ID。最多 64 个标签（默认值，
`ANNOTATION_MAX_LABELS` 可配，1–1024），名称 1 至 64 个 Unicode 字符（固定）。
“≤64”与“名称唯一”的校验对象是**每次 `PUT` 请求中提交的列表**（含其中 `active=false`
的项）；请求中省略的旧标签由服务端自动保留并置为停用，这些停用项不计入上限、也不参与
同名检查，因此库中记录总数可超过上限，新标签可与已停用标签同名。请求里带的
`label_id` 必须已存在，新 ID 一律由服务端分配。
项目写权限可以维护预设，读权限只可读取。提交时标签必须仍为 active；若编辑期间
被停用，返回 `label_conflict`，草稿保留供重新选择。JSONL 固化提交时的名称，后续
改名不改变历史解释。

### 4.2 Episode、租约与草稿

每个 episode 保存：`published_version`（该 episode 最近一次提交所产生的源包版本号，
未提交为 0）、草稿事件、`draft_revision`、草稿保存时间 `draft_saved_at`、领取用户 ID、
领取令牌摘要和到期时间。草稿与租约是工作区元数据，不写入不可变 Manifest；历史标注只由已发布 JSONL
决定。读取旧版本时不得显示尚未提交的草稿。

领取租约有效期默认 90 秒（`ANNOTATION_LEASE_SECONDS`，范围 30–3600 秒），前端每
30 秒续租（UI 常量，不随配置变化）；服务端使用自身时钟判定过期。续租间隔固定为
30 秒，因此租约配置低于 60 秒时前端续租来不及生效，建议配置不低于 60 秒（至少为
续租间隔的 2 倍）。时钟约束：租约到期时间与过期判定使用**接收该 HTTP 请求的节点**的
`nowMs()`，随 Raft 命令提交，各节点并不统一取时；多节点部署时节点间时钟偏差会直接
改变判定结果（例如经不同节点领取与保存时租约被提前或延后判过期）。因此要求节点间
时钟经 NTP 同步，偏差应远小于租约时长；系统本身没有时钟偏差的检测或补偿机制。一个 episode
同时只能有一个有效令牌；同一用户的另一个标签页也须重新领取，旧令牌不能继续写。
同一用户重新领取会轮换令牌并使旧标签页变为只读；其他用户在租约有效时只能收到
`lease_conflict`。没有已保存草稿时，领取响应从该 episode 最新已发布 JSONL 初始化
事件列表，因而可以修改已提交标注；有草稿时返回草稿及其基准发布版本。
令牌仅在领取响应中返回，服务端只存摘要，不能写入 URL、日志或审计正文。租约过期、
主动释放、会话注销或项目权限撤销后拒绝写入；已保存草稿继续保留，下一位领取者可
读取并编辑。**主动释放只在编辑会话真正结束时发起**（切换 episode、离开页面、令牌作废），
请求使用**当前**有效的 CSRF 凭据；**不得把客户端重建（CSRF 轮换、会话刷新）当作释放
时机**，否则会形成“旧凭据释放 → 403 `csrf_failed` → 刷新会话 → 再次释放”的请求循环。
草稿 PUT 必须带有效令牌和 `expected_revision`，原子比较后递增修订号；
过期请求返回 409 `lease_conflict`，修订号不符返回 409 `draft_conflict`。校验顺序为
租约令牌（与到期）→ 草稿修订号；提交（见 §6）的校验顺序为租约令牌 → 草稿修订号 →
episode 发布版本。

事件模型：

```json
{"event_id":"<uuid>","kind":"interval","label_id":"<32hex>",
 "start_us":1250000,"end_us":2680000,"note":"抓取物体"}
```

`event_id` 实际约束为 1–64 字符、不含控制字符的字符串，同 episode 内唯一；上例的
`<uuid>` 仅是示例。`kind` 仅为 `interval` 或 `point`。区间采用 `[start_us,end_us)`，
起点必须小于终点；瞬时标记要求两者相等。两者均处于 `[0,duration_us]`
（`duration_us` 口径见 §3.1）。允许不同类别或同类别事件重叠；不自动合并。
以下为默认值，均可由环境变量配置：备注最长 512 个 UTF-8 字节
（`ANNOTATION_MAX_NOTE_BYTES`，1–65536）、每个 episode 最多 500 个事件
（`ANNOTATION_MAX_EVENTS_PER_EPISODE`，1–10000）、单次草稿正文最多 1 MiB
（`ANNOTATION_MAX_DRAFT_BYTES`，4096 字节–32 MiB）、预览索引单次读取上限 8 MiB
（`ANNOTATION_PREVIEW_INDEX_MAX_BYTES`，64 KiB–256 MiB；Worker 生成侧的同一上限由
`SP_PREVIEW_INDEX_MAX_BYTES` 控制，超限即转换失败）。空事件列表可以提交，
表示该 episode 已标注且没有事件。

**v2 扩展（2026-10-09 已实现）**：

- 事件增加 `record:"event"` 与可选 `attrs`（`arm ∈ {left, right, both}`；`object_id` 为 ≤64 字符的
  `[A-Za-z0-9_.:-]` 串）；未知键或非法值返回 422 `invalid_annotation`。**现状缺陷**：草稿只做白名单
  校验却在草稿 JSON 中原样保留未知键，而提交时的序列化会**静默丢弃**它们（“草稿里有、发布后没有”），
  因此 v2 必须同时升级草稿校验与序列化，并让未知键在草稿阶段就报错。
- 草稿对象增加可选 `episode` 记录（`instruction` / `outcome` / `failures[]` / `ontology_version`，
  字段与校验见[标注数据契约](annotation-data-contract.md) §4.3、§11.1）；领取、草稿 PUT 与 `GET …/annotation/episodes/{episode}` 的响应
  都增加 `episode` 对象；由 v1 文件读出时各字段为 `null`（上转换，不写回）。episode 记录不计入
  每 episode 500 事件的上限。

### 4.3 JSONL 与版本布局

解析边界（2026-10-26）：已发布 JSONL 的非对象行或提取字段类型损坏返回 500
internal_error，message 明确标为“标注 JSONL 损坏”，不泄漏 JSON 库类型异常。
Manifest 的 entries 必须为数组，条目必须为对象且 role/path/blob_id 为字符串；这里只
检查读取所需结构，不追溯拒绝历史路径。能力检查对非法结构返回 enabled=false 与可定位
reason；prepare/submit apply 在写状态前返回 invalid_manifest，节点保持 ready。
提交预检与 apply 拒绝的 invalid_manifest 对外为 422；原始映射不一致仍按 invalid_state。


每个 episode 占源包一个固定路径：
`annotations/lerobot_events/v1/episode-{index:06d}.jsonl`，角色为 `annotation`。
输入包若已占用该命名空间但内容不是本功能发布的标注，能力检查即报冲突，不覆盖用户
文件。每行是一条事件，按 `(start_us,end_us,event_id)` 排序，UTF-8、LF 结尾：

```json
{"schema_version":1,"episode_index":7,"event_id":"<uuid>",
 "kind":"interval","label_id":"<32hex>","label_name":"抓取",
 "start_us":1250000,"end_us":2680000,"note":"抓取物体"}
```

空事件集生成零字节 JSONL Blob；“已提交空集”由该 Manifest 条目的存在性表达，不与
未提交混淆。所有 JSONL 条目保留在后续版本中，重交某 episode 只替换该路径的 Blob。
服务端按 `raw` 冻结规则原样复制全部原始条目，也保留其他 annotation/auxiliary 条目
及 Manifest metadata。创建工作区前检查 `当前条目数 + 未出现过的 episode 数` 不超过
配置的 Manifest 上限；后续每次提交仍须复查，因为其他功能可能增加条目。容量不足
返回 413 `manifest_capacity_exceeded`，附当前条目数、所需条目数与配置上限。

工作区、标签与 episode 状态在 RocksDB 使用对应的项目/包/episode 键，并通过 Raft
命令修改，纳入状态快照。`StorageEngine` 提供标注方法；网关只翻译 HTTP 与
`EngineResult`，不绕过引擎接口。标注 JSONL 路径前缀默认为
`annotations/lerobot_events/v1/`（`ANNOTATION_PATH_PREFIX`）。

**v2 路径与惰性迁移（2026-10-09 已实现）**：v2 使用
`annotations/lerobot_events/v2/episode-{index:06d}.jsonl`，**首行固定为 episode 记录**（即使事件为空），
其后事件字段与 v1 相同并增加 `record` / `attrs`。“已提交空集”因此不再是零字节 Blob，而是一行 episode
记录（“已提交”仍由 Manifest 条目存在性表达），读取与容量公式都要相应调整。迁移惰性进行：已存在的 v1
文件不批量改写；某 episode 下一次被提交时，新 Manifest 写入其 v2 条目**并移除该 episode 的 v1 条目**
（条目数不增加，旧版本仍可读），读取优先 v2、缺失时回退 v1 并上转换。路径前缀配置（`ANNOTATION_PATH_PREFIX`）
需支持 v1/v2 双路径。v2 命名空间若被非本功能内容占用，仍按本节“报冲突、不覆盖用户文件”处理。

### 4.4 持久化键与修订规则

| 逻辑记录 | 唯一键 | 必要字段 |
| --- | --- | --- |
| 工作区 | `(project_id, package_id)` | `source_version`、`raw_digest`、准备状态/任务 ID、预览包/版本、索引 Blob ID、状态修订号、`progress`、`error`、更新时间 |
| 标签集 | `project_id` | `revision`、标签 ID/名称/颜色/active 列表 |
| Episode | `(project_id, package_id, episode_index)` | `published_version`、`draft_revision`、草稿 JSON、`draft_saved_at`、领取用户、令牌摘要、过期时间 |
| 提交幂等结果 | `(project_id, idempotency_key)` | 请求指纹、源包版本、Manifest 摘要、提交 ID |
| 审核记录 | `(project_id, package_id, episode_index, review_seq)` | `review_id`、`reviewer_id`、`annotator_id`、`decision`、`rule_ids`、`adjust_basis`、`reason`、`qc_ref`、`old/new_annotation_digest`、`submission_id`（可空）、`created_at`；追加不可改，`review_seq` 按 episode 单调递增 |

这些唯一键由 RocksDB 前缀记录与单条 Raft apply 命令实现条件更新（apply 内以当前状态
为准做比较，不用 Leader 预读的副本覆盖）。草稿每次成功保存递增修订号，准备状态
每次转换尝试递增状态修订号；提交幂等记录与版本发布一起持久化。领取令牌摘要使用
SHA-256，明文只在响应和后续请求中出现。

**审核记录（2026-10-09 已实现）**：审核记录是引擎状态中的一类记录，由单条 Raft apply 命令
写入并纳入状态快照。事件修正的审核上下文随 `submit` 与源包新版本在**同一次 apply** 内原子写入
（§6 第 4 步），因此不会出现“事件已改、记录缺失”的窗口；不修改事件的决策
（`ACCEPT` / `REJECT_DATA` / `ESCALATE`）走专用接口 `POST …/annotation/episodes/{episode}/reviews`（§5）。
事件级前后差异不冗余存储，按需用 `old/new_annotation_digest` 读取两个不可变 Blob 计算。

## 5. HTTP 契约

所有路径使用 `/v1`。项目从已认证的当前会话确定，不接受请求体中的项目 ID 覆盖。
浏览器使用 Cookie；POST/PUT/DELETE 按现有规则发送 `X-CSRF-Token`。程序会话可调用
相同接口。错误仍使用
`{"error":{"code":"...","message":"...","request_id":"..."}}`。

| 方法与路径 | 请求重点 | 成功响应 |
| --- | --- | --- |
| `GET /packages/{p}/versions/{v}/annotation` | 已发布版本 | `enabled`、`reason`、`package_id`、`version`、`source_version`、`latest_version`、`can_edit`、`dataset_root`、`preparation` |
| `POST /packages/{p}/versions/{v}/annotation/prepare` | `Idempotency-Key` | 202：任务 ID 与 `QUEUED/RUNNING/READY` 状态；重复请求返回同一结果 |
| `GET /annotation-labels` | 无 | 200：`revision`、全部预设（含停用项） |
| `PUT /annotation-labels` | `expected_revision`、完整预设列表 | 200：分配新 ID 后的列表及新修订号 |
| `GET /packages/{p}/versions/{v}/annotation/episodes/{e}` | 已发布版本 | 200：`package_id`、`version`、`episode_index`、`events`、`published_version`、`lease`；**另加 `episode` 对象（v1 读出时为 `null`）**；旧版本也可读 |
| `POST /packages/{p}/annotation/episodes/{e}/claim` | 空对象 | 201：`lease_token`、`expires_at`、`draft`、`draft_revision`、`episode_published_version`；**另加 `episode` 对象** |
| `POST /packages/{p}/annotation/episodes/{e}/claim/renew` | 领取令牌 | 200：`expires_at` |
| `DELETE /packages/{p}/annotation/episodes/{e}/claim` | 领取令牌 | 204；已过期的同令牌释放仍幂等 |
| `PUT /packages/{p}/annotation/episodes/{e}/draft` | 令牌、`expected_revision`、事件列表；**另加可选 `episode` 对象（缺省＝保持现有记录）** | 200：`draft_revision`、`saved_at` |
| `POST /packages/{p}/annotation/episodes/{e}/submit` | 令牌、草稿修订号、该 episode 的基准发布版本、`Idempotency-Key`；**另加可选 `review` 上下文（`ADJUST`/`RELABEL`）** | 201：`package_id`、`version`、`manifest_digest`、`submission_id`、`published_at` |
| | `GET /packages/{p}/annotation/episodes` | 可选分页参数 | 200：按 `episode_index` 升序的 episode 状态列表 |
| `POST /packages/{p}/annotation/episodes/{e}/reviews` |
 令牌、`decision ∈ {ACCEPT, REJECT_DATA, ESCALATE}`、`rule_ids`、`reason`、`qc_ref`、`Idempotency-Key` | 201：`review_id`、`review_seq`、`recorded_at` |
| `GET /packages/{p}/annotation/episodes/{e}/reviews` | 可选分页参数 | 200：按 `review_seq` 升序的审核记录 |
| `GET/HEAD /annotation-previews/{preview_package}/versions/{version}/episodes/{e}/cameras/{camera}` | 可选 `Range`/条件请求头 | MP4 正文，200/206/304/416 |

以上路径省略表格中的 `/v1` 前缀。现有能力接口在候选数据集上返回 `enabled=true`，
即使准备仍为 `UNPREPARED/QUEUED/RUNNING`；只有格式不支持或约束检查失败时为 false，
并给出可定位的 `reason`（可由服务端判断的类别见 §3.1）。`preparation` 包含 `state`、任务 ID、进度、错误、预览包
ID/版本和索引 Blob ID；仅 `READY` 可开始编辑。准备失败可用新的幂等键重试，已成功
的有效结果不会重复转换。索引由浏览器以 Cookie 调用现有 Blob GET 获取并校验版本。

读取历史版本须按指定版本 Manifest 找到 episode 条目；没有条目返回空事件及
`published_version=0`，不能回退到最新标注。两个“发布版本”含义不同，不可混用：
`GET .../annotation/episodes/{e}` 响应中的 `published_version` 是“所读版本的 Manifest 中
存在该 episode 条目时等于所读版本号，否则为 0”（后续版本复制条目，因此它不等于该
episode 最近一次提交的版本）；领取响应中的 `episode_published_version` 才是该 episode
最近一次提交所产生的源包版本号（未提交为 0，§4.2），也是提交时冲突比对的基准。
读取失败须与“已提交空集”区分（读取失败应返回错误，而不是空事件列表）。领取、草稿和提交总是作用于源包当前
发布头，不携带旧版本号。若最新版本不可读或已删除，拒绝新的领取与提交。

`PUT /annotation-labels` 以修订号 CAS，冲突为 409 `label_conflict`。
`submit` 的相同幂等键和相同请求指纹重放返回原结果；同键不同内容为 409
`idempotency_conflict`。不同 episode 的提交可自动合并；同一 episode 自领取时的
`published_version` 已变化则为 409 `episode_conflict`，错误体顶层附 `current`
（`package_id`、`latest_version`、`episode_published_version`），不丢草稿。由于令牌
校验先于版本校验，且每次提交都会清空租约，在独占租约下 `episode_conflict` 只会在客户端
提交的 `base_episode_published_version` 与服务端记录不符时出现（例如客户端带了错误或
陈旧的基准）；他人先提交同一 episode 后，旧领取者得到的是 `lease_conflict`。
无有效领取、草稿不匹配、非法事件分别返回 409 `lease_conflict`、409
`draft_conflict`、422 `invalid_annotation`。项目不可见统一返回 404；已删除的指定
历史版本返回现有 410 `version_deleted`。

**`review` 上下文与审核记录（2026-10-09 已实现）**：`submit` 增加可选 `review` 对象
（`decision ∈ {ADJUST, RELABEL}`；`rule_ids` ≤16 项；`adjust_basis ∈ {visual, evidence, other}`，
`ADJUST` 必填；`reason` ≤512 字节；`qc_ref` 含被审 QC 的包/版本与 `annotation_digest`）。服务端规则：

- 提交内容摘要必须不同于基准已发布内容，否则 422 `invalid_review`；
- 在 apply 内比较 `qc_ref.annotation_digest` 与该 episode **当前**已发布 JSONL 摘要，不符返回
  409 `qc_stale`（草稿保留）；
- `reviewer_id`（会话）、`annotator_id`（该 episode 上一次提交者）、`old/new_annotation_digest`、
  `submission_id`、时间由服务端填写，**不接受客户端提供**；
- `review` 计入请求指纹：同键同指纹重放返回原结果，同键不同内容 409 `idempotency_conflict`。
  幂等键按接口隔离，不与其它端点共享命名空间（已落地；见[标注数据契约](annotation-data-contract.md) §11.5 的幂等规则）。

不修改事件的决策走 `POST …/reviews`；`GET …/reviews` 按 `review_seq` 升序返回，供审核界面与
QC Worker 读取。

**Episode 状态列表（2026-10-09 已实现）**：`GET /packages/{p}/annotation/episodes` 返回该数据包下
**全部** episode 的标注状态（含从未领取者），按 `episode_index` 升序分页（沿用列表游标约定），
供审核队列一次读取，不允许逐个 `GET …/episodes/{e}`。每项字段与其语义：

- `episode_index`：episode 序号；
- `episode_published_version`：该 episode **记录**上的发布版本（最近一次提交产生的源包版本），
  0 表示从未提交（见 §4.4 的 Episode 记录）。**不叫 `published_version`**：后者在
  `GET …/episodes/{e}` 里是版本相关的（读取历史版本时等于所读版本号），两者只在读最新版本时相同；
- `has_draft`、`draft_revision`、`draft_saved_at`：草稿状态；从未领取或提交后已清空时为
  `false`/`0`/`null`；
- `lease`：`{"display_name","expires_at"}` 或空对象 `{}`（当前无人持有）——**从不返回领取令牌**，
  与 `GET …/episodes/{e}` 的 `lease` 同一形状；
- `annotator_id`：最近一次提交的标注者用户 ID（服务端填写，不来自客户端）；
- `review_seq`：该 episode 已写入的审核记录最大序号（0 = 尚无审核记录）。

关键请求字段固定如下；`lease_token` 只出现在领取响应及写请求正文中，不能放入 URL。

```http
PUT /v1/packages/{p}/annotation/episodes/{e}/draft
Content-Type: application/json

{"lease_token":"<opaque>","expected_revision":3,"events":[
  {"event_id":"<uuid>","kind":"interval","label_id":"<32hex>",
   "start_us":1250000,"end_us":2680000,"note":"抓取物体"}]}

POST /v1/packages/{p}/annotation/episodes/{e}/submit
Idempotency-Key: <key>
Content-Type: application/json

{"lease_token":"<opaque>","draft_revision":4,
 "base_episode_published_version":0}
```

领取响应返回当时的 `episode_published_version`；浏览器在提交时原样填入请求字段
`base_episode_published_version`。提交响应返回 `package_id`、`version`、
`manifest_digest`、`submission_id`、`published_at`。草稿保存成功后返回
`draft_revision` 和 `saved_at`。领取被其他用户占用时返回 409 `lease_conflict`，错误体
顶层附 `holder`（`display_name`、`expires_at`），不返回令牌或草稿。`GET` 某版本
episode 的响应带 `lease`（`display_name`、`expires_at`；无有效租约时为空对象），
支撑 §7 的只读视图。

媒体接口只接受索引中映射到该预览包 Manifest 的 `.mp4` auxiliary 条目，不提供
任意文件路径参数；路径中的 `{camera}` 为索引 `cameras` 的键（见 §3.2）。响应采用 `Content-Type: video/mp4`、`Accept-Ranges: bytes`、
真实 `Content-Length`、`ETag` 与 `Content-Range`；`HEAD` 不发送正文。必须支持
`Range: bytes=start-end|start-|-suffix` 及现有 `If-Range`/`If-None-Match` 语义，
并保持与通用 Blob 接口相同的项目鉴权。视频 URL 不放会话值；响应按不可变版本使用
私有缓存。媒体与通用 Blob GET 均按块流式读取（`common/stream.h`）：接入层每块
64 KiB 拉取写出，峰值内存与单块同阶、不随文件或 Range 大小增长（验证方法见 §8）；`HEAD` 只取真实
长度，不读正文。

## 6. 提交原子性与故障恢复

提交的逻辑顺序固定：

1. 校验项目写权限、工作区 READY、领取令牌、草稿修订号、标签状态、时间范围、
   `base_episode_published_version` 与幂等键。
2. 按草稿的固定修订号序列化 JSONL；通过内部复用的 Blob 上传/校验流程先形成 READY
   或 committed Blob。此阶段不改变数据包可见版本。
3. 锁定源包发布头（Raft 命令串行）。重读最新 Manifest
   和该 episode 发布版本；再次检查同 episode 冲突、原始映射、路径及条目上限。
4. 复制最新 Manifest，替换该 episode 条目；在单个 Raft apply 中创建并发布新版本、
   推进包发布头、更新 episode 的 `published_version`、清理已提交草稿和领取状态、
   记录幂等结果，并在请求带 `review` 上下文时**在同一次 apply 内写入审核记录**（§4.4）。
   新版本的 `source` 指向提交前的源包发布头。

apply 内的校验顺序为：幂等记录重放 → 领取令牌 → 草稿修订号 → episode 发布版本
（`episode_conflict`）→ **QC 新鲜度（`qc_ref.annotation_digest` 与该 episode 当前已发布 JSONL 摘要一致，
否则 409 `qc_stale`）** → 最新 Manifest 的原始映射指纹 → 标注 Blob 已提交且长度/摘要一致
→ 标注路径未被非标注条目占用 → Manifest 条目上限。上述第 1 步中的权限、READY、
标签状态、时间范围等预检在 apply 之前进行，仅作快速失败。

第 2 步后、第 4 步前失败，旧版本仍可读，草稿保留；未引用 Blob 按现有保留期回收。
第 4 步成功但响应丢失，重试由幂等记录返回原版本，不再次发布。另一个 episode 在
第 2 至 3 步间提交时，本次用最新发布头合并；同一 episode 在此期间提交则返回冲突。
容量不足时保持读取可用并按现有 507 语义拒绝写入。转换任务发布预览包后、状态回报
前崩溃时，用任务来源与既有幂等发布结果找回预览包，不能创建重复派生包；其余预览包
生命周期场景见 §3.3。

## 7. 浏览器工作台

工作台占满应用可用视口。顶部保留返回、episode 选择、领取状态、保存状态和提交
命令；中部为所有相机的自适应视频网格；底部固定共享时间轴、播放控制、缩放、事件
轨道及当前时间。桌面端 1 路全幅、2 路并排、3 路主画面加两路辅助；移动端主视频
占主要空间，其余相机以可切换且始终可见的缩略预览排列。视频使用
`object-fit: contain`，不裁掉画面中的标注线索。长标签和相机名必须截断并提供完整提示。

同一 episode 的视频只使用索引时间基准：拖动播放头时全部定位；播放时以一个主时钟
驱动，并定期校正相机漂移。浏览器拒绝自动播放时保持暂停并给出可操作状态，不让各路
视频各自继续。选择相机只改变相机焦点（主画面与主时钟来源；预览无音轨），不改变事件时间。时间轴支持拖拽创建与
调整区间、添加瞬时事件、标签选择、备注、删除和撤销；编辑手势吸附到源帧时间戳，
保存的是整数微秒而非浏览器浮点 `currentTime`。

草稿在停止编辑约 800 毫秒后保存；持续编辑时另有最长 5 秒的强制保存上限（距本批
改动首次变脏 5 秒即保存，避免连续拖动使防抖永不触发）。提交前必须等待最后一次保存
确认。界面区分“编辑中、保存中、已保存、保存失败（可重试）、只读”等保存状态标签，
并以不同位置表达其余状态：租约丢失以只读提示“租约已丢失”给出，提交中以提交按钮
“提交中…”表达，已发布以提交成功横幅“已发布：源包 vN”表达。网络断开时
保留内存中的待保存事件并允许重试。离开前的守卫必须覆盖**页面内导航**：`beforeunload`
只在文档真正卸载时触发，Hash 导航（← 返回、episode 切换、侧栏导航、浏览器前进/后退）
都不触发它，只靠它会让“编辑后点返回”静默丢掉未保存草稿。因此应用内导航统一经同一
出口处理：先等最后一次保存确认（flush 成功即放行），保存失败时要求用户**明确确认放弃**
（取消则留在原地并给出提示），不能静默丢弃。租约续租出现瞬时失败
时，设计要求同样保留内存中的待保存事件，并可重新领取后继续保存。其他用户查看同一
episode 时只读并看到领取者及到期时间，不展示其未提交草稿。动效遵循现有
`web/src/styles.css` 的 HIG、减少动态效果与减少透明度约束。

## 8. 验收与实现顺序

先落后端共同契约与状态模型，再实现预览转换器和媒体流式读取，最后接入 Web 工作台。
每一步都由分布式引擎提供。验证矩阵：

- 标准 v3 共享视频跨文件、帧时戳边界、1 至 3 路相机、缺文件、坏元数据和不支持格式；
- 预览转换的取消、超时、重试、响应丢失后恢复、Manifest 上限及 Blob 引用保活；
- 同 episode 排他领取、过期接管、草稿乱序保存、标签停用、空事件提交与历史读取；
- 不同 episode 并发提交的自动合并、同 episode 冲突、版本发布前后故障与幂等重放；
- 媒体 200/206/304/416、真实 HEAD 长度、分布式引擎上的有界内存读取及项目隔离；
- 桌面和移动端视频可见性、同步播放、时间轴编辑、保存失败恢复和只读视图。

上述条目中的含糊项按下列方式验证：

- **同步播放**：同一 episode 的全部相机相对主时钟的 `currentTime` 偏差在校正周期内收敛。
  当前实现的校正阈值为 120 ms、校正周期 1.5 s，可作为参考；是否作为正式验收阈值
  待量化。
- **峰值内存与单块同阶**：对同一进程分别读取小文件与大文件、不同 Range 长度，请求
  期间进程新增常驻内存不随文件/Range 增大；接入层单块为 64 KiB。绝对内存上限待量化。
- **默认产物磁盘用量**：设计要求准备前估算并经容量检查；估算公式与阈值待量化
  （目前未实现，见“已知差异”）。
- **Manifest 上限**：创建工作区前与每次提交的检查按 §4.3；超限须返回 413 并附数字。

本文字段名以代码实际返回为准；对外契约的权威描述在 `docs/api.md`，二者须一致。
Worker 的 FFmpeg 与 LeRobot v3 解析库依赖见 `deploy/README.md`；预览转换的运维容量
说明（磁盘估算、预览专用超时）尚无，属待补。

### 实现状态（2026-10-08 评审）

已实现并有端到端契约测试 `python/tests/test_annotation_smoke.py` 覆盖的主路径（以下
“已实现”均指主路径，与设计不符之处见下一小节）：

- §3.1 能力识别、固定来源与准备（状态机、幂等键、惰性推进）；§3.2 预览包与媒体读取；
- §4.1 项目标签 CAS、§4.2 episode 租约/草稿/排他领取、§4.3 JSONL 与版本布局；
- §5 HTTP 端点（能力/准备/标签/历史/领取/续租/释放/草稿/提交/媒体）；
- §6 提交的单个 Raft apply 与幂等重放；
- §4.4 持久化：RocksDB 键与 Raft 命令（`engine/annotationrec.*`、`engine/command.*`）；
- §7 浏览器工作台（`web/src/pages/Annotation.tsx`、`web/src/annotation/*`）：顶部命令条、
  自适应相机网格（1/2/3 路桌面布局、移动端主画面 + 缩略预览）、共享时间轴与事件轨道
  （拖拽创建/平移/调端/瞬时标记/选中/撤销/缩放）、停止编辑 800ms 自动保存与 5 秒强制
  保存上限、提交前等待保存确认、页面内导航统一经守卫等最后一次保存确认（仅保存失败时
  要求用户确认放弃，`web/src/annotation/navGuard.ts`）。未持有领取时按指定版本读取
  该 episode 已发布事件并显示领取者与到期时间（只读视图，不展示草稿）；保存失败可手动
  重试；切换 episode/版本会释放旧领取并重建编辑会话。纯逻辑在
  `web/src/annotation/model.ts`，由 `web/test_annotation_model.mjs` 覆盖。

冒烟测试实际覆盖：能力识别（合法 v3 与无 `meta/info.json` 的不支持原因）、标签创建与
过期修订号 `label_conflict`、准备与同键幂等重放、READY 前领取被拒、经公开 Worker 接口
回报任务后的惰性 READY、领取/草稿保存、`draft_conflict`、`invalid_annotation`、提交与
同键重放、旧版本与新版本历史读取、同一用户重新领取轮换令牌且旧令牌写草稿得
`lease_conflict`、媒体 200/206/HEAD 与未知相机 404。**未覆盖**：`episode_conflict`、
`idempotency_conflict`、提交时 `label_conflict`、413（Manifest 容量、草稿超限）、空事件
提交、租约过期/续租/释放、媒体 304/416、第二个用户的排他领取（`lease_conflict` 的
`holder`）、FAILED 重试准备、Manifest 条目上限。预览转换器本身（LeRobot 解析库与
FFmpeg）不在冒烟范围内，由 `worker/tests/test_converters.py` 覆盖其纯逻辑部分。

预览转换器 `lerobot-v3-preview`（`worker/sp_worker/converters.py`）与媒体流式读取已实现；
真实运行需要 Worker 主机安装 LeRobot v3 解析库与 FFmpeg，部署依赖见
`deploy/README.md`。缺失时准备任务以明确原因 `FAILED`，不静默降级。

### 已知差异（2026-10-08 评审）

以下各项代码与本文设计不一致；设计正文保持不变，以设计为准，由代码修复后逐条删除。
这些项此前不得视为“已落地”。截至 2026-10-08 **第十轮，清单已清空**：原 23 条差异全部由代码
修复并逐条移除（最近两条：续租瞬时失败不再清除令牌/丢本地编辑、UI 续租间隔按服务端租约动态计算）。
注：§4.3 要求“创建工作区前”判定条目容量，但此时还没有预览索引、无法知道精确 episode 数；
实现用 `meta/episodes/**` 文件数作为**下界**（可靠不误拒），精确判定仍由 READY 后的索引与每次提交完成。

### 容量风险（待评估，不含数值）

以下不是“代码与设计不一致”，而是文档自标的**容量风险**，待量化后再决定是否优化，因此不随差异清单移除：

1. 预览索引读取仍为整读整解析（含逐帧时间戳数组，位于能力/草稿/媒体等热路径）；已加
   单次读取上限（服务端 `ANNOTATION_PREVIEW_INDEX_MAX_BYTES` 默认 8 MiB，超限拒绝并记
   `sp_annotation_preview_index_rejected_total` / `annotation.preview_index_too_large`；
   Worker 生成侧用 `SP_PREVIEW_INDEX_MAX_BYTES` 同值把关），但整读整解析的成本仍随
   episode 数线性增长，长期应改流式/分片索引；容量风险，待评估。
2. 版本膨胀：每次提交复制整份 Manifest 并产生新版本；容量风险，待评估。

### 扩展清单（2026-10-09 定稿）

契约来源见[标注数据契约](annotation-data-contract.md)（自旧方案 V2.1 抽取，节号不变）：

1. **上游 HDF5 内转前置与源时间戳口径**（§3.1）：`hdf5-to-lerobot-v3` Worker 转换器、READY 闸门、
   转换报告与 `hdf5_digest`/`lerobot_digest` 双摘要；禁用按 fps 重建时间轴。**已实现**（0-1…0-7；
   证据：`worker/tests/test_converters.py`、`python/tests/test_hdf5_internal_conversion.py`，
   以及真实 HDF5 → 派生包 → 标注的端到端链路）。
2. **JSONL v2**（§4.2、§4.3）：episode 记录、事件 `attrs`、v2 路径与惰性迁移、草稿校验与序列化同步升级。
   **已实现**（a1–a7；证据：`tests/unit.cpp` 的 v2 契约用例、`tests/engine_annotation_unit.cpp` 的
   `testAnnotationSubmitMigratesV1Entry`、`python/tests/test_annotation_smoke.py`）。
3. **审核记录与 `review` 上下文**（§4.4、§5、§6）：`submit` 的 `review`、`POST/GET …/reviews`、
   `invalid_review`/`qc_stale`、提交请求指纹与幂等键按接口隔离。**已实现**（b1–b6 与前置项 c1/c3；
   证据：`python/tests/test_annotation_smoke.py` 的带审核提交、`qc_stale` 与独立审核决策链路）。
4. **自动化 QC 链路**（QC 派生包见[标注数据契约](annotation-data-contract.md) §11.2；任务与 API 见 [HTTP API](api.md)）：QC Worker `lerobot-event-qc`、QC 派生包、`R01`–`R24` 规则字典。
   **已实现**（阶段 B：`worker/qc/` 规则/评分/判定/报告/缓存，转换器 `lerobot-event-qc` 与 §7.0
   任务创建闸门；证据：`worker/tests/test_qc.py`、`worker/tests/test_converters.py` 的 QC 转换器用例、
   `python/tests/test_qc_gate.py`）。
5. **人工审核流与抽检**（审核记录与 `review` 上下文见[标注数据契约](annotation-data-contract.md) §11.5；流转见[标注、质检与固定训练交付](annotation-quality-delivery-workflow.md)）：审核队列与优先级（Web 审核队列）、抽检比例与 Wilson
   置信上界（`worker/qc/sampling`、Web 抽检报表）。**已实现**（阶段 C；`review` 决策与 `POST …/reviews`
   在 A2-b 已完成）。

实现顺序与前置项见方案的 §11.8 与 §14。


## AI 候选导入实施增量（v1.1，2026-11-10，尚未实现）

[AI实施规格§10](ai-annotation-qc-design.md#10-人工导入拒绝与正式采纳)冻结新增ai-import和
ai-adoptions契约：逐项ACCEPT/ADJUST仅合并当前租约与revision保护的草稿，不逐条发布。
来源保存于服务端ai_sources侧记录，不向事件attrs或instruction.source塞入新自由字段。
既有claim/draft读取增量返回ai_sources，PUT draft可带ai_edit_reasons；删除/撤销/调整保留审计。
统一submit在cv10事务内同时发布、规则QC入队及记录实际提交事件的正式采纳来源；失败保留草稿。
同包另一集新提交不使当前候选过期，本集基准/相关标签语义或输入映射变化才拒绝采纳。
以上为待开发增量，当前v2 JSONL和历史测试结果不能作为该增量已实现的证据。
