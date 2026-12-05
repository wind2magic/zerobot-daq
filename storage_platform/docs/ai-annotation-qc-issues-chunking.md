# QC 报告问题分块契约（issues_ref，v1）

对应方案 §7.4：单份报告受 4 MiB 读取上限约束，长问题集合必须分块，报告主文只保留计数与
不可变索引；问题按游标读取，禁止截断问题以满足大小限制。

**版本：v1.2（2026-11-17）。** 相对 v1.1 修正 §4.1：合并投影复算与 `issues_ref` 明细校验已落地，
原“N1 待验收”表述作废；同节补记与 [issue_merge.py](../worker/qc/issue_merge.py) 一致的分组键、
锚点与计数口径。相对 v1 的增量（§4.1 双口径、§6 计数/ID/不可重试语义、§7 契约关系）不变。

**验收口径**：本文所有“已落地”只表示代码存在，**不表示测试通过**；本轮未执行任何测试，
最终以测试代理串行回填的命令/退出码/通过数为准。

## 1. 触发条件

Worker 在写出单集报告前按以下**确定性**条件判断（同输入重复执行结果一致）：

- 问题数 > 300，或
- 规范化后的问题数组 JSON 字节数 > 1 MiB。

未触发时报告保持 `issues: [...]`、不写 `issues_ref`，旧读取方不受影响。

> **约束归属**：这两个阈值与 §2 的“每片 300 条 / 1 MiB”是 **Worker 侧的生成工具约束**
> （`worker/qc/issues_chunk.py` 的 `k_chunk_threshold_count` / `k_chunk_threshold_bytes` /
> `k_part_max_items` / `k_part_max_bytes`），用于决定 Worker 何时分块、如何切片。**服务端
> 不把 300/1 MiB 当作所有旧报告的硬校验**：它不是历史报告的有效性门槛，未分块或分片粒度
> 不同的旧报告都不得据此拒收。服务端实际强制的是路径、摘要、大小、`count` 链条与附件预算
> （单文件 ≤4 MiB、合计 ≤16 MiB，见 §4）。

## 2. 附件

目录段是**六位补零**的集号（`f"qc/issues/{episode_index:06d}"`），`part-NNN` 是三位补零；
示例中的 `000000` 与 `<NNN>`/`part-000` 指同一约定：

```text
qc/issues/<集号:06d>/index.json
qc/issues/<集号:06d>/part-<NNN:03d>.json
```

index：

```json
{
  "schema_version": 1,
  "episode_index": 0,
  "count": 812,
  "parts": [
    {"path": "qc/issues/000000/part-000.json", "sha256": "<64hex>", "size": 12345, "count": 300}
  ]
}
```

part：

```json
{"schema_version": 1, "episode_index": 0, "part_index": 0,
 "issues": [ ...原始 issue 对象，顺序与完整集合一致... ]}
```

- 每片最多 300 条或 1 MiB，先到为准；每片至少 1 条（Worker 生成口径，见 §1 约束归属）。
- 所有 path 为包内相对路径；单文件 ≤4 MiB，问题附件合计 ≤16 MiB（服务端强制）。
- 分片保持原始问题顺序；不重排、不去重。

**合并报告的附件标记（现行实现）**：合并报告即使明细未超过 §1 阈值也会强制写分块，
index 与 `issues_ref` 都带 `"issues_merged": true`。即标记出现在三处：报告顶层
`issues_merged`、报告 `issues_ref.issues_merged`、分片 `index.json` 的 `issues_merged`。

> **服务端当前只校验报告顶层标记。** `loadChunkedIssues` 只读报告顶层 `issues_merged`
> 并据此决定内联与明细的关系，**不校验** `issues_ref` 与 `index.json` 上的第二、第三处标记。
> 转换器侧则要求三处一致（缺失即拒绝发布半包），因此两侧判定强度不同——这是**已知差异**，
> 本节如实记录当前行为，不宣称服务端已强制三处一致，也不据此放宽任何一侧。

## 3. 报告字段

