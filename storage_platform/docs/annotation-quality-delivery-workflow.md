# 标注、质检与固定训练交付

更新：2026-10-23。本文是当前代码的流程契约；真实数据规则准确性、跨机器部署验收与训练执行另行验收。
实现分为权限、提交检查、人工返工、训练交付四个依赖主题，验证记录见本文末尾。

> **后续规则设计（2026-10-24，主体已实现）**：[已提交标注的多模态质检设计](annotated-multimodal-qc-design.md)补充三路视频、关节与夹爪检查、证据覆盖、已知数据限制和审核界面。它复用本文流转，新增规则／报告／审核语义须独立版本化；本文cv=7及已有验证记录不能作为新增设计的实施或准确性证明。

## 对象与职责

质检对象是「项目 + 数据包 + 集号 + 一次已提交标注」，不是整个包的最新版本。
未提交及草稿不进入正式质检；同包另一集的新提交不会使本集已绑定报告过期。
自动检查提供机器意见，人工确认决定去向，训练准入再独立判断用途。
所有当前状态、轮次、执行任务、修改回应、审核、证据与清单均由 Raft 状态机持久化。
Gateway 只翻译协议；Worker/Web 只调用公开 API；不借此搬迁或拆分原引擎文件。

## 权限与登录

六项权限：`data.read`（查看）、`data.manage`（管理）、`data.convert`（转换）、
`annotation.edit`（标注）、`quality.review`（审核）、`training.deliver`（训练交付）。
任一非空授权隐含查看。旧 `can_write=false` 对应查看，旧 `true` 对应六项权限；
显式空数组撤销项目授权。兼容字段仍返回，新的页面使用 `permissions`。
管理员可以访问所有现有项目并拥有全部权限；用户管理、项目授权、撤销登录只允许管理员。
最后一个可用管理员不能被停用或降级。已有用户创建、停用、撤销会话能力继续复用。

每个请求重新读取有效用户/会话/项目授权；启用权限集合或质检流程后，写入命令还携带
请求者与会话摘要，在 apply 时再次核验，覆盖请求发起后被撤权的交错。
领取用途区分标注和审核，续租/释放复用排他租约。审核权限允许自审，保存双方身份及
`self_review`；自审有效，但沿用抽检统计的自审排除规则。

## 状态与操作

| 状态 | 用户看到什么 | 可进入的下一步 |
| --- | --- | --- |
| UNSUBMITTED | 未提交／草稿 | 领取、保存、提交质检 |
| QC_QUEUED | 第 N 轮自动检查排队中 | Worker 领取 |
| QC_RUNNING | 自动检查中、进度、已提交版本只读 | 完成或执行失败 |
| QC_FAILED | 检查未完成及原因，不能称为不合格 | 审核人员重试本轮执行 |
| AWAITING_REVIEW | 待人工确认、机器意见、问题与视频定位 | 合格／退回／进一步确认／隔离 |
| APPROVED | 质检合格，另外显示训练资格与阻断原因 | 选数；新标注提交；发现质量问题重新处理 |
| RETURNED | 退回修改；有草稿时显示修改中、尚未重新提交 | 修改回应、新提交或申请进一步确认 |
| NEEDS_CONFIRMATION | 待进一步确认 | 人工领取，明确原因后审核、转交返工或复检 |
| QUARANTINED | 已隔离、原因与影响清单，阻断返工和训练 | 说明原因解除隔离，再完整检查和人工确认 |

机器字段 `machine_decision=PASS/REVIEW/REJECT` 不等于人工 `review.decision`。
人工决定为 `ACCEPT/RETURN_FOR_EDIT/ESCALATE/REJECT_DATA`；普通标注错误使用退回修改，
隔离用于确认原始数据不可用。机器 REJECT 无法直接批准；先核实、修复或纠正依据后复检。
审核台中的规则问题是自动检查提示，不是人工审核结论；界面必须明确标出来源。人工 `ACCEPT` 逐条覆盖已提交事件，记录语义、起止、手臂核对及依据。旧 R14/R20 提示（必需事件缺失、未绑定标签）不代替逐段核对；标签映射缺失时，阶段事件缺失提示不能单独证明对应动作未发生。
退回、疑难、隔离、转交及解除隔离必须填写原因。连续三次返工仍未解决转进一步确认，
不自动隔离；人工明确处理后才能继续。确认合格重置连续返工计数。

