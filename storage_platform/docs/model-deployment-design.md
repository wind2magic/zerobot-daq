# 模型部署验证设计：外部 Orin 部署结果回流与交接契约

**方案性质：外部 Orin 本地部署验证结果的回流、登记与血缘关联契约；部署执行不属于本平台待开发范围。**

> **范围修订（2026-11-24）**：Orin 本地部署执行（发布/运行时安装、systemd 服务、无动作自检、停机切换、回滚、掉电恢复、本地版本与状态导出）整体移出 storage_platform 待开发范围，由机器人侧物理隔离系统承担。平台只保留：部署验证结果的离线回流、文件接收校验、血缘登记/查询，以及与训练结果和主动学习/定向复采的关联。
>
> 本文保留的发布清单、外部命令接口、SOP、示例与 `JA-DEPLOY` 端侧验收，是**外部系统必须提交的交接证据要求**，不是本平台 backlog。平台不执行部署、不控制系统、不自动派单。

release、runtime、deployment、service_run 与线上实例的跨阶段绑定和验收以[数据闭环联合验收规范](data-loop-joint-acceptance.md)为准；文件接收、重复/冲突与摘要口径以[数据闭环公共交换契约](data-loop-common-contract.md)为准。本文负责外部部署记录的字段口径与回流要求。

**设计日期：2026-10-14。**

**文档版本：v1.2。**

**范围修订日期：2026-11-24。**

关联文档：[训练流水线设计](training-pipeline-design.md)、
[线上 Episode 回流设计](online-episode-feedback-design.md)、
[数据血缘追溯设计](data-lineage-design.md)、
[物理隔离闭环方案](isolated-data-loop-design.md)、[HTTP API](api.md)。

## 1. 目标与范围

外部 Orin 部署系统在机器人本体的 **Jetson AGX Orin** 上采用
**原生版本化运行环境 + systemd + 本地命令行工具**。
“发布”表示把可交付模型及依赖固定为一个可安装版本；发布、安装、服务启用分别记录，
发布成功不代表机器人正在运行该模型。平台不实现这些操作，只接收其验证结果与记录。
完整外部流程为：
**训练模型候选 → 外部完成 Orin 推理适配与验证 → 固定部署版本 → USB 导入
→ 校验安装 → 停机切换 → 启动自检 → 记录实际运行版本 → 导出记录**。

```mermaid
flowchart LR
    subgraph 外部 Orin 部署系统
        A[训练侧人工批准的模型候选] --> B[外部推理适配与 Orin 验证]
        B --> C[不可变部署版本与离线运行环境]
        C --> D[USB 导入、校验、安装]
        D --> E[操作员确认任务结束与控制交接]
        E --> F[停止旧服务、systemd 启动、自检与身份核对]
        F --> G[记录实际启用版本或一次回滚]
        G --> H[本地查询与部署记录导出]
    end
    subgraph 平台侧
        I[记录签收与文件校验]
        J[校验登记、血缘关联与主动学习接口]
        I --> J
    end
    H -->|外部导出 → 物理介质 → 人工签收| I
```

职责边界：

| 责任方 | 职责 |
| --- | --- |
| 外部训练系统 | 按训练设计交付模型候选、原生检查点、统计量、映射和训练来源 |
| 外部推理适配项目 | 准备 Orin 可运行产物、推理程序及离线依赖；提供加载验证、启动、自检和身份接口 |
| 外部 Orin 本地部署工具 | 导入与校验、环境/版本安装、服务生命周期、切换/回滚、状态与操作记录 |
| 操作员及外部控制系统 | 确认任务结束、停止使用旧模型输出；独立决定是否允许机器人使用新服务输出 |
| 存储平台 | 接收外部导出的部署验证记录与文件：人工签收 → 现有通用上传/读取 → 校验登记 → 血缘关联；不增加模型注册服务、发布页面或远程部署接口 |

推理算法、检查点转换、性能优化、传感器与控制桥接由外部项目负责。
外部部署系统不选择或承诺现成的 Orin 推理后端，也不支持热切换、集中多机编排或远程推送。
全链路查询及各端记录字段按[数据血缘追溯设计](data-lineage-design.md)的现有契约承接；
平台只做文件接收、显式导入和关联，不新增部署控制。
现有采集/遥操仓库不能当作已具备本文推理运行时；本文工具与运行时接口均属外部系统实现，不是平台待办。

## 2. 不可变发布版本与身份

### 2.1 发布单元

以下发布单元由外部 Orin 部署系统定版；平台只按这些身份/摘要接收记录，不创建或修改发布版本。
一个发布版本绑定：模型产物、所需基座及 tokenizer、LoRA 恢复方式、归一化统计、
DR02 输入输出映射、推理配置、推理程序和精确运行环境。
任何组成或启动/自检配置变化都生成新版本；不能修改同一版本下的文件或转指向“最新”依赖。
训练侧 JAX 原生检查点保留为来源产物，不能仅凭其在训练服务器可加载就认定可在 Orin 部署。