```json
{
  "issues": [],
  "issues_ref": {
    "path": "qc/issues/000000/index.json",
    "sha256": "<64hex>", "size": 1234, "count": 812,
    "parts": [{"path": "qc/issues/000000/part-000.json", "sha256": "<64hex>", "size": 1234, "count": 300}]
  }
}
```

合并报告在 `issues_ref` 内额外带 `"issues_merged": true`（见 §2 附件标记与 §4.1）。

- `count`/`parts` 必须与索引一致，Σpart.count = count。
- 判定自洽：`decision=REJECT` 时 count 必须 >0；PASS 不得含阻塞级问题（与内联 issues 同一口径）。
- `issues_ref` 与 `issues` 互斥：同时出现或都没有视为非法。**唯一例外是合并报告**
  （`issues_merged=true`，见 §4.1）。
- 分块报告的 `issues` 必须是空数组；非空且未带 `issues_merged=true` 视为非法（服务端拒绝，
  不按“以明细为准”或“以投影为准”自动择一）。

## 4.1 合并报告（`issues_merged=true`）

任务 30/32 引入区间合并：同规则、同流、同事件、相邻窗口的同类问题合并成一条区间问题。
合并报告同时保留**两个口径**，二者不得混用：

| 口径 | 字段 | 语义 |
|---|---|---|
| 审核项 count | 报告内联 `issues[]` 的长度；流转 `issue_summary.count` | 合并后**需要人工审核**的条目数，分页 `total` 用这一口径 |
| 原始 detail_count | `issues_ref.count`（= Σ part.count） | 合并前原始明细条数，只用于明细查看、追溯与审计，不参与审核项计数 |

需要逐条确认的是审核项中 `must_handle != false` 的子集（M = `must_handle_count`），不是全部
审核项；剩余条目按规则批量处置。

合并报告形状（三者必须同时成立）：

1. **非空内联投影**：`issues` 是合并后的区间问题数组，且**不为空**；出现 `issues_merged=true`
   却没有内联投影（内联为空）视为非法。
2. **ref 指向原始明细**：`issues_ref` 必须存在，按 §2/§3 核验路径、摘要、大小、count 链条，
   且指向同一包内 `qc/issues/<集号>/` 目录。
3. **flags 一致**：报告顶层 `issues_merged` 为布尔 `true`；`issues_ref` 与内联同时存在只允许
   出现在该标记为 true 时。`issues_merged` 只属于 schema=2，schema=1 报告带该字段直接拒收
   （JSON 布尔外的一切类型同样拒收）。
   - 标注范围的限制：`issues_ref.issues_merged` 与分片 `index.json` 的 `issues_merged` 是
     **Worker/转换器侧现行写法**（见 §2），**服务端当前不校验这两处**，只认报告顶层标记。
     因此“flags 一致”在本节只对报告顶层具有服务端强制力；三处一致性由转换器自检，属已知
     差异，不得据此宣称服务端已强制三处一致。

内联合并项的字段：

- `merged_count`：该投影覆盖的审核项条数（成员数，≥2）；`Σ merged_count == issues_ref.count`。
  注意实现口径：不是“被吸收条数”，吸收量是 `Σ(merged_count − 1)`。
- `window_us`：合并区间 `[首窗口.start, 末窗口.end]`。
- `must_handle` / `hard_reject` / `training_impact` / `acceptable_limitation`：**取分组内最严**，
  即任一明细为 `true` 时投影不得为 `false`。分组键已包含这四个标记（见下一条），跨这些
  取值不合并。
- `evidence_ids`：分组内证据 ID 的稳定并集（按明细原顺序、成员内原序去重），不丢后段证据。

服务端**不复用 Worker 自报的投影**，而是按下列确定性规则从明细复算期望内联序列，再与报告内联
逐位（位置与内容）比对：

- 分组键：`rule/stream/event_id/severity/category/hard_reject/must_handle/training_impact/
  acceptable_limitation`；缺失与显式取值分属不同组，不跨组合并。
- 组内按 `(start, end, 原始下标)` 排序，用 running max end 判连通（`next.start − 已见最大 end
  ≤ 1s`），因此相交、嵌套与链式相邻窗口都会并入同一投影。