### 返工与页面

标注入口有待标注、我的返工、公共待领取、已提交；审核入口有待人工确认、待进一步确认、
已合格、退回修改、已隔离、检查异常。列表、数量、进度与可执行动作来自后端。
未准备工作台的数据仍从数据包详情准备；准备完成后出现在待标注列表。

默认退给最近标注人；停用或失去标注权限的接收人在查询/领取时按公共任务处理，领取后保存
新的接收人。质检人员可转交并使旧领取凭据失效。不能抢占其他人的有效租约。
返工详情保留退回人、时间、轮次、版本及逐项问题；支持人工补充事件和视频位置。
「保存草稿及修改回应」先保存标注草稿，再保存修改说明和逐项回应。未保存失败时保留本地内容，
重新进入可恢复已经确认保存的草稿和回应。提交时后端要求每项回应与修改说明齐全。

复检保留上一轮问题和回应，显示「已提交修改，等待复核」，不能自动标为已解决。
修改前后对照读取上一轮被退回版本与当前编辑内容；人工合格时必须逐项填写核实或误报依据。
轮次视图与不可覆盖的审核记录、动作时间线共同保留历史。切换项目/轮次后的迟到响应不能覆盖当前界面。

## 提交、执行与报告

新提交命令 `submit_annotation_episode_v2` 使用 cv=7。发布标注版本、创建轮次、加入转换队列、
清理草稿租约及保存幂等结果在一个 WriteBatch 中完成。提交响应包含 `workflow`，其中有
`submission_id/annotation_version/annotation_digest/round/revision/task_id/state`。
同一 Idempotency-Key 同内容重放原响应；响应丢失后用原键重试，不再由浏览器补发检查。

复用 `lerobot-event-qc`，输入版本固定为本次提交版本，`parameters.episodes=[本集]`。
任务记录固定规则/提取器/本体/profile 版本与 `quality_workflow_defaults_v1` 配置身份，
报告保存有效绑定、模板和 profile。当前首版使用内置默认配置；未绑定的标签仍由既有 QC 提示，
不把未配置标签含义猜测成确定的动作规则。Worker 若不能提供指定版本则执行失败。

执行失败不等于质量拒绝；重试增加 attempt 并保留旧执行任务，不增加标注返工轮次。
服务端在进入 Raft 前读取报告字节、核验对象 SHA-256、报告/结果包来源、source_task、
输入清单摘要、唯一目标集、标注摘要、索引与单集结论、规则版本。apply 只处理确定记录，
不读取本地报告。旧任务只更新自己的执行记录，不能覆盖当前 task_id/round 对应的流转。

## 训练准入与固定清单

质量合格与适合训练分别判断。首版要求已提交标注成功，人工确认成功、整集纯遥操作，
指令及英文已核实、来源明确，采集批次、任务、场景、机器人和必要版本完整。
标注人可保存训练信息，审核人确认来源证据并由服务端记录确认者、时间与当前标注/QC 绑定。
确认控制证据时检查本项目已发布版本、真实文件及摘要；不能用任意路径代替证据。
失败、部分成功、结果不明可以质量合格，但不能进入此成功示范训练。
机器 REVIEW 经人工逐项确认可用仍保留 REVIEW。不加固定分数阈值，也不新增回放硬门槛。

训练页有可选数据、条件未满足、选数草稿、已冻结清单。按任务/场景/机器人/批次筛选，
选数草稿不改变质量状态。冻结在 apply 内重新核验全部成员；不满足时整次拒绝并返回
`details.blockers`，成员和草稿保留，页面逐集显示原因，不悄悄删数据。