只有人工已批准的模型候选，经过外部目标环境适配和加载验证，并具备完整依赖后，
才可由外部系统定版为可启用部署版本。验证记录不是机器人任务成功或运动验收记录；
平台不据此自动批准发布或启用服务。

| 身份 | 含义与变化规则 |
| --- | --- |
| `candidate_id` / `run_id` / `snapshot_id` | 沿用训练侧身份，不因转换或重新交付而重命名 |
| `release_id` | 一个不可变部署版本，与 `release.json` 的实际 SHA-256 共同校验 |
| `runtime_id` | 精确推理程序、离线依赖和运行参数的版本；改变环境产生新身份及引用它的新 release |
| `transfer_id` | 一次 USB 交付；相同 release 可在不同批次重传 |
| `deployment_id` | 一台机器的一次启用、启动或回滚操作，不等同于 release |
| `service_run_id` | 一次实际服务进程启动；重启/回滚都产生新身份，关联主机 boot ID 和 systemd invocation ID |

自动回退产生新的子 `deployment_id`，以 `parent_deployment_id` 指向失败操作，
保留失败目标和恢复结果。旧 release 被恢复后仍使用新的 service_run_id，不能复用过去的运行记录。

### 2.2 交付目录与摘要范围

```text
transfer-deploy-20261014-001/
├── manifest.json                     # transfer、release/runtime 清单及目标机器人
├── releases/
│   └── release-dr02-pick-cup-20261014-001/
│       ├── release.json
│       ├── content-index.json        # 模型、配置及来源证据文件索引
│       ├── model-files.json          # 仅推理模型/基座文件的内容索引
│       ├── model/                    # 目标运行时能加载的实际产物，布局由其版本约定
│       ├── config/                   # norm_stats、DR02 映射及推理配置
│       ├── provenance/               # 候选批准、训练来源与必要依赖引用
│       └── validation/orin-load.json # 外部 Orin 验证记录
├── runtimes/
│   └── runtime-dr02-orin-001/
│       ├── runtime.json
│       ├── files.json                # 运行时文件、安装锁和全部离线依赖摘要
│       ├── compatibility.json        # 支持的目标环境及限制
│       ├── requirements.lock
│       ├── wheelhouse/               # 目标架构离线依赖
│       └── program/                  # 外部提供的推理程序与生命周期适配入口
├── checksums.sha256
└── README.txt
```

这是外部交付目录草案；不要求模型使用某个通用 `.pth` 后缀，也不声称平台或外部系统已有此打包工具。
`manifest.json` 最小字段为 schema_version、transfer_id、创建人/时间、目标 robot_id 列表、
所交付 release/runtime 的 ID、清单路径及摘要、所有携带文件的路径/大小/摘要清单引用。
`checksums.sha256` 覆盖实际携带文件，排除自身及可选签名；接收时核对实际文件集合。

`model-files.json` 枚举实际推理模型、所需基座文件的相对路径、字节数和 SHA-256；
其文件摘要称 `model_inventory_sha256`，与训练原生检查点索引摘要、release 清单摘要分别记录。
`content-index.json` 固定 model-files、模型文件、配置及训练来源证据；不包含自身、release.json 或验证报告。
`release.json` 再固定 content-index、runtime 清单和外部验证报告的摘要；
验证报告绑定 content-index、runtime 清单和实际设备清单，不能反向包含 release 清单摘要造成循环哈希。

共享基座/环境可按摘要复用。未随本批携带的依赖必须在清单明确列出，接收侧逐项验证已有相同内容；
不允许隐式引用本地目录或联网补齐。缺依赖可登记导入事实，但不能通过校验/安装/启用。

### 2.3 发布清单示例

以下 JSON 都是未来文件接口的结构示例，不是现有 API 或实测部署结果。
重复字符的 64 位摘要仅作格式示意，后续交付必须按实际字节计算；
示例所引用的证据、文件及版本必须在真实交付中补齐，不能把本文当作完整可运行包。

```json
{
  "schema_version": 1,
  "release_id": "release-dr02-pick-cup-20261014-001",
  "created_by": "model_owner_001",
  "created_at": "2026-10-14T04:00:00Z",
  "source": {
    "candidate_id": "candidate-dr02-20261014-001",
    "run_id": "run-dr02-20261014-001",
    "snapshot_id": "snapshot-dr02-20261014-001",
    "checkpoint_inventory_sha256": "4444444444444444444444444444444444444444444444444444444444444444",
    "approval_file": "provenance/candidate-approval.json"
  },
  "model_inventory": {"file": "model-files.json", "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
  "content_index": {"file": "content-index.json", "sha256": "8888888888888888888888888888888888888888888888888888888888888888"},
  "normalization": {"file": "config/norm_stats.json", "sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"},
  "io_mapping": {"file": "config/dr02-mapping.json", "sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},
  "inference_config": {"file": "config/inference.json", "sha256": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"},
  "runtime": {"runtime_id": "runtime-dr02-orin-001", "manifest_sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"},
  "target": {"architecture": "aarch64", "product": "Jetson AGX Orin", "compatibility_profile_id": "orin-validated-001"},
  "validation": {"file": "validation/orin-load.json", "sha256": "9999999999999999999999999999999999999999999999999999999999999999"}
}
```