- 期望投影占组内**原始下标最小**的位置（不是时间最早成员的位置，两者可以不同）；窗口取
  `[最小 start, 最大 end]`；`reason` 为 `"<首成员 reason>（共 N 处）"`；`evidence_ids` 为稳定
  并集；其余字段沿用首成员。未合并明细保持原相对顺序。
- 没有合法 `window_us` 的明细不参与合并，原样输出。

任何下列情形整份报告无效（`QC_FAILED`），不允许以投影隐藏硬拒绝或需处理问题：

- 内联条数与复算出的投影条数不等；
- 任一位的窗口、计数、说明、证据或分组事实字段与复算结果不同；
- `issues_merged=true` 但内联为空；
- 原始明细自带 `merged_count`（来源不明）；
- `Σ merged_count != issues_ref.count`。

原始明细的验证强度不得低于内联：服务端读取全部分片后按内联同口径逐条校验结构、生成
`issue_id`，并且**明细参与硬拒绝/需处理/结论推导**。合并报告会另用明细重建一份报告正文
（去掉 `issues_merged`/`issues_ref`，`issues` 换为明细）再完整核验一次 schema=2 结构与证据，
其 `decision` 必须与报告结论一致——**两份结论分别验证，明细不并入内联列表，因此同一问题
不会被计两次**。

> 状态：合并投影复算（`workflow.cpp::validateMergedIssueProjection`）、明细重建报告的二次完整
> 校验与 `issues_ref` 并存读取均已落地；上述“已落地”不代表测试通过。包级 `qc/index.json`
> 的双口径展示留 B3/B4（task-39）。

## 4. 服务端与读取

- 接收报告时核验 index/parts 的路径、摘要、大小、计数与总大小；读取全部 parts 后按内联
  issues 相同口径校验 issue 结构、生成 `issue_id`、写流转与审核依据。
- 问题分页接口读取 `issues_ref` 时按 parts 顺序拼接，筛选后再分页。游标仅携带
  `{report_sha256, offset}`。客户端变更筛选条件时从首页开始。跨报告返回 409 `qc_stale`，
  同一报告的游标偏移超出筛选后的 `total` 返回 400 `invalid_request`。
- 索引/分片不可读、摘要不符或超限 → 报告无效（任务 `QC_FAILED`），不回退为截断读取。

## 5. 流转与审核（评审修复）

- 接收后流转只写 `issue_summary{count,must_handle_count,by_rule,id_digest}`、
  `must_handle_issues`（≤200）、`must_handle_ids`（≤5000）、`issues_truncated` 与
  `issues_ref`；`quality_result.issues` 只放需处理子集，完整问题不进入命令/任务/历史记录。
- ACCEPT 需逐条覆盖 `must_handle_ids`，并用 `rule_resolutions` 覆盖 `by_rule` 中全部规则；
  分页接口支持 `must_handle=1`、`rule=` 过滤，从分片读取。