清单固定成员、原始/派生/标注/质检和控制证据版本、报告、人工记录、确认依据、用途、选择条件、
规则版本、划分和校验摘要。版本证据需为本项目 PUBLISHED 且对象仍 committed。
原始文件按转换报告逐集映射；多 HDF5 缺映射时阻断，不能随意取第一个。

批次与同源 HDF5 SHA-256 合并为不可拆组，历史批次和来源组归属持久化并沿用。
新组按 SHA-256("42\\n" + 组号) 排序，以80%/10%/10%目标缺额分配；相同缺额按 train/val/test
顺序决胜，并为剩余空集合预留组。少于三个独立组、历史同源归属冲突、无法形成三个非空集合
都阻断冻结。比例是目标，不能拆开同源组凑比例。

冻结后仅允许追加停用信息，原 manifest_digest 和文件内容不变。修改需复制新草稿。
正常新标注不改旧清单；针对引用版本发现质量问题时自动停用受影响清单。
被引用版本永久保留引用保护，停用不解除保护；删除在 Raft apply 内返回409
`referenced_by_training_snapshot`。已发布版本继续通过现有引用闭包保护 Blob/块 GC。

**停用时间（2026-11-10 整改，cv=9）**：首次停用写命令 `now_ms` 到 `withdrawn_at_ms`；已停用且
时间有效时保留原值（重复撤回不重置保留期）；时间缺失/非正时按本次命令时间保守补录并在
撤回历史标记 `retention_restarted=true`。手动 `snapshot-withdraw` 与自动停用共用同一 helper，
非冻结清单或非法命令时间不产生部分写入。

**清单身份（2026-11-10 整改，cv=9）**：创建清单同批写入
`training/snapshot-id/<project>/<id>` 身份记录（RESERVED/PURGED），不随幂等 TTL 回收；
缓存回收后同键重发返回 409 `snapshot_exists`、410 `snapshot_purged`、
409 `idempotency_conflict` 或 409 `snapshot_identity_inconsistent`，绝不覆盖已有清单。
首次以 cv=9 purge 旧清单时同批生成 PURGED 身份，未知创建指纹显式记为 null。

下载的是确定性 ZIP 暂存目录：snapshot.json、splits.json、instructions.jsonl、manifests/、
evidence/、transfer.json、checksums.sha256。大文件仍由停机 `sp-admin export-training` 物化。
在线快照标记 `immutable=true`，导出必须逐字节保留 snapshot、splits、instructions，不能重新排版
或重算名单；外层交付 manifest 记录物化负载摘要。停用阻断后续在线正式下载，历史线下副本
通过清单编号通知处理，无法远程撤回；既有离线暂存副本的导出不具有在线停用校验能力。
训练执行、评估、模型候选确认和 Orin 部署验证由其他物理隔离平台负责，不属于本平台的开发范围。
本平台的训练交付到固定快照导出为止；外部训练结果和部署验证结果按[数据闭环联合验收规范](data-loop-joint-acceptance.md)
离线回流，供血缘追溯、主动学习和定向复采使用，不触发训练或部署。

## API

新接口均要求用户会话，Cookie 写入核验 CSRF；程序会话必须绑定对应项目。
业务请求使用 X-Project-ID/X-User-ID，跨项目无权为404；操作无权为403。写入必须提供
Idempotency-Key，旧页面冲突以409提示，不丢草稿。

