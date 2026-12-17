# 平台 CLI

在源码的 `storage_platform/` 内执行 `python3 -m pip install -e .`，或在发布包根目录安装 `./python`。`sp` 与 `python3 -m sp_cli` 使用同一入口。运行 Worker 的环境另安装 `./worker`，停机管理需要能执行 `storage-server`。

| 入口 | 运行位置与用途 |
| --- | --- |
| `sp auth`、`sp status`、`sp <业务域>` | 连接运行中的平台，执行账号会话、文件传输、数据包、转换、标注、质检、训练、血缘、采集、反馈、主动学习或 AI 操作。 |
| `sp admin` | 使用管理员程序会话进行在线管理。 |
| `sp offline` | 执行本机停机管理和离线制品操作，包括反馈固定引用迁移的试运行。 |
| `sp worker conversion`、`sp worker ai` | 在 Worker 所在主机启动任务处理进程，使用对应 Worker 的凭据和配置。 |

用 `sp --help` 查看命令组，用 `sp <业务域> --help` 查看操作，再用操作的 `--help` 查看参数。服务端仍按当前项目、账号权限、功能开关、版本和状态校验每次请求。HTTP 字段和错误码见 [API 契约](api.md)。

当前 HTTP 注册表有 183 条操作员路由和 8 条 Worker 协议路由。前者都有具名命令，后者由对应的 Worker 进程执行。节点间复制 RPC、后台自动维护循环和部署主机生命周期各沿用自己的入口。[覆盖检查](../python/tests/test_sp_cli_coverage.py)会在 HTTP 注册表变更时检查命令是否同步更新。