DR02 映射沿用训练时的左臂 7＋左夹爪 1＋右臂 7＋右夹爪 1，关节 rad、夹爪 0–1、三路 RGB，
绑定相同归一化统计及正逆变换。目标运行时采用其他内部格式时，由外部适配记录转换过程和验证结果，
不得悄悄改变机器人动作语义。缺基座、统计量、映射或候选批准依据均阻断发布校验。

### 2.4 回流接收的最小身份与摘要闭包

平台不重算部署结果，只按组核对回传记录的身份/版本/摘要是否自洽，并保留缺项。至少固定：

| 组 | 必需固定项 | 组内校验 |
| --- | --- | --- |
| 交付批次组 | `transfer_id`、robot_id、创建/签收人及时间、manifest/checksums、文件清单（path/size/sha256） | 实际文件集合与摘要一致；同 ID 同内容幂等，异内容为 `CONFLICT` |
| 发布单元组 | `release_id` + `release.json` SHA-256、content-index/model-files 摘要、normalization/io_mapping/inference_config 摘要 | 各摘要按对应文件独立计算；任一缺失不视为完整发布版本 |
| 运行环境组 | `runtime_id` + runtime manifest SHA-256、files/compatibility 摘要、目标架构与兼容性 profile | runtime 与 release 引用一致；未验证组合不放宽为兼容 |
| 候选来源组 | `candidate_id`、`run_id`、`snapshot_id`、checkpoint inventory SHA-256、人工批准记录摘要 | 只有已人工批准的候选可绑定；缺失保持缺口，不伪造训练来源 |
| 实际运行组 | `deployment_id`、`parent_deployment_id`、`service_run_id`、boot_id、systemd invocation ID、`observed_at`、目标/previous release、install/readiness/switch 状态 | 服务实例必须与本次实际加载的 release/runtime 及模型/配置摘要一致 |
| 验证组 | 外部 Orin 加载验证报告摘要、设备清单摘要、自检输入/结果、验证人/时间 | 验证报告绑定的内容索引、runtime 与设备必须与发布组一致 |