| 方法与路径 | 内容 |
| --- | --- |
| GET /v1/quality/capability | enabled、command_version |
| GET /v1/quality/episodes | 项目分页状态列表、counts、next_cursor |
| GET /v1/quality/packages/{id}/episodes/{episode} | 当前详情、训练原因与 actions |
| GET /v1/quality/packages/{id}/episodes/{episode}/history | items 轮次与 actions 时间线 |
| POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action} | review/rework/assign/escalate/retry/restore/evidence-save/evidence-confirm |
| GET /v1/admin/users/{id}/projects | 项目权限集合 |
| PUT /v1/admin/users/{id}/projects/{project} | permissions 数组；旧 can_write 接口兼容 |
| PATCH /v1/admin/users/{id} | admin/disabled，最后可用管理员保护 |
| POST /v1/admin/features/quality-workflow | 全集群升级后启用 |
| POST /v1/admin/quality/backfill | 当前项目每批最多100条历史已提交数据 |
| GET /v1/training/episodes | 训练资格分页，eligible 和任务/场景/机器人/批次筛选 |
| GET/POST /v1/training/snapshots | 清单列表／新建草稿 |
| GET /v1/training/snapshots/{id} | 草稿或冻结详情，不含文件正文 |
| POST /v1/training/snapshots/{id}/{action} | update/freeze/withdraw/purge，需 expected_revision（purge 除外） |
| GET /v1/training/snapshots/{id}/export | 有效冻结清单文件；已停用409 |
| POST /v1/admin/quality/config | 质检配置按字段合并更新（管理员） |

质量列表 limit=1..200（默认50），cursor 原样回传；支持 state、mine、unassigned、package_id。
state=SUBMITTED 表示所有已提交状态。查询不为草稿创建质检轮次。
流转写入**必填** expected_revision：漏带返回 422 invalid_request（否则并发操作先后都成功），
修订号不匹配返回 409 workflow_conflict；review 另带 round、qc_ref、有效审核 lease_token。
退回带 return_issues（reason/event_id/t_us）；rework 带 summary 和 responses(issue_id/response)。
旧 reviews 接口带 round 时转新流程；启用后缺 round 的旧审核返回 workflow_upgrade_required。
冻结草稿上限1000集；证据上限与清除保留期由质检配置承载（缺省单文件4MiB/合计16MiB/保留30天），
超限整次冻结取消、草稿保留（413），不能无界塞入 Raft。

### 质检配置（quality/config/v1）

enable 时幂等补写缺省配置（已存在则不覆盖）；提交任务时从配置解析规则/模板/机器人版本，
配置缺失时提交被拒绝（fail-closed）。`POST /v1/admin/quality/config` 按字段合并更新：
qc_rule_version / extractor_version / ontology_version / robot_profile_version / template_versions /
qc_config_version（仅允许 Worker 已实现集合）/ evidence_max_total_bytes / evidence_max_file_bytes /
purge_retention_days。

**cv=9 校验（2026-11-10 整改）**：补丁必须是非空对象且只含上述字段（未知字段 422）；
四个版本字段与 qc_config_version 必须是非空字符串；template_versions 是非空对象、键与值均为
非空字符串；两个证据上限是正整数且 `file_bytes <= total_bytes`；purge_retention_days 是非负
整数（上限 INT64_MAX/86400000）。请求侧预检与 apply 侧基于最新配置的重新合并校验共用同一
纯函数；非法补丁不写配置或成功幂等记录。存量配置的已知字段非法时新质检任务返回
409 `config_unavailable`，不静默改用缺省值。旧 cv<9 日志保留旧语义，只把旧实现会抛异常的
窄形状确定性转为 `invalid_request`（不 halt apply）。

### 证据存储与清除生命周期

- 冻结清单主记录只存逐文件摘要索引（files_index）；证据正文存独立键
  `training/snapshot-evidence/<project>/<id>`。`snapshot-get`/`list` 不携带正文；
  `snapshot-export` 按摘要逐文件校验后才交付，正文缺失/不符分别返回
  409 snapshot_evidence_unavailable / snapshot_evidence_inconsistent（离线 export-training
  具备从 ChunkStore 确定性重建的能力）。
- `training/pin/` 为引用集合（referenced_by）；`POST /v1/training/snapshots/{id}/purge`
  （管理员）删除已停用且过保留期（withdrawn_at_ms 起算）的清单主记录与证据键，并释放归零的
  pin（被引版本随之恢复可删除）。旧布尔形态 pin 与全部 `training/split|source-split` 键
  **永不释放**：同批次跨快照档位一致是防评估泄漏的不变量。维护循环不自动 purge，仅管理员显式触发。