上传并登记固定训练回流与库存后，可用 `sp active-learning recollection-preview --body-file preview.json` 计算定向建议。正文固定 `feedback_ref`、`input_artifact`、`inventory_id`、`policy_ref`。预览需要当前项目的数据管理和训练交付权限，返回逐组建议或证据缺口，不创建计划或占用额度。[训练回流与复采设计](active-learning-recollection-design.md#5-平台接口和复采交接)

复核建议后，用 `sp active-learning plan-create --body-file plan.json` 承接一个分组。正文中的 `proposal_ref.preview` 取自 `preview.json`，`proposal_ref.proposal_digest` 取自响应中选中的 `groups[].proposal_digest`。服务端重跑预览后区分 `recollect_demo`（复采，cv=41，`recollection_target` 为正、`annotation_quota` 为零）与 `annotate_existing`（待标注，cv=43，`annotation_quota` 为正、`recollection_target` 为零且无 `instruction`）；客户端不能自选类别。能力位 `recollection_proposal_enabled`（cv=41）和 `recollection_annotation_proposal_enabled`（cv=43）分别控制两类承接；计划详情/导出另带 `recollection_work_items`（明细最多 128 条，扫描超限或不可读时 `unavailable` 失败关闭）。用 `sp active-learning plan-confirm` 确认，再把已确认版的 `plan_ref` 放入 `sp collection create` 的 `source`；待标注提案只冻结候选，不创建采集任务。任务确认后可用 `sp collection order-create` 建执行单，结项后用 `sp collection plan-feedback-template` 和 `sp collection plan-feedback-create` 回写计划；提案计划取消前须结清全部采集任务与结项反馈。[API 契约](api.md#主动学习)

机器人侧已记录尝试后，用 `sp offline feedback recorder-facts --attempts attempts.json --output facts` 生成离线事实。`--attempts` 必须显式给出每次尝试的 `robot_id`、`collection_batch_id`、`attempt_index`、`recording_status`、`started_at`/`ended_at`/`retention_expires_at`、`priority`，`events` 显式给出（省略即空）；`--control` 提供观测切换与 producer 声明覆盖，只有完整覆盖整个尝试且首个切换不晚于 `started_at` 才记 `coverage=complete`/`whole_episode=true`，否则记 `partial`/`unknown`；`--session` 提供绑定到该尝试的固定运行时会话，缺失或未绑定写 `identity_status=missing`；`--operator` 单独提供操作员结论，尝试索引不得自带结果字段。输出带 `verification.status=producer_declared`、`platform_confirmed=false`，不推断身份或结果，随后用 `sp offline feedback pack` 打包。[事实与统计口径](online-episode-feedback-design.md#离线事实适配和线上尝试聚合)

接收方可对多个已核验批次运行 `sp offline feedback aggregate --bundle <目录> --window-start <起点> --window-end <终点> --json`，也可加 `--facts` 和可选的 `--expected-roster` 核对漏供尝试。聚合必须给出固定左闭右开时间窗；只汇总 producer 声明事实，报告标 `producer_declaration_only=true`、`producer_identity_verified=false`、`eligible_for_auto_recollection=false`，仅作诊断，不自动触发主动学习复采，也不提升为平台确认。

## 在线会话

```bash
export SP_ENDPOINT=http://127.0.0.1:8080
sp auth login --username alice
sp auth session
sp auth project --id "$project_id"
sp status ready
```

交互登录读取隐藏输入，脚本可通过标准输入或 `--password-file` 提供密码。会话文件保存服务器签发的短期程序会话，并绑定服务地址。`--session-file` 或 `SP_CLI_SESSION_FILE` 可选择独立会话文件，适合为不同服务、用户或项目分别登录。项目切换会修改服务端会话，同一会话文件上的命令会串行执行。若切换结果无法确认，重新登录后再选择项目。并行处理不同项目时，为各项目分别登录，避免把同一会话复制到多个文件。完成后用 `sp auth logout` 登出。

命令行选项 `--endpoint` 和 `--session-file` 放在业务域之前。在线命令直接连接指定地址，使用默认 TLS 信任链，不读取环境代理或 `.netrc`。配置了独立监控凭据的服务用 `sp status metrics --metrics-token-file <文件>` 读取指标。

## 在线操作

- 路径参数以命令选项传入。用 `--query NAME=VALUE` 传查询参数，例如 `--query limit=20`。分页读取响应中的 `next_cursor`，在下一次调用中通过 `--query cursor=...` 传回，保留原筛选条件。
- JSON 请求使用 `--body-file PATH` 或 `--body-file -`。含密码、明文令牌、模型密钥或租约令牌的请求应从私有文件或标准输入提供。
- 服务端要求幂等键的写入可用 `--idempotency-key`。脚本在请求结果不明时，应复用同一个键及原始正文。状态冲突后先读取最新状态，再决定下一次操作。
- 在线签发 AI Worker 凭据和领取标注租约时，用 `--secret-output` 在当前账号控制的目录中指定新文件。AI 凭据文件可以直接用于 `sp worker ai --session-file`。标注租约文件保存租约和草稿，把租约字段放入后续请求正文。
- Blob 和标注媒体支持按字节读取。上传和校验下载可使用 `upload file`、`upload resume`、`blob download` 和 `package download`，由 SDK 处理断点和完整性校验。

以下命令分别上传文件、创建包与版本、提交清单并发布，最后下载已发布版本。将上一步返回的 `blob.blob_id`、`package_id`、`version` 和 `manifest_digest` 用于后续操作。

```bash
sp upload file --input capture.mcap
sp package create
printf '%s\n' '{"expected_parent_version":0}' |
  sp package version-create --id "$package_id" --body-file -
printf '{"entries":[{"path":"raw/capture.mcap","role":"raw","blob_id":"%s"}]}\n' "$blob_id" |
  sp package manifest-set --id "$package_id" --version "$version" --body-file -
printf '{"manifest_digest":"%s"}\n' "$manifest_digest" |
  sp package publish --id "$package_id" --version "$version" --body-file -
sp package download --id "$package_id" --version "$version" --output ./download
```

上传状态与程序会话和项目关联。仍在原会话时可从本地记录恢复。会话已过期时，重新登录并选择原项目，使用明确的上传 ID 和原文件恢复。

## 停机管理与本地制品

按部署手册停机或准备空数据目录后，通过 `STORAGE_ROOT` 指定实例数据目录，并通过 `SP_SERVER_BIN` 或子命令的 `--server-bin` 指定服务端二进制（发布包根目录可用 `SP_SERVER_BIN="$PWD/storage-server"`）。新实例先创建项目，再用 `sp offline bootstrap-admin` 引导首个管理员。停机写入的管理操作在节点下次启动后由 Raft 处理，返回的 `QUEUED` 表示已经入队。状态核对和集群操作见 [分布式运维](distributed-operations.md)。

```bash
sp offline project create --name demo
sp offline bootstrap-admin --username admin --project "$project_id" --write
sp offline inspect-state
sp offline audit-manifests
sp offline backup --output /srv/sp-backup/node-1
```

`sp offline` 也提供备份验证、恢复、快照重建与修复、项目键空间迁移、队列诊断及冷导出。`sp offline collection`、`sp offline feedback` 和 `sp offline lineage` 可以处理离线交接制品。联网发布和接收用 `sp collection publish-capture`、`sp feedback receive` 和 `sp feedback migrate-pins --apply`，它们使用 `sp auth` 当前会话及项目。

Placement 迁移仍以 `sp-admin placement migrate`（停机入队）与 `sp-admin placement status`（停机只读）为准；手动迁移不受自动放置配置影响。自动 Placement 默认关闭，开启方式是设置服务端 `PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC>0`，由 Leader 维护循环驱动，没有在线“立即开始”的 CLI 入口。容量采样只经节点间 Membership RPC，不提供任意外部可控的容量/CPU 指标端点。

停机签发旧项目令牌时，用 `sp offline token issue --project "$project_id" --secret-output <新文件>` 保存一次性明文，命令输出仅保留回执。`migrate-state` 用于当前引擎的项目记录键空间迁移；旧后端的数据迁移仍无实现。仓库内的 [HDF5 离线数据准备工具](../tools/README.md)可按其独立入口运行。

训练交付可在服务在线时冻结训练快照，用 `sp training snapshot-download --id "$snapshot_id" --output training.zip` 获取证据暂存包。解压后，在停机节点用 `sp offline export-training --input <暂存目录> --output <交付目录>` 校验并组装固定交付物。[训练交付导出](distributed-operations.md#训练交付导出sp-admin-export-training)

## Worker

转换 Worker 管理领取、续约、完成和失败回报。AI Worker 使用项目专用凭据领取任务、确认调用许可并回报结果。两个入口保留各自的启动参数和密钥文件要求。按项目现有部署方式管理进程和服务生命周期。[Worker 运维说明](../worker/README.md)