`service_run_id` 缺失、探测过期、身份不符或回退未终结时，记录保留为缺口/失败，不自动补记成功，
也不以目标 release 或“最后确认版本”回填实际加载身份。重复/冲突规则沿用
[公共交换契约 §4](data-loop-common-contract.md#4-接收重复冲突与修订)。

## 3. Orin 环境与本地安装（外部系统）

本章是外部 Orin 部署系统的执行与证据要求；平台不安装依赖、不创建环境、不修改服务。

### 3.1 设备清单与兼容性

外部部署工具采集本机设备清单，并与外部已验证的兼容性清单逐项比对：

| 字段组 | 最小记录与校验 |
| --- | --- |
| 设备身份 | robot_id、设备型号/Orin 规格、aarch64 架构、系统启动 boot_id |
| 宿主机 | JetPack、L4T、操作系统、内核、驱动及 CUDA 运行条件的确切版本 |
| 推理依赖 | Python 版本/ABI、推理框架、依赖锁、目标架构离线库及程序版本 |
| 资源 | 实际内存、可用存储、功耗/性能模式；外部记录的资源要求与加载验证结果 |
| 验证 | 使用的模型/环境/映射摘要，实际设备清单摘要，自检输入与结果，验证人及时间 |

数值必须来自目标设备和外部验证，本文不预设 Orin 内存规格、JetPack 版本、固定帧率或加载耗时。
兼容性文件明确支持的精确组合；未验证组合不自动放宽为兼容。
宿主机变化后，旧兼容记录不自动继续有效，启用前重新核验；需要适配时由外部项目提供新版本。

`runtime.json` 示例：

```json
{
  "schema_version": 1,
  "runtime_id": "runtime-dr02-orin-001",
  "architecture": "aarch64",
  "install_prefix": "/opt/robot-model/runtimes/runtime-dr02-orin-001",
  "files_index": {"file": "files.json", "sha256": "6666666666666666666666666666666666666666666666666666666666666666"},
  "compatibility": {"profile_id": "orin-validated-001", "file": "compatibility.json", "sha256": "5555555555555555555555555555555555555555555555555555555555555555"},
  "dependency_lock_file": "requirements.lock",
  "entrypoints": {"serve": "program/serve", "probe": "program/probe"},
  "startup_timeout_s": 600,
  "stop_timeout_s": 60,
  "network_downloads": false,
  "motion_on_start": false
}
```

超时数值仅示例，实际由外部运行时的目标机验证确定并冻结，不能用作性能承诺。
启动期限涵盖加载、必要编译、自检与就绪；参数缺失时拒绝安装，不提供猜测性默认值。

### 3.2 本地目录与安装原子性

```text
/opt/robot-model/
├── releases/<release_id>/            # 校验完成的不可变版本
└── runtimes/<runtime_id>/            # 固定绝对路径中的独立运行环境
/var/lib/robot-model/
├── staging/<transfer_id>/            # 尚未提交的导入数据
├── assets/<sha256>/                  # 可选共享依赖，按内容摘要引用
├── device-profiles/                  # 实际设备清单与核验记录
├── installations/                    # 环境构建/版本安装状态
├── operations/<deployment_id>/       # 追加事件、失败原因与恢复记录
├── state/                           # 目标、最后确认版本与持久化切换事务
└── exports/<transfer_id>/            # 人工导出的记录批次
/run/robot-model/                     # 当前启动上下文与运行时探测，不作为持久化证据
```

导入先复制到 staging，核对文件集合、长度、摘要及引用闭包；文件路径须限制在对应包内。
同 ID 同内容识别为已存在并登记新交付，同 ID 不同内容标记冲突，禁止覆盖。
缺文件、损坏或兼容性失败均保留具体原因，不修改当前服务或现有可用版本。

安装原生环境时在 `install_prefix` 最终绝对路径创建，使用完整离线依赖和锁文件，
禁止复制 x86 虚拟环境、安装时联网、修改系统 Python 或自动升级宿主机驱动/CUDA。
虚拟环境可能绑定绝对路径，因此不能在别的路径创建后直接改名冒充可迁移安装。
构建中的目录保持未就绪状态；全部检查通过后，持久化安装成功标记才可供 release 使用。
失败目录保留为未就绪，修复/重建需人工处理，不能让部分安装被当作成功环境。
安装回执保存实际解释器/库版本、程序及依赖的可校验文件摘要；启用前复核，
目录或库内容变化后不能继续沿用原 installed 标记。日志、临时缓存和运行输出放在不可变目录之外。

模型文件完成校验后从暂存原子提交到不可变 release 目录；安装状态独立保存。
只有模型与环境全部安装、依赖完整、目标机兼容校验通过，才标记 installed。
容量不足时拒绝新安装，不自动删除当前版、回滚依赖或业务数据。

## 4. 外部本地工具与运行时接口

### 4.1 外部命令接口

程序名暂定 `robot-model`，以下是**外部部署系统**的接口约定；平台不实现这些命令，也不新增对应平台路由。
配置、清单和确认记录使用文件输入；命令输出可读摘要与结构化结果，不在参数/日志记录口令。

| 子命令 | 作用与必要行为 |
| --- | --- |
| `import` | 从明确的本地交付目录导入，登记 transfer、实际文件和重复/冲突/缺失项 |
| `verify` | 核对指定 release 的摘要、完整依赖、候选批准、外部验证和本机兼容性 |
| `install` | 安装指定 release 及离线运行环境；不会停止服务或自动启用 |
| `list` | 列出本地版本及 imported/verified/installed 状态、完整性和阻断原因 |
| `activate` | 指定 release、预期当前版本和控制交接记录，串行执行停机切换 |
| `start` / `stop` | 人工启动最后确认版本或停止当前服务；启动同样生成操作/启动身份并经过自检 |
| `status` | 联合本地记录、systemd 与运行时探测，区分目标、历史确认和当前实际加载状态 |
| `rollback` | 指定一个完整、兼容的本地旧版及交接记录，建立新操作，不直接改权重链接 |
| `recover` | 人工处理掉电/工具中断留下的未完成操作，记录核对、停止与恢复决定 |
| `export-records` | 导出本地状态快照、操作/启动记录、来源和校验清单到独立交付批次 |

修改服务状态的操作使用机器人级独占锁；导入和安装提交同样串行校验引用与状态。
`activate` 比较调用方指定的预期当前版本，避免操作员依据过期状态覆盖另一操作。
未完成切换存在时，只允许查询、导出、停止或 recover，不接受第二个启用/回滚事务。
已运行同 release 的重复启用不得隐式重启；显式重启/再次启动仍生成新 deployment 和 service_run 身份。

### 4.2 systemd 与外部运行时契约

外部服务单元拟为 `robot-model.service`，由外部部署系统创建；平台不创建或修改单元文件。
由固定启动器读取当前操作指定的 release/runtime 及启动上下文，通过精确环境入口启动，
不从可变的“latest”路径选择模型。systemd 跟踪整个进程组，停止时须确认模型进程与子进程全部退出。
推理服务不启用开机自启动，也不设置进程崩溃后自动重启；开机只保留最后确认版本等待人工启动。

外部运行时最小契约：

| 接口 | 必需行为 |
| --- | --- |
| 启动入口 `serve` | 接收 release 绝对路径与本次启动上下文；在指定原生环境运行，不联网补资源 |
| 内置无动作自检 | 加载实际模型/统计量/映射，使用固定测试输入验证可推理、维度和有限值；不向机器人发布动作 |
| 探测入口 `probe` | 返回 schema、boot/systemd invocation、service_run、deployment、实际加载 release/runtime 及其摘要、ready 和 selftest 结果 |
| 停止 | 响应正常退出请求；超时按冻结 stop_timeout 终止进程组，无法确认退出则报告失败 |

启动上下文提供预期身份；探测中的模型/配置摘要必须由已加载资源核对后报告，
不能只回显环境变量或磁盘目标指针。probe 不可用、结果过期、实例不符或自检未通过时均不算 ready。
不能仅凭 `systemctl is-active`、PID 存在或端口监听就记录模型加载成功。
部署工具创建 service_run_id 并传入运行时；运行时、操作记录和采集绑定必须引用同一实例。
实际加载的模型文件清单、统计量、映射及推理配置摘要须在完整加载记录中保存，
供后续血缘查询核对，不能只对外返回一个未落盘的目标版本字符串。
status 调用须发起本次实时探测，并确认返回的 service_run、invocation、boot 与当前实例相符，
探测超时/失败时不能复用上次 ready，须标为 unknown/faulted。

运行时启动和自检不得自动授予运动权限。外部控制桥未提供隔离启动/重新授权能力时，
该运行时不满足外部部署系统的启用契约；部署工具不直接控制关节，也不把停止推理服务视为机器人已安全停止。

## 5. 停机切换、失败回退与恢复（外部系统）

本章为外部 Orin 部署系统的执行规范与交接证据要求；平台不执行切换、回退或恢复。
实际 `service_run_id` 与加载摘要必须随记录回传；未见证据的成功声明不成立。

### 5.1 正常启用事务

1. 操作员确认任务结束、采集 episode 已结束、外部控制系统不再使用旧输出，
   形成带 robot_id、目标 release、预期当前版本、经办人、时间和本次 deployment_id 的交接记录。
   该记录是人工交接事实，不能声称工具已自动验证机器人安全状态；不得跨操作复用。
2. 获取独占锁，复核目标完整性/安装/兼容性及上一完整版本的可恢复性，
   持久化 `prepared` 事务，记录目标和 previous release/runtime。
   原有部署已存在但回滚依赖缺失时拒绝开始切换；首次部署明确 previous 为空。
3. 持久化 `stopping_old`，停止旧服务并等待整个进程组退出。
   无法确认退出时不启动新服务，登记失败并保留当前实际状态为待核查。
4. 持久化目标与 `starting_new` 阶段，为本次启动生成新的 service_run_id，启动目标服务。
   目标指针只表达启动意图，不能改写最后确认版本为成功。
5. 在 startup_timeout 内等待无动作自检完成及实时身份探测。
   核对 release 清单、模型索引、runtime、统计量、映射和推理配置摘要及当前进程身份。
6. 核验通过后，持久化 `committed` 与最后确认版本/实例，再报告启用成功。
   外部控制系统独立决定是否使用输出，工具不自动恢复运动。

状态事件和操作结果先写入持久化日志，再推进目标/确认记录；文件更新采用完整写入、同步及原子替换。
操作事件日志是权威依据，state 文件是可重建的汇总；加载/自检证据先持久化，再追加并同步 committed 事件。
记录中保留日志序号以识别过期汇总，不要求多个文件的替换天然具备跨文件原子性。
成功提交但响应丢失时，重试查询同 deployment_id 的结果，不生成重复启动。

### 5.2 自动回退与运行中故障

旧服务已确认退出后，新版启动失败、自检失败、身份不符或启动超时，
先停止失败服务并确认进程组退出，再最多自动尝试一次恢复 previous 完整版本。
恢复创建子 deployment 和新 service_run，重新核对依赖、兼容性、加载、自检与身份；
不能只恢复权重或复用过去的 ready 结果。

恢复成功时，原操作记为 `rolled_back`，当前实际版本为旧 release 的新启动实例；
恢复失败或无法确认新进程已退出时停止推进，记为 `recovery_failed` 或 `stop_unconfirmed`，由人工处理。
首次部署没有 previous 时，新版失败后停止并记为 failed，不虚构可回退版本。
子回退失败不再触发回退，禁止新旧版本循环启动；恢复旧服务也不恢复运动权限。

运行中服务退出、探测失败或外部报告异常时，当前 ready 失效并记录故障。
**外部系统不在运行中自动切换或重启模型**；操作员先处理任务/控制状态，再决定 stop、start 或 rollback。
即使仍有最后确认版本，当前进程不存在时也必须展示“未运行”，不能展示为正在使用旧版。

### 5.3 掉电与未完成操作

机器重启后不自动启动推理服务；/run 中状态视为失效，boot_id 变化使旧进程身份不再有效。
外部本地工具读取持久化事务，若发现未终结操作则标记 recovery_required。
先核对 systemd、实际进程/实例及最后持久化阶段，不凭目标指针补记 committed。

recover 由操作员在重新确认控制交接后执行：

- 明确尚未停止旧版且身份可核验时，终止未完成事务，保留旧版的真实状态。
- 已停止旧版或新启动阶段没有完整成功提交证据时，停止所有该服务的残留实例，
  选择 previous 完整版本恢复；首次部署无 previous 时保持停止。
- 自动回退子操作已启动/失败时，不再自动尝试另一版本；人工建立有来源引用的新恢复操作。
- 已有持久化 committed、但掉电后服务未运行时，只保留历史最后确认版本，人工 start 创建新实例。

不自动重放未完成的 activate，不把缺日志解释为成功；记录每次核对与人工恢复决定。

## 6. 状态、线上引用与记录导出（外部导出，平台接收）

### 6.1 本地状态示例

以下为外部部署系统导出的本地状态示例；平台只保存该导出文件并做校验关联。
状态分别表示安装事实、当前目标、历史最后确认、实际进程加载与操作结果。
以下假定所引用的真实依赖和外部验证均已补齐，表示一次成功启用后、尚未开启运动的本地观察：

```json
{
  "schema_version": 1,
  "robot_id": "robot_007",
  "observed_at": "2026-10-14T05:00:20Z",
  "desired_release_id": "release-dr02-pick-cup-20261014-001",
  "last_confirmed_release_id": "release-dr02-pick-cup-20261014-001",
  "installed": true,
  "operation": {"deployment_id": "deployment-robot007-20261014-001", "kind": "activate", "phase": "committed", "parent_deployment_id": null},
  "service": {
    "state": "ready",
    "service_run_id": "service-robot007-20261014-001",
    "boot_id": "00000000-0000-4000-8000-000000000001",
    "systemd_invocation_id": "11111111111111111111111111111111",
    "release_id": "release-dr02-pick-cup-20261014-001",
    "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "runtime_id": "runtime-dr02-orin-001",
    "runtime_manifest_sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
    "model_inventory_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "normalization_sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
    "io_mapping_sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    "inference_config_sha256": "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
    "ready": true,
    "selftest": "passed"
  },
  "motion_authorization": "external",
  "failure_reason": null
}
```

`installed` 关联本例目标版本，不表示所有本地版本已安装；list 逐 release 展示。
进程不在或身份无法实时核验时，service 为 stopped/unknown/faulted，ready=false；
加载身份字段不可拿 last_confirmed 值补齐，历史实例另行保存在操作记录中。
文件导出时的 observed_at 必须保留，离线副本不能冒充实时状态。

操作事件最小示例（不同阶段的完整检查结果另存于同一操作目录）：

```jsonl
{"schema_version":1,"event_seq":1,"deployment_id":"deployment-robot007-20261014-001","robot_id":"robot_007","at":"2026-10-14T05:00:00Z","phase":"prepared","operator_id":"operator_001","target_release_id":"release-dr02-pick-cup-20261014-001","previous_release_id":null,"handover_file":"handover.json"}
{"schema_version":1,"event_seq":2,"deployment_id":"deployment-robot007-20261014-001","robot_id":"robot_007","at":"2026-10-14T05:00:01Z","phase":"starting_new","service_run_id":"service-robot007-20261014-001","old_service_exit":"confirmed_not_running"}
{"schema_version":1,"event_seq":3,"deployment_id":"deployment-robot007-20261014-001","robot_id":"robot_007","at":"2026-10-14T05:00:20Z","phase":"committed","service_run_id":"service-robot007-20261014-001","probe_file":"ready-probe.json","selftest_file":"selftest.json","failure_reason":null}
```

每个操作目录至少保留：请求与预期当前版本、控制交接、源/目标清单摘要、设备清单、
阶段事件、systemd/进程身份、加载与自检记录、超时/退出/失败原因、回退次数及父子操作引用。
物理事件顺序以本机持久化序号与进程实例为准，不仅按可能校时变化的墙钟排序。

### 6.2 线上 episode 的实际模型身份

采集/控制桥在 episode 开始时，从实际被使用的运行时会话绑定身份，并在整个 episode 内固定。
不能读取磁盘目标 release 或“最后确认版本”后填作当前模型；
发生服务重启/版本切换时必须结束当前 episode，再以新身份开始，不能让同一 episode 混用实例。
episode 被禁止切换是外部集成前置要求，外部本地工具通过控制交接记录配合，不声称已有自动采集锁。
纯遥操作未使用模型时引用为空并说明原因；已有历史记录缺身份时明确缺失，不回填猜测值。

最小引用片段：

```json
{
  "model_version": "release-dr02-pick-cup-20261014-001",
  "model_sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
  "model_digest_scope": "deployment_model_file_inventory",
  "deployment_ref": {
    "identity_status": "verified",
    "identity_source": "bound_runtime_session",
    "release_id": "release-dr02-pick-cup-20261014-001",
    "release_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "deployment_id": "deployment-robot007-20261014-001",
    "service_run_id": "service-robot007-20261014-001",
    "runtime_id": "runtime-dr02-orin-001",
    "runtime_manifest_sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
    "bound_at": "2026-10-14T05:01:00Z"
  }
}
```

`model_sha256` 在此范围下是 model-files.json 的实际文件摘要，不是把多个权重摘要拼接，
也不等于训练检查点或 release 清单摘要。其他/历史摘要口径必须显式声明，不能直接跨口径比较。
这些配套元数据由外部集成和后续采集适配提供，不改写原始 HDF5；
采集器固定 result/control_mode 的限制及 P0 的异常完整回流规则保持不变。

### 6.3 导出记录与平台边界

外部 `export-records` 生成独立 transfer_id，包含 robot_id、observed_at、当前状态快照、
操作及服务启动记录、release/runtime 清单与来源引用、设备/验证证据、文件清单和 SHA-256。
无需再次携带全部权重；未随记录导出的依赖标明保留位置和摘要。
记录可独立通过 USB 交付，也可作为线上反馈批次的辅助文件。

部署记录接收链固定为：**外部导出 → 物理介质/人工签收 → 平台经现有通用上传保存文件 →
按现有血缘契约显式导入、校验登记与结果关联**。
平台不开发自动解析、状态聚合、模型注册或部署控制，也没有专用部署记录路由；
不因收到记录就推断机器人当前仍运行该版本。
部署验证结果可按现有契约与训练结果关联，供主动学习/定向复采人工规划引用；
平台不据此自动生成标注、复采或部署任务。
平台、训练侧保存的状态均是最后一次导出观察；本地部署历史查询仍在机器人上进行，
平台集中血缘查询按[血缘设计](data-lineage-design.md)现有契约执行。

### 6.4 血缘记录交付责任

发布适配方及部署工具的字段、时机和缺失处理见[血缘设计 §4.5](data-lineage-design.md#45-发布适配方与部署工具)，
推理程序见[§4.6](data-lineage-design.md#46-部署的推理程序)。外部适配需保存原生检查点到部署产物的转换来源、
程序/配置版本与 Orin 验证引用；运行时保存启动、实际加载/自检/就绪及故障事件。
完整身份保存在会话记录中，episode 引用实际被使用的会话，无需每帧重复整套训练来源。
掉电或强杀缺少正常退出事件时，监督器可记录观察事实，不能伪造运行时主动退出日志。
记录可独立摆渡、乱序关联；缺少字段时保留缺口。平台按现有血缘契约接收和查询，
不增加远程部署、自动禁用或运行故障自动更换模型行为。

[血缘实施规格v1.4 §9–17](data-lineage-design.md#9-首版闭环权责与公共规则)与
[离线交换样例](examples/lineage-v1/README.md)定义平台解析/查询能力及 cv=11 契约；
当前实现与验收边界见[血缘实施状态](lineage-implementation-status.md)，不得据此宣称部署记录已有专用解析器。
发布/推理端通过移动介质交付固定文件，平台经现有上传保存后显式导入；不改变本文平台文件保存的部署基线。
文件清单必须随批携带，权重可留在隔离机；清单校验不能证明未携带权重的字节已核验。
来源声明、批准、适配、部署目标、实际加载及 episode 会话绑定分别建关系，缺哪一段就显示缺口。
平台不依赖主动学习计划或采集任务管理即可接收部署记录；集中报告仍只代表已收到的历史观察。

## 7. 人工 SOP 与保留管理

以下是外部 Orin 部署系统的执行与交接证据 SOP；平台只执行步骤 9 的接收、校验登记与血缘关联，
不执行步骤 1–8 的部署操作，也不把这些操作列为平台待办。

| 步骤 | 操作与产出 | 失败处理 |
| --- | --- | --- |
| 1. 准备发布 | 外部项目准备候选批准、目标产物、完整原生环境、兼容及加载验证，冻结 release/runtime | 缺验证/依赖不交付为可启用版本 |
| 2. USB 导入 | 登记交接人、介质、transfer；暂存并逐文件校验，核对目标机器人 | 缺失/损坏待重传，同 ID 异内容登记冲突 |
| 3. 校验安装 | 核对本机环境与清单，在固定前缀安装离线依赖，验证完整后标为 installed | 未完成环境不就绪，现有版本不变 |
| 4. 控制交接 | 确认任务与 episode 已结束，外部控制桥不使用旧输出，填写本次交接记录 | 不能确认则不执行切换 |
| 5. 停机启用 | 取得锁、写事务、停止旧进程、启动新实例、自检并核对实际身份 | 新版启动失败按 §5.2 最多一次回退 |
| 6. 启用后使用 | 查询 ready 与实际版本，外部控制系统独立授权使用；按任务记录操作员结果 | 运行故障记日志，由人工处理，不自动换模型 |
| 7. 状态导出 | 导出状态/历史、来源及校验清单，保留观察时间并生成独立 transfer_id | 文件问题重导出，不覆盖原操作历史 |
| 8. 人工清理 | 列出待删版本、环境和共享资产的全部引用，记录原因/经办人/时间后执行后续清理工具 | 任一保护引用存在时拒绝删除 |
| 9. 平台签收登记 | 核对介质/摘要/引用闭包，经现有通用上传保存，按血缘契约导入并关联 release/runtime/deployment/service_run | 摘要不符、同身份异内容、依赖或身份缺失保留缺口 |

部署版本、环境、权重和操作记录由外部人工保留，**不套用机器侧原始 episode 的 90 天期限**。
当前正在运行/目标/最后确认版本、未完成事务、自动回退所需 previous 版本及其完整依赖均受保护。
清理共享资产先复核所有保留 release/runtime 引用；不能按目录年龄或复制到 USB 状态自动回收。
操作/启动记录和已导出证据按人工保留约定独立管理，不随删除权重顺带清空。平台不代管外部版本目录。

## 8. 后续验收与实施状态

部署记录套用联合验收规范 §14.4 的字段模板；`JA-DEPLOY-001` 至 `JA-DEPLOY-004` 是
**外部端侧验收证据要求**，由外部 Orin 系统执行并提交，不构成本平台待办。
安装、自检、切换和回退结果只有在实际 `service_run_id` 与加载摘要可核对时才形成外部完成证据；
平台接收时另核对这些记录与文件清单、候选批准和训练来源的引用一致性。

平台接收侧只核对：记录是否携带 §2.4 的固定身份/摘要、文件是否与清单一致、
candidate → run → snapshot → release/runtime → deployment/service_run 是否可串成一条引用链。
缺失、冲突或不可读的段保留为缺口；端侧验收记录不能替代平台文件校验。

下表是外部后续验收要求，不是已执行的工具、模型或真机测试，也不是平台开发 backlog。

| 场景 | 预期结果 |
| --- | --- |
| 缺文件、内容损坏或未登记文件 | 校验失败，不能 installed/启用，登记具体项与重传 |
| 重复导入/版本冲突 | 同 ID 同摘要复用；同 ID 不同内容拒绝覆盖 |
| Orin 架构/JetPack/L4T/CUDA/Python 不匹配 | 拒绝安装或启用，不在线升级宿主机绕过 |
| 缺基座、tokenizer、统计量或映射 | 阻断完整性校验，不使用默认资产补位 |
| ARM64 离线依赖不足/仅提供训练虚拟环境 | 安装失败，不联网补齐，不标记环境就绪 |
| 候选已批准但未通过目标 Orin 加载验证 | 不作为可启用部署版本 |
| 旧进程或子进程未退出 | 不启动新实例，不声称切换成功 |
| systemd active 但模型未加载/身份不符/探测过期 | 不记录 ready/committed，不回显目标身份充当事实 |
| 启动超时/自检失败 | 停止失败实例后最多一次恢复完整 previous 版本 |
| 自动回退成功 | 原操作 rolled_back，恢复操作有父引用，旧 release 生成新 service_run |
| 回退失败/失败进程无法确认退出 | 停止推进并保留故障，不循环重启或启动第三个实例 |
| 首次部署无旧版 | 启动失败后保持停止，previous 为空 |
| 切换中掉电/工具中断 | 未终结事务 recovery_required，人工核对恢复，不自动补记成功 |
| 已提交后掉电重启 | 保留历史最后确认版本；当前 stopped，人工 start 新实例 |
| 运行中服务故障 | ready 失效、记录故障，不自动替换模型或恢复运动 |
| 两个并发切换/预期当前版本过期 | 独占锁或版本核对拒绝冲突操作 |
| episode 引用了预期配置而非实际会话 | 记录不通过身份验收，缺失显式注明，不猜测回填 |
| 清理当前/回退依赖或共享文件仍被引用 | 拒绝清理，不按 90 天自动删除 |
| 导出部署历史 | 能关联候选、训练快照、release/runtime、deployment、service_run 与观察时间 |

| 能力 | 本阶段状态 |
| --- | --- |
| 存储平台文件上传/读取 | 可复用现有公开 API，模型相关文件按实际文件契约保存，不增加新 API |
| 平台文件保存、血缘导入/查询 | 可复用现有公开 API 与 cv=11 契约；验收边界见血缘实施状态，不宣称部署专用路由 |
| 部署验证记录回流登记 | 通过外部导出、人工签收、现有上传 + 显式血缘导入完成；无专用解析/状态聚合 |
| Orin 推理产物与运行时生命周期接口 | 外部系统责任，平台不实现，不视为现有采集器已具备 |
| 本地导入/校验/安装/版本查询工具 | 外部系统执行，平台范围外 |
| systemd 启动器、自检/探测整合、停机切换和一次回退 | 外部系统执行，平台范围外；平台不创建服务单元 |
| 持久化事务、掉电恢复、状态导出及 episode 身份绑定 | 外部系统执行，平台仅接收导出记录 |
| 平台模型注册/发布 Web/远程部署/集中多机管理 | 范围外 |
| 全流程血缘查询 | 按现有血缘契约提供；本部署方案仅交付必要记录，不新增部署控制 |

本阶段只检查文档一致性、本地链接、示例语法和现有接口边界。
不开发部署工具、不修改服务配置、不安装依赖、不运行模型，也不执行无关构建测试。
平台侧只验证接收映射与关联字段，不执行外部端侧验收。