## 升级与验收边界

1. 先暂停全部工作流写入口与相关 Worker 回调，保存全部节点冷备、成员配置、二进制摘要与版本
   水位；逐节点替换为支持 cv=9 的二进制，确认 voter/learner 全部支持 9（未知、离线成员未
   确认前不启用新写入）。
2. 用合法、可核验的工作流命令建立版本 9 水位并确认全部成员跟上；旧候选准入被拒绝。
   写入 cv=9 语义后禁止直接降级版本 8 二进制；回滚只能整体恢复到激活前一致冷备，并明确
   恢复点之后的数据损失。
3. 已因错误配置停止的集群：停止全部成员、分别冷备原目录与问题日志；在备份副本上验证精确
   触发形状与新版恢复路径（不得跳过任意日志）；全部成员换完整新版后统一启动，核对问题
   index 的确定性拒绝、后续 apply、水位 9 与 readiness，再恢复流量。
4. 历史草稿保留；分批补入历史已提交标注并重新检查。旧检查、审核全部保留，不自动合格。
5. 历史 REJECT_DATA 含义不确定时进入 NEEDS_CONFIRMATION/migration_hold，不能批量隔离。
6. 只读扫描缺失撤回时间的清单、身份边界与异常证据/pin，形成处置清单；缺失撤回时间的清单
   由管理员用现有 `snapshot-withdraw`（当前 expected_revision、明确原因）重新确认停用后
   重新起算保留期，不从 created_at 猜测。
7. 验收覆盖幂等、权限撤销、报告错绑、三次返工、人工四种去向、冻结失败、不可变清单、引用保护、
   停用时间、清单身份、离线导出身份及重启恢复。C++、Python/Worker、Web 的最终命令与结果记录
   在验证记录中。

设计和本机流程测试不证明现场规则准确性；上线前仍需真实采集样本、多人操作与跨机部署验收。

## 本机验证记录（2026-10-23）

- C++：`PKG_CONFIG_PATH=/home/user/opt/sp-grpc/lib/pkgconfig LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib cmake --build build-grpc -j3` 成功；
  `LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib ctest --test-dir build-grpc --output-on-failure` 为 **29/29 通过**。
- Python 与 Worker：以最新 `build-grpc/storage-server` 运行
  `SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server SP_REQUIRE_SERVER_BIN=1 LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib SP_ADMIN_LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib ./scripts/run_pytest_parallel.sh -q`，
  收集的 **97 个测试文件全部通过**；其中 `python/tests/test_failpoints.py` 因未启用故障注入而按设计模块级跳过，Worker QC 测试中有条件依赖用例跳过。
  新增 `python/tests/test_quality_workflow.py` 为 **7 项通过**。首次使用旧 gRPC 二进制时，3 个转换入口用例因请求体认证时序失败；重建包含修复的二进制后全套通过。
- Web：`cd web && npm test` 为 **24/24 个测试文件通过**；`npm run build` 的 TypeScript 严格检查及 Vite 生产构建成功。
- `git diff --check` 通过。
- 以上是单机代码与流程回归结果；三节点故障转移/重启、跨机器升级、真实采集数据上的规则准确率、多人现场操作及外部训练端的快照消费尚未验收。在线冻结清单已实现；外部训练或模型发布的验收不等同于本平台的交付验收。


## AI 标注与 QC 衔接增量（2026-11-10，DESIGNED）

[AI实施规格](ai-annotation-qc-design.md)不更改本文既有机器三态、人工四种去向和训练准入。
AI任务均手动发起，规则QC仍按统一submit原子入队；十条候选先合并草稿再提交，只产生一次提交与一轮QC。
带AI来源的草稿/提交和带ai_ack_refs的审核使用独立cv10命令，当前原有cv7/cv9实现及验证不覆盖这些新命令。

