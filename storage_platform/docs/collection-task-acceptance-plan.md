# 采集任务交接与联合验收

本页定义剩余交付和验收条件，不作为已上线能力清单。已支持的路由以 [HTTP API](api.md#采集任务与执行单) 为准。

## 一次采集、三套独立身份

| 身份 | 固定内容 | 不得替代的值 |
| --- | --- | --- |
| 任务/执行单引用 | 业务 ID、修订号、冻结要求摘要 | 导出 JSON 文件的字节摘要 |
| 离线文件引用 | 相对路径、实际字节长度和 SHA-256 | 任务摘要或平台包清单摘要 |
| 平台固定文件引用 | `package_id`、`version`、`manifest_digest`、`path`、文件 `sha256` | `latest`、目录名或上传凭据 |

签发包只装该次要求，不装令牌；签发记录不证明对方收到、开工或停采。USB 等介质上的采集包只记录实际出现的原件和生产者声明。平台接收人来自登录会话，不能由离线文件指定。文件摘要用于完整性，不认证现场身份。

## 首版交接步骤

采集端与联网交接机均需安装本项目 Python 工具（有源码的环境可在仓库根执行 `python3 -m pip install -e .`）。

1. 在 Web「采集任务 → 离线交接与回流」中选择未处置的执行单，签发并下载交接 JSON。在采集端核验解包：

   ```sh
   sp-admin collection unpack-issue --envelope issue.json --output outbound
   ```

2. 用已核验要求中的固定引用绑定实际尝试。由采集端提供描述文件、真实操作员/机器人、任务/场景/指令和实际时间，不能从要求中回填实际事实。`facts.json` 的 `schema_version=1`，`episodes` 逐集包含稳定 `episode_id`、`recording_status`、`attempt_path`；已保存条目指定 `raw_path`、`provenance_path` 和控制证据（来源文件的 `control.evidence_ref` 指向实际文件相对路径与摘要）。未保存尝试不能附原始轨迹。可选 `execution_events` 只记录已实际发生的事件，并保留 `producer`、`record_id` 和执行单引用；`reported_done` 可携带 CV22 汇总及 `supersedes_report_id`，`pack-capture` 与 `publish-capture` 会原样保留。单次最多 16 集与 256 条执行事件。

   ```sh
   sp-admin collection pack-capture --outbound outbound --facts facts.json \
     --source recorder-output --output portable-capture \
     --transfer-id "$RETURN_TRANSFER_ID" --created-at "$RETURN_CREATED_AT"
   ```

3. 在联网端配置 `SP_ENDPOINT`、`SP_PROJECT` 和上传凭据（如 `--token-file`），先校验便携包并发布。恢复时沿用同一个包和同一个 `--state-dir`；不要用新 ID 掩盖重试。

   ```sh
   sp-admin collection publish-capture --input portable-capture \
     --state-dir capture-state --token-file "$UPLOAD_TOKEN_FILE" --json > published-return.json
   ```

4. 用有项目写权限的用户登录，回到同一任务，将 `published-return.json` 的 JSON 粘贴到「登记返回包」，一次提交全批；程序会话也可提交 `{"artifact": ...}` 到 `POST /v1/collection-tasks/{id}/returns`。上传凭据不能代替该用户会话。保存回执和返回 `transfer_id`，用回执内的逐项状态检查缺证、冲突及迟到；不要把“已接收”当作 QC 或审核通过。
5. 已交付的原始数据沿用现有转换、QC 与人工审核流程。派生证据到齐后，为同一尝试补登固定入口并重新核验；只在有效合格数达标且执行单已人工处置后结项。

如果联网发布中断，用同一个便携目录和 `--state-dir` 重试。工具按目标服务、项目和回流 ID 加锁，并对原清单的实际字节摘要做比对；同 ID 的内容不能改后重传。遇到建包结果未知且超出恢复窗口，先由管理员核对是否已发布，不换 ID 盲目重试。

## cv23 P1 完成生命周期操作走查（软件验收范围）

本节记录当前静态路由、页面动作和能力位的操作走查，并给出 cv23 **软件范围**的已核对证据。证据只覆盖下述软件路径；真实现场录制器身份、控制来源、USB 介质和真实混合 cv23 滚动升级仍未完成，不能据此改写 `MANUAL_OFFLINE` 或声明现场通过。路由以当前工作树的 `src/api/handlers.cpp`、`src/engine/engine_collection_tasks.cpp` 和 `web/src/collection/taskApi.ts` 为准。

先读 `GET /v1/collection-tasks/capability`，只按显式能力位展示入口：

| 能力位 | 入口 | 预期 |
| --- | --- | --- |
| `task_lifecycle_enabled` | `POST .../pending-acceptance`、`.../resume`、`.../cancel` | 当前节点为 voter、无在途 conf，且 cv22/cv23 支持门控满足时为 `true`；`false`/缺键不展示 |
| `pending_returns_enabled` | 缺失出站签发的 `POST .../returns` 暂存、回执“重试复核” | 同上 |
| `observation_export_enabled` | `GET .../observation/export?expected_state_version=N` | 同上 |

完成生命周期的三项写操作均要求项目写权限与用户会话，携带 `Idempotency-Key`；请求体只接受 `expected_state_version` 和 `reason`，服务端不接受客户端自填计数或设备状态。

### 1. 待验收、返回补采与取消

- **登记待验收**：仅 `in_progress` 可执行 `POST /v1/collection-tasks/{id}/pending-acceptance`，成功进入 `pending_acceptance`、`state_version+1`，审计明确 `equipment_status_asserted=false`。Web 仅在 `task_lifecycle_enabled === true` 时显示“现场工作已结束”，确认框按钮为“登记为待验收”。
- **待验收期间的边界**：分配新执行单、签发新交接、创建/激活/丢弃修订、替换执行单均返回 `invalid_state`；既有执行单的处置、逐条登记与交付事实、取消请求/确认仍可继续。用途是暂停新要求、进入人工复核，同时收尾已有尝试。
- **返回补采**：仅 `pending_acceptance` 可 `POST .../resume`，成功恢复 `in_progress`、`state_version+1`；只改变生命周期，不改写此前交付与登记记录。补采、改派或修订须先走这一步。
- **取消任务**：仅 `in_progress`/`pending_acceptance` 可 `POST .../cancel`；已达标（`qualified_count >= target_count`）拒绝并提示走结项。取消是终态，保存 `cancel_counts` 与 `cancel_observed_at`，`equipment_status_asserted=false`；之后分配、刷新、结项、重开和逐条登记均拒绝。用途是明确未达标收口；不能用取消代替结项，也不能据此声称设备已实时停采。

### 2. 缺失出站签发的 pending 回流

仅在**出站签发记录被证明不存在**（读取错误不降级为“缺失”），且清单 `collection_task_ref`/`execution_order_ref` 能绑定该任务与执行单时，`POST /v1/collection-tasks/{id}/returns` 才进入暂存：

1. 首次提交 `{"artifact": {...}}`（完整五字段固定引用），返回 `status:"pending_reference"`、`affects_counts:false`、`missing_dependency.code:"outbound_reference_missing"`，计数不变；`GET .../returns/{transfer_id}` 可读同一 pending 回执。若 Leader 预检时出站尚不存在、apply 时权威出站已到达，本次不会生成 pending 或成功回执，而返回可重试 `409 evidence_changed`；同一请求和同一 `Idempotency-Key` 可安全重试。该错误不是已持久化 pending，只有已经读到 pending 回执时，最终提升才换新键。
2. 实际签发交接到达后，用**同一五字段 artifact**（不仅清单字节相同）和**新的 `Idempotency-Key`** 再提交一次。沿用 pending 请求的旧键只会重放 pending 回执，不能提升。提升时服务端重新校验签发引用、任务/执行单固定引用、清单字节、Episode 证据与事件。
3. 最终回执保留首次 pending 的 `received_at` 与 artifact 于 `pending_reference`，旧 pending 与最终回执按同一 `transfer_id` 和同一 artifact 绑定；`GET .../returns/{transfer_id}` 返回同一最终回执。不同已发布包即使清单字节相同也返回 `transfer_conflict`；其他任务占用同一 `transfer_id` 同样冲突。最终回执一旦写入，任何同 artifact 重放返回首张回执，不重复计数。
4. Web 的“重试复核”仅在 `pending_returns_enabled === true` 且回执含待补条目时出现；`retryPendingReference` 复用原整包 pin，并通过 `.../returns#retry` 生成新的意图键。

该分支只解决“回流先于签发到达”的窄缺口；不替代已签发交接、不从读取错误恢复、不放宽证据校验，也不允许旧 cv17/18/22 命令创建 pending。

### 3. 只读观察导出与现有导出工具

- `GET /v1/collection-tasks/{id}/observation/export?expected_state_version=N` 为只读快照，要求恰好一个查询参数且等于当前 `state_version`。返回 `schema_version=1`、`kind:"observation"`、`counts`、`episodes`、`episode_evidence_sha256`、`observation_complete:true`、`truncated:false`、`has_more:false`、`next_cursor:null`；服务端在慢读取后重新核对任务/执行单/证据守卫，变化即 `409 evidence_changed`，版本过期即 `409 version_conflict`，缺参数 `400`，已取消 `409 task_cancelled`。不返回混合快照，也不把部分覆盖当完整。
- Web 在 `observation_export_enabled === true` 时提供“导出观察 JSON”，按服务端响应序列化为下载文件，不改写字段与计数，命名为 `collection-observation-<task>-r<rev>-sv<version>.json`；页面不拼装计数。
- 将下载文件交给现有导出工具：`sp-admin collection export --input collection-observation-....json --output <新目录> [--manifest]`。工具逐字节保存 `evidence.json`，生成 `worklist.csv` 和 `checksums.sha256`，重算 `episode_evidence_sha256`、核对计数并拒绝截断输入；`qualification` 原样透传，不在客户端重新判定。退出码 `0` 只表示文件自检通过，不是任务验收或 QC 通过。

### 4. 人工复核与迟到事实

- `pending_acceptance` 不等于结项。结项仍由人工 `POST .../close` 触发，要求所有执行单（含历史/被替换旧单）已处置、生命周期严格任务取消已确认、重新核验后达标；否则 `invalid_state`/`target_not_met`。
- 取消或结项后的迟到 Episode 进入回执时标记 `task_cancelled`/`task_completed` 等，不增加合格数、额度或设备状态，也不改写原结项依据；执行方报告始终 `report_only=true`。没有签名报告时 `reported_attempt_count` 保持 `null`、`coverage` 保持 `unknown`，不得按 0 处理。
- 回执“已接收”只表示文件与证据被记录，不等于 QC、人工审核或验收通过；人工复核须按固定证据和既有准入流程另行完成。

### 5. 事实包与录制器字段边界

机器侧事实包见[线上反馈设计 §4.3 机器侧离线打包](online-episode-feedback-design.md#43-机器侧离线打包工具已实现)：`sp-admin feedback pack` 只读取显式 `episode_summaries.jsonl` 与 entries，流式复制选定文件并核验，不联网、不读 HDF5 内容、不生成事实、不修改源目录、不覆盖输出。`recording_status=not_saved` 派生 `logs_only`（至少一个日志）；已保存的失败/部分成功或含事件派生 `full`；其余 `summary_only`；容量不足只能显式标记 `pending_full` 且不得携带 raw。`result_raw="success"` 只是录制器结果，`control_mode`/`gate` 不是控制来源或接管证据；缺失字段拒绝，不用文件名、修改时间或当前时钟补值。该包不自动登记采集任务、不产生回执或额度。

### 6. 软件夹具与现场证据的边界

本地服务/CLI 均使用合成夹具；cv23 软件范围已核对：在最终窄修复前的 observation source-claim 修正版本上，pytest settled 为 **409 passed / 0 skipped / exit 0**（`/tmp/opencode/verify-p1-warm/pytest-settled-053649.log`、`junit-settled.xml`）；同构建 ctest 为 **4/4 / exit 0**（`/tmp/opencode/verify-p1-warm/ctest-settled-053615.log`）；Web `npm test` 为 **43/43**（`npm-test-051311.log`）；浏览器以 mocked route artifact（`/tmp/opencode/cv23-browser-evidence-stub/summary.json`）覆盖页面路径，不引用无法核验的检查项总数。最终 C++ narrow fix 重新构建 gRPC server：源码 SHA-256 `bf65da9813785db8662557ba2f711546b4d6d6d97d6a678a8ba5d240df5f3025`、二进制 SHA-256 `c51518196d53f680207fc1b1180e2f309e793d8f2f3ac9fa96698a80e7ea038e`；final pytest 为 **12 passed / 0 skips / exit 0**（`/tmp/opencode/verify-p1-warm/pytest-final-054427.log`），复评受影响 lifecycle 与 attribution 端点。

这些证据来自常规 HTTP/CLI 路径，覆盖能力位、`expected_state_version` 冲突、`pending_acceptance`/`resume`/`cancel`、pending 同 artifact 提升、观察导出的版本/守卫一致性，以及导出工具拒绝截断。预检/apply 竞态的 `409 evidence_changed` 重试属于窄竞态守卫，仅由代码审阅和共享校验器核对；没有专门的注入式两行未交付记录 source-claim/迟到出站时序夹具。它们不证明真实录制器身份、控制来源、USB 介质、物理操作员/机器人或真实混合 cv23 滚动升级；现场验收仍需真实签发、真实人机、原始摘要、控制证据、QC 与人工审核，并按[联合验收 §14.2](data-loop-joint-acceptance.md#142-采集批次与交接模板collecthandover)留档；本节不把 `MANUAL_OFFLINE` 改标为真实现场完成。

## 软件验收门槛

1. **签发和回流。** 真实 API 签发 → CLI 校验及解包 → 按精确执行单装入描述文件 → 发布固定回流包 → API 批量登记。使用实际文件字节验证清单和校验文件；同项目同方向同 `transfer_id` 同清单只返回首张收据，异内容不覆盖；合法、缺证、冲突和迟到条目分别处置。结项或取消后的迟到事实保留，但不能改写原结项依据或默认冲抵目标。
2. **原始数据摆渡。** 离线采集包不使用联网后才存在的包 ID。联网工具先校验全部原件，再发布原始包与回流包；重试复用确认过的固定版本。未保存尝试不附虚构轨迹；发布成功不等于验收合格。以真实服务覆盖大文件字节、篡改、回放和只读权限。
3. **不可变修订与差异。** 新草稿不替换当前已确认要求；确认后仍能按原引用读取旧版。修订、换人换设备、取消请求、确认、剩余额度处置和归属差异均有操作者、时间和理由。旧版、错绑、跨任务重复不能增加当前合格数。Raft 写协议用版本栅栏确保历史日志可重放，新写入不能绕过全体成员兼容门控。
4. **计划反馈与导出。** 只承接已确认主动学习计划的准确修订和 task×scene 分组，人工决定是否派单和反馈。冻结验收证据按实际批次输出，计划历史额度只记在既有主动学习账本；人工结项、采集当前合格数、计划历史入账和当前复核状态分列。导出固定 JSON 与 CSV 不把截断结果伪装成完整名单。
5. **执行方报告声明（cv22）。** 随回流清单提交的 `reported_done` 汇总只校验 saved<=total、coverage 枚举（新提交仅 complete/partial，0/0 合法）、attempt_ids 界和显式 supersedes；事件身份为同一源组件 `producer.component`+`record_id`。`record_id`/`supersedes_report_id` 按执行事件业务 ID 校验：1..256 个 UTF-8 字节、非空、不含 ASCII 控制字符（U+0000–U+001F、U+007F）、允许 `/`，不是 `transfer_id` 的 1..64 位 ASCII 规则。`attempt_ids` 可选；`coverage=complete` 且提供时必须与 `reported_attempt_count` 等长。完全相同的事件/报告重放不追加、不改变 current，异内容冲突；替换必须显式指向当前报告，服务端校验 event_seq 严格增大且 occurred_at 不早退；被替换报告保留在 append-only 事件历史。回执固定 `report_only=true`，不得据此增加 episode、合格数、额度或设备状态；没有签名报告时详情保持 `reported_attempt_count:null`/`coverage:"unknown"`，`unknown` 不能按 0 处理。

## 本项目合成验收门槛（替代本次现场运行）

经用户批准，本任务可用一次**同批**本地服务/CLI 合成路径代替现场人工运行，作为本项目的验收依据。该路径须覆盖：

1. 签发固定任务与执行单；
2. 采集、便携打包与重放/回流；
3. 转换、QC 与准入；
4. 人工结项；
5. 主动学习固定结项反馈及其重放。

该同批路径已在当前树完成一次真实本地服务/CLI 运行。聚焦命令 `SP_TEST_SERVER_BIN="$(pwd)/build/storage-server" SP_REQUIRE_SERVER_BIN=1 python3 -m pytest python/tests/test_collection_capture_integration.py -v -s` 退出 0，2 passed in 8.21s，0 skipped（`/tmp/opencode/synthetic_acceptance_run.log`、`/tmp/opencode/synthetic_acceptance_evidence.json`）。证据：同一制品换新的 HTTP 幂等键重放 `/returns`，首张回执、items、counts 和 state_version 均不变；执行单已处置时，QC 前结项稳定返回 `409 target_not_met`；随后用同一原始字节做 QA 重固定，qualified_count 由 0 到 1，delivered_count 1、not_saved_count 1；固定结项证据可导出并校验字节及摘要；主动学习反馈首次提交和换新幂等键重放均返回原 `record_seq=1`，只入账一次。证据不含凭据。运行使用合成录制/控制/结果/派生/QC worker payload 夹具和真实本地服务，不运行机器人或模型。

合成录制器、控制来源、结果、派生/QC worker payload 等夹具只证明本平台对这些输入的契约与状态机处理，不是物理机器人安全、传感器、实际操作员、USB 介质或模型证据。生产/现场上线仍保留独立的可选真实现场评估；不得据此把组织级 `MANUAL_OFFLINE` 阶段重新标为真实现场完成。

### 主动学习联动的验收边界

- 新任务承接计划前，由平台核对同项目的 `plan_id`、确认修订、计划正文 SHA 和具体分组；`selection_digest` 只代表冻结名单，不可代用。计划确认不自动创建或派发执行单。
- 人工反馈以固定结项及一个实际采集批次为单位，绑定逐集 Episode、原始同源摘要及平台文件引用。不能直接提交合格总数，不能虚构批次把多个批次合并。
- 采集任务记录与主动学习回写关联需同批落盘；在主动学习账本中校验已入账、同源重复、库存和保护集。必须用外部结果先提交、采集反馈先提交和并发提交三种顺序验证，同源在计划侧最多新增一次信用。
- 已入账历史和当前复核结果是两回事。重开采集任务不会抹去历史入账；撤销审核、证据缺失和换计划版本分别验证，未核验的有效性保持未知。
- 通过 [`collection-trace`](api.md#采集闭环追溯) 按已确认的计划修订核对任务修订、执行单和历史结项。验收时使用固定引用和结项证据摘要；执行单绑定无法证明时保留缺口。现场交付、快照收录与实际训练使用仍分别取证。

### 改派与取消的验收边界

- 换人或换机器人产生新的固定执行单和 `supersedes` 引用。旧单的实际采集记录不改写，补交仍引用原单；替换后到达的新增条目进入回执，不自动增加额度。
- 平台发出的 `request_id` 必须随取消请求交付。执行方只有在实际收到后，才在 `cancel_received` 事件中带回 `cancel_request_id`；原执行单引用、生产者、事件身份和时间必须一致，提前发生或未关联请求的报告不能确认取消。
- 平台人工确认后保存确认者和时间，仍不声称设备实时停采。任务结项前须处理仍开放的相关执行单；替换关系本身不算处置。

### 人工归属纠正的验收边界

允许从已登记的固定 Episode 或已保存的逐项回流收据发起核对，无须把错绑文件改名或重新上传。待核对、已纠正、不计额度均追加决定，保留原声明、原执行单、实际采集人机和原始同源摘要。平台不能接收客户端自行填写的合格结论、计数或所谓实际采集身份。

更正实际归属要有该次尝试开始前已生效、且真实人机和作业要求一致的原单证据。若只是把原采集计入同任务的当前版本，另记计入决定；只接受现场要求、适用验收口径和来源分组均可证相同的修订。不允许把新机器的执行单当成旧机器已完成采集的证据，不允许跨采集任务挪用额度。有效决定仍须通过现有证据准入及项目内唯一计数。

回执条目的纠正只有在服务端按固定引用重读、且已保存、已交付并当前质检合格的嵌套 Episode 与来源 pin 能证明同项目/同任务的实际任务或执行单时才可 resolve；外层回执错误上报的任务/执行单 A 保持不可变并原样留在 `event.original_reported`。错选 A、缺少或不匹配 support pin，或把 credit 指向历史修订，必须拒绝且不改变计数；嵌套 pin 缺失或格式错误时只能 hold/no_credit 审计。Web 仅在 `attribution_receipt_resolve_enabled` 显式存在且为真时提供回执 resolve 入口，缺省不得推断为开启。

执行单展示的是实际交付及其剩余额度，不是继续派单建议。现场未报告尝试总数时保留 `null`，不能把已接收的尝试数当成现场总数。新的归属决定只影响当前有效性，不重写旧结项或主动学习历史入账。

## 现场验收门槛（需采集团队执行）

以下用于选择实际现场运行或生产/现场上线的团队；本项目本次评价采用上节的合成门槛。用一张已签发的执行单和一批真实新增采集完成 [联合验收 §14.2](data-loop-joint-acceptance.md#142-采集批次与交接模板collecthandover) 的交接记录。验收材料至少包括：

- 签发和返回 `transfer_id`、任务/执行单固定引用、发送和接收时间；
- 已保存与未保存的实际尝试身份、原始文件摘要、真实任务/场景与指令、实际操作员和设备；
- 人工标记的真实任务结果、覆盖整个 Episode 的独立控制来源证据，以及对应派生版本的 QC 与人工审核；
- 平台逐项收据、合格名单和结项记录；若有补交或冲突，保留首次与后续两次结果。

旧样本若只有录制器的 `result=success` 或固定 `control_mode`，只能验证上传/转换，不能作为现场达标依据。合成证据或测试用操作员不能证明物理现场事实；但在本项目已批准的评价范围内，上述同批合成路径可作为本任务验收依据，而不是现场事实证据。选择真实现场运行的团队仍按下述材料执行；生产/现场上线或组织级 `MANUAL_OFFLINE` 状态不因合成路径通过而改写。