- `must_handle_count`（合并后的需处理**审核项**数，见 §6 的 M）> 5000 时报告无效（明确失败），
  不截断、不改写问题集合；原始明细数 R 不参与该门控。`issues_truncated=true` 时接受限制可以
  用于未内联问题，但事实必须由 Leader 从当前报告冻结（见 §6 与 [证据契约](ai-annotation-qc-evidence-contract.md#7-流转投影与问题字段评审修复)）。

## 6. 计数、ID 与已知限制

- **三个计数分开，不得混用**：

  | 符号 | 字段 | 口径 |
  |---|---|---|
  | **P**（审核项数） | 报告内联 `issues[]` 长度 = 流转 `issue_summary.count` | 送审核的条目数（未合并时=原始条数；合并后=合并投影条数） |
  | **M**（需处理审核项数） | 流转 `issue_summary.must_handle_count` | P 中 `must_handle != false` 的条目数，即审核上限门控用的数量 |
  | **R**（原始明细数） | `issues_ref.count` = Σ part.count | 合并前明细条数，只供明细查看与审计，**不参与审核上限门控** |

  分页 `total` 取 **P 口径**（带过滤时为过滤后的 P）；R 从不用作 `total`，也不与 P 相加。
  **ACCEPT 逐条覆盖的是 M**：`must_handle_ids`（P 中 `must_handle != false` 的条目）必须
  逐条确认；P 中剩余条目按 `rule_resolutions` 批量处置，不逐条覆盖。
- **5000 上限只作用于 M（合并后的需处理审核项数），不是原始明细数**：合并是合法的降量手段，
  例如 6000 条原始问题经区间合并后只剩少量需处理审核项 → 正常接收，不触发上限。
  只有**合并后仍 >5000 且无法继续合并**时，才必须逐项人工处理：报告整份无效（不截断、
  不改写问题集合），任务错误码 `quality_issues_exceed_review_limit`，流转进入
  `NEEDS_CONFIRMATION` 并置 `quality_issue_set_not_retryable=true`，`retry`/`restore` 返回
  409 `quality_issue_set_not_retryable`，不暴露可重试动作。
- **原始明细不另设 5000 阈值**：R 只受现有附件预算（单片 300 条或 1 MiB、单文件 ≤4 MiB、
  合计 ≤16 MiB）约束；不得以“明细超过 5000”为由拒绝合法合并报告。合计预算按清单声明大小
  累加，单个分片读取沿用 4 MiB 上限。
- **新代次必须清理旧失败事实**：新结果落盘时清理旧 `error`/`error_code`/
  `quality_issue_set_not_retryable`，否则旧 `NEEDS_CONFIRMATION` 与不可重试标记会污染新报告。
  **状态：存在实现，按路径不同，未验收**（此前“`appendTaskState` 成功分支未擦除”的表述已
  过期，按当前代码改写）：
  1. **显式复检 recheck**：换代的**同一批次**清除三字段，且只在
     `quality_interpretation_version=2` 时执行。该批次也清除新任务继承的 `error_code`，
     新任务的 `error` 在克隆时已置为 null。旧任务保留失败结论，v1 重放沿用旧记录形状。
  2. **完成回报（含 retry 新任务成功落盘）**：`completeConversion` 对质检任务置
     `clear_stale_failure`，`appendTaskState` 在 `bClearStaleFailure && state==SUCCEEDED`
     时擦除三字段；执行中/失败不清（避免提前打开重试窗口）。
  3. **普通 retry**：其它 `encodeTransitionConversion` 调用点不置该字段，因此**普通 retry
     路径自身不清**，只靠其后的成功回报所在的路径 (2) 清理。

  清理点必须落在结果落盘的同一次 apply 内，不得依赖前端或运维手工处理。三条路径**均无
  本轮测试证据**；旧 cv=10 构建不认识 `clear_stale_failure`，混跑窗口内同一日志仍可能被
  两侧重放出不同流转（与 §8 的混跑风险同源）。
- **`issue_id` 保持现有算法且必须同源**：`sha256(report_sha256 + "/" + rule|event_id|stream|
  window_us + "/" + n)` 取前 24 位十六进制，`n` 是 `issueIdFor` 调用方传入的数组位置，
  **三条路径必须传同一列表的位置**：
  - 非合并报告（含分块）：内联与明细是同一集合，`n` 取拼接后序号；
  - 合并报告：审核项是内联投影，`n` 必须统一取**投影下标**；明细下标只用于明细追溯。

  存量 `must_handle_ids` 依赖该公式，禁止改写算法以免旧编号失效。**唯一合法实现**是共用一个
  函数（`issueIdFor`），由核验、分页与审核冻结事实三条路径共同调用；任何路径自写第二套公式
  （例如只用 `report_sha + "/" + n`）或跨列表混用下标都是缺陷，必须修复为同源，不作为兼容
  路径保留，也不写入永久已知限制。

  **核对**：核验、分页与 Leader 冻结在合并报告上都按内联投影取 `n`（P 序号），三条路径
  是否始终一致由测试固定，未取得证据前不视为已通过。核对时点见
  [实施状态](ai-annotation-qc-p1-p2-implementation-status.md#代码核对快照)。
- **现有编号缺口（兼容暂留，不重新定义）**：编号不含窗口数组的单独编码，`window_us` 只是
  标量文本的一部分。由此 `scalarText(window_us)` 为空的数组形状窗口（以及形状不同但标量
  文本相同的两条问题）在同一列表内只靠 `n` 区分；合并后投影与明细仍需通过 `issues_ref`
  关联，ID 不能互相反推。
  - 这是**现有 ID 方案的缺口**：为兼容已落盘的 `must_handle_ids` 与审核记录，本轮**暂不迁移**
    编号算法。它是**待评估的兼容性欠账**，改版需要旧编号迁移方案与单独裁决。
  - 编号算法的改造不属 B3/B4 范围，见 §7 的阶段边界说明。

## 7. 与其它契约的关系

- 证据、候选与人工语义确认见 [ai-annotation-qc-evidence-contract.md](ai-annotation-qc-evidence-contract.md)；
  合并投影与 `evidence_ids` 并集必须与该契约的证据索引自洽。
- 报告格式版本仍为 schema=2；`issues_ref`/`issues_merged` 只在该版本内有效，schema=1 带这些
  字段一律拒收。
- 包级 `qc/index.json` 的 `issue_summaries[]` 可带逐集 `counts: {version: 1, review_rows,
  must_handle_rows, detail_rows}`，分别记录审核项 P、须处理审核项 M、原始明细 R。未合并时
  `review_rows == detail_rows`，包括问题正文存于分片的报告。旧 `count` 与 `must_handle_count`
  保留明细口径。没有 `counts` 的旧索引可通过固定 QC 版本中的逐集报告获取审核口径。
  逐集报告沿用 `qc/episodes/<六位补零集号>.json`，`issues_ref` 沿用明细分片引用。
  这些摘要用于展示，审核门槛和分页使用核验后的逐集数据。包级汇总、超限索引分片及编号迁移另行设计。

## 8. 发布门禁（澄清，未经裁决不得宣称混跑安全）

- `quality_interpretation_version=2`（随 cv=10 写入）只解决**历史回放**区分：旧日志缺该字段
  按 1 重放旧语义，新 Leader 写 2 走新语义。
- 它**不自动阻止**运行中的旧 cv=10 写入方（甚至旧血缘 cv=11 写入方）忽略该字段而与新节点
  混跑产生分叉；apply 侧“最低解释版本”水位是**事后**防降级，不能证明提交前的成员能力。
- 因此滚动升级的混跑安全性**尚未被证明**，不得以 A 的历史回放兼容当作滚动升级验证通过。
- **可复用的提交前门控已存在，但它证明的是“命令版本能力”，不是“语义解释版本能力”**：
  提交入口 `commandVersionAcceptedForSubmission`（`engine_adminqueue.cpp`）按已提交配置的
  voter/learner 已上报命令版本裁决，不足时返回 `503 cluster_version_too_old`；cv≥5 要求全部
  voter 与 learner 支持，未上报计 0 票。cv=10 的 QC 写入因此**已**受该门控约束。
- 该门控的缺口是语义：旧 cv=10 进程上报的版本同样是 10，能够通过门控，却可能不写
  `quality_interpretation_version` 或按旧语义解释新字段。所以“全体成员支持 cv=10”不等于
  “全体成员按解释版本 2 语义工作”。
- **本轮不新增 cv 协议、不修改门控算法**：`GET /v1/quality/capability` 的 `command_version`
  是只读报告，供人工核对；把它接成提交前拒绝依据需要新的解释版本协商与专门的裁决，本轮不做。
  抬高最高版本或启用预留 AI cv=12 同样需要单独裁决，本文件不授权。
- **混跑风险尚未闭环**：语义版本没有提交前协商，滚动升级窗口内旧写入方仍可能产生分叉。这是
  待裁决的风险，本文件不宣布它已解决。
- 缓解措施中，**“全部节点停机升级到同一已验收构建并禁止旧构建重新加入”只是可选待批准方案**，
  尚未批准、无演练证据；它不是既定发布前提，也不得写成“部署流程已验证”或“滚动升级已通过”。
  是否采纳、以及是否先补语义版本协商门控，由发布裁决决定。