AI QC固定本集submission、annotation_digest、round及有效qc_ref。finding在独立补充证据区
确认/误报/待确认；ack只追加事实并推进workflow revision，不改变APPROVED或machine_decision。
人工review显式引用ai_ack_refs时才将有效ack与建议包一起固化并保护证据。新轮次的旧finding只读，
晚到结果不自动重开审核、撤回合格或停用清单；真实质量问题仍按本文既有流程处理。
能力关闭后人工路径继续，已有ai_sources在草稿和提交中必须保留；没有AI结果不等于AI已检查无问题。

## 新版 P1–P2 整改增量（2026-11-12，IMPLEMENTED）

实施范围与缺口见 [实施状态](ai-annotation-qc-p1-p2-implementation-status.md)。与本文既有 cv7/cv9
流程并存，按项目激活切换：

- **项目配置与激活**：不可变 `project-configs`（mode=`annotated_multimodal_v1`、schema=`"2"`、
  标签/布局/时间/阈值/训练/证据约束）与 `activation`（启用/暂停、CAS 修订号）；创建后不可改，
  调整需新配置。写入使用 cv=10。
- **提交冻结**：激活后提交走 `submit_annotation_episode_v3`（cv=10），同一批次冻结
  config_id/digest、generation、attempt 与 `required_capabilities`；暂停返回 409
  `quality_submission_paused`。无激活记录时仍走 cv=7 旧路径。
- **能力领取**：`claim_conversion_v2` 按 converter/mode/schema/规则/提取器版本匹配；不匹配保持
  QUEUED、不消耗 attempts；旧 Worker 只能领旧任务。
- **报告**：schema=2 报告含 identity/inputs/configuration/execution/coverage/decision/issues/
  evidence_index/limitations/training_blockers；服务端核验冻结身份、覆盖必备流、REJECT 必须有
  issues、PASS 不得含 finding/unknown/insufficient，并把 coverage/training_blockers 投影到流转。
- **复检与限制审核**：管理员 `actions/recheck` 增加 generation、attempt 重置、旧审核归档且不撤回
  清单；审核绑定 generation；`accepted_limitation` 仅用于报告标记可接受的问题，需事实/未知/理由/
  证据，训练阻断不因限制解除。
- **问题分页**：`GET …/issues` 以 `qc_ref`（完整对象或 64 位报告摘要）与 cursor 绑定当前报告。
- **规则边界**：新模式用 MM-T01/T02（时间轴）、MM-J01/MM-G01（关节/夹爪基础）、MM-E01（事件
  基础合法性）；不再沿用旧六阶段/顺序/重叠/物体一致性与事件分阈值判定。相机画质、限位/跟随、
  事件局部证据等见实施状态文档中的缺口清单。

## 证据与源数据引用保护（IMPLEMENTED）

QC 证据、候选附件与源 parquet 只在所属版本存活期间可读。删除版本时按当前质检流转拒绝：

- **活动流转**：`QC_QUEUED`、`AWAITING_REVIEW`、`NEEDS_CONFIRMATION`、`APPROVED`、
  `RETURNED`、`QUARANTINED`。
- **命中条件**（任一）：流转 `qc_ref` 指向该版本（质检结果版本，报告/证据/候选附件所在）；
  `qc_ref.source_package_id/source_version` 指向该版本（被检源版本）；流转冻结的
  `annotation_version` 等于该版本（被检派生版本）。
- **错误码**：删除返回 409 `referenced_by_quality_flow`，消息带 `package/episode/state`
  定位；训练固定清单仍优先返回 `referenced_by_training_snapshot`，已删除版本的重试保持
  幂等成功。
- **历史轮次不阻断**：只扫描 `quality/episode/<project>/` 下的当前流转；
  `quality/round/` 历史副本不参与判定，流转进入其它状态或被新一轮替代后版本即可删除。
- **GC 生命周期**：版本墓碑落盘后，其证据与源数据 Blob 不再被存活版本引用，由
  `purge_object_if_unreferenced` 按未引用对象回收；不新增独立证据索引或引用计数。
