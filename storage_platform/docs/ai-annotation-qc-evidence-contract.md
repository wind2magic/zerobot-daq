# QC 证据与候选附件契约（v1.1）

对应方案 §7.4、§8.1 与交接决策：证据/候选以不可变附件写入 QC 派生包，报告只保留索引；
审核语义确认绑定当前报告身份与证据 ID。

**版本：v1.1（2026-11-17）。** 相对 v1 修正 §7 合并报告计数口径（`merged_count` 是成员数，
不是吸收数），并补记“分摊校验不双计”与 `issue_id` 同源核对的现状。本文所有“已落地”只表示
代码存在，**不表示测试通过**；最终以测试代理串行回填的命令与通过数为准。

## 1. 路径与上限

```text
qc/evidence/<episode_index>/<evidence_id>.json
qc/candidates/<episode_index>/index.json
qc/candidates/<episode_index>/part-<NNN>.json
```

- 单文件 ≤ 4 MiB，单集证据合计 ≤ 16 MiB；超限整次执行失败（`QC_FAILED`），不得截断或抽样。
  合计按 `evidence_index` 声明大小累加，单个附件正文读取另受 4 MiB 上限约束。
- 候选附件采用同一预算口径：`candidates_ref` 指向的索引与 parts 单文件 ≤4 MiB，合计 ≤16 MiB。
- 路径必须是包内相对路径，不得包含绝对路径、`..` 或 URL。
- 附件随 QC 结果版本发布；证据引用的 Blob 在审核生命周期内必须受保护（删除版本/GC 前
  需确认没有当前流转引用）。

## 2. evidence_index 条目

```json
{
  "evidence_id": "e-<24hex>",
  "kind": "event_window",
  "path": "qc/evidence/0/e-<24hex>.json",
  "sha256": "<64hex>",
  "size": 1234,
  "episode_index": 0,
  "event_id": "e1",
  "streams": ["arm/left", "gripper/left"],
  "range_us": [120000, 480000],
  "timebase": {"unit": "us", "clock_domain": "host_monotonic",
               "timestamp_kind": "recorded", "reference_stream": "state"},
  "source_refs": [{"package_id": "...", "version": 3, "path": "data/chunk-000/file-000.parquet",
                   "range_us": [120000, 480000], "manifest_digest": "<64hex>"}],
  "config_digest": "<64hex>",
  "extractor_version": "fx_v1.3"
}
```

同一事件窗口的证据 ID 由 `episode|event|range|config_digest|extractor_version` 派生，同一报告
重复计算稳定；不同报告不复用旧证据 ID 作为新审核依据。

## 3. 证据文件内容

```json
{
  "schema_version": 1,
  "evidence_id": "e-<24hex>",
  "kind": "event_window",
  "episode_index": 0,
  "event_id": "e1",
  "range_us": [120000, 480000],
  "timebase": {"unit": "us", "clock_domain": "host_monotonic",
               "timestamp_kind": "recorded", "reference_stream": "state"},
  "streams": {
    "arm/left": {"joint_names": ["l1"], "samples": [{"t_us": 120000, "values": [0.1]}]},
    "arm/right": {"joint_names": ["r1"], "samples": []},
    "gripper/left": {"samples": [{"t_us": 120000, "value": 0.0}]},
    "gripper/right": {"samples": []}
  },
  "source_refs": [{"package_id": "...", "version": 3, "path": "data/chunk-000/file-000.parquet",
                   "range_us": [120000, 480000], "manifest_digest": "<64hex>"}],
  "config_digest": "<64hex>",
  "extractor_version": "fx_v1.3"
}
```

- 窗口为 `[max(集起点, start−padding), min(集终点, end+padding)]`，`padding` 取配置
  `evidence.search_padding_us`（默认 500000）；保留真实缺口，不插值、不只取标注区间。
- 左右臂、左右夹爪分别保存，不平均、不强制同步；缺失流保留空 `samples` 并在报告中
  记 `unknown`。
- 时间一律微秒，来自真实 PTS/时间戳，不用标称 FPS 重建。

## 4. candidates_ref

报告新增：

```json
"candidates_ref": {
  "path": "qc/candidates/0/index.json",
  "sha256": "<64hex>",
  "size": 1234,
  "count": 12
}
```

candidates index：

```json
{"schema_version": 1, "episode_index": 0, "count": 12,
 "parts": [{"path": "qc/candidates/0/part-000.json", "sha256": "<64hex>",
            "size": 2345, "count": 12}],
 "config_digest": "<64hex>", "extractor_version": "fx_v1.3"}
```

part：

```json
{"schema_version": 1, "episode_index": 0, "part_index": 0,
 "candidates": [{"side": "left", "kind": "open", "range_us": [1000, 2000],
                 "from_value": 1.0, "to_value": 0.0}]}
```

- 保留全部候选，不自动选最近一次作为真值；候选只供人工查看。
- 无可信阈值时 `count=0`，索引仍写出，`reason` 在覆盖/限制中说明。

## 5. 人工语义确认

审核请求新增：

```json
{
  "event_confirmations": [
    {"event_id": "e1", "semantic_status": "confirmed|rejected|unsure",
     "start_status": "confirmed|rejected|unknown",
     "end_status": "confirmed|rejected|unknown",
     "arm_status": "confirmed|rejected|not_applicable|unknown",
     "evidence_ids": ["e-<24hex>"], "reason": "..."}
  ],
  "empty_event_basis": "已提交空事件集时说明其为空的依据"
}
```

- 新版 ACCEPT 必须逐条覆盖当前报告冻结的事件 ID；空事件集必须给 `empty_event_basis`。
- `evidence_ids` 必须存在于当前报告 `evidence_index`；审核记录保存 annotation digest、
  report sha、generation、审核人与服务端时间。
- 报告或标注依据变化后旧确认不得沿用：新审核必须基于当前 `qc_ref`/`generation` 重新确认。
- 后端只核验结构与引用完整性，不自动验证人工观察真伪。

## 6. 实现备注

- `evidence_index.streams` 固定登记 `arm/left`、`arm/right`、`gripper/left`、`gripper/right`
  四条；某流没有窗口样本时保留流名与空 `samples`，表示该流未取到证据，而不是未覆盖。
- `timebase` 四个字段任一为空（存量契约 0 或配置缺时间声明）时**不生成事件证据**：
  `evidence_index` 为空，报告 `limitations` 写 `evidence_timebase_unavailable`；不塞空串
  冒充可核验时间基准。
- `source_refs` 只写完整引用：包、整数版本、安全包内路径、manifest 摘要缺一即省略该条；
  空数组表示未能绑定来源，不编造。
- 附件写盘前由转换器核对文本摘要与报告引用；报告引用的附件缺失或摘要不符时整次转换失败，
  不发布半包。

## 7. 流转投影与问题字段（评审修复）

- 流转只保存 `issue_summary`、`must_handle_issues`（≤200）、`must_handle_ids`（≤5000）、
  `issues_truncated` 与 `issues_ref`；完整问题留在报告分片，审核页按 `must_handle`/`rule`
  过滤分页读取。
- **三个计数口径分离**：`issue_summary.count`（审核项 P）、`issue_summary.must_handle_count`
  （需处理审核项 M）、`issues_ref.count`（原始明细 R）。分页 `total` 取 P 口径（带过滤时为
  过滤后的 P）；ACCEPT 逐条覆盖的是 **M**（`must_handle_ids`），P 中其余条目按
  `rule_resolutions` 批量处置；5000 门控只作用于 M；R 只受附件预算约束，不参与门控，也不得
  与 P 相加。
- 合并报告（`issues_merged=true`）：内联为非空合并投影，`issues_ref` 为原始明细。
  `merged_count` 是**该投影覆盖的审核项成员数**（≥2），吸收量是 `Σ(merged_count − 1)`；
  恒等式为 `Σ merged_count = issues_ref.count`。最严 `must_handle`/`hard_reject`/
  `training_impact`/`acceptable_limitation` 由分组键隔离，`evidence_ids` 为稳定并集。
  明细逐条按内联同口径校验并参与硬拒绝/需处理/结论推导，投影不得隐藏明细中的硬拒绝或
  需处理问题。详见 [问题分块契约 §4.1](ai-annotation-qc-issues-chunking.md#41-合并报告issues_mergedtrue)。
- **明细与投影各验一次，不双计**：合并报告的明细会重建一份正文（去掉 `issues_merged`/
  `issues_ref`，`issues` 换成明细）走完整 schema=2 结构与证据核验，其 `decision` 必须与报告
  结论一致；两份结论分别验证，明细不并入内联列表，也不进入 `issue_summary.count`。
- `evidence_ids` 回填发生在**合并之前**：先按事件/窗口从证据索引回填每条明细，再做区间合并
  取并集。先合并后回填会漏掉后段证据。
- ACCEPT 逐条确认 `must_handle_ids`，其余按 `rule_resolutions` 批量处置；批量只允许
  verified/false_positive，`accepted_limitation` 只能逐条提交。
- schema=2 问题带 `stream`（必填）、`camera`、`arm`、`measure/threshold{value,unit}`、
  `evidence_ids`、`attribution`；`evidence_ids` 在报告定稿前按事件/窗口从证据索引回填，
  无匹配证据时为空，不硬凑。
- 报告/标注依据变化后旧问题 ID、旧确认与旧限制均不得沿用；`issue_id` 绑定报告摘要与
  规则/事件/流/窗口定位。

### 7.1 非内联问题的接受限制（Leader 冻结事实）

流转只内联 ≤200 条 `must_handle_issues`；**超过内联上限的问题同样可以申请
`accepted_limitation`**，不要求该问题先出现在流转内联列表：

- Leader 预检时读取当前报告的问题集合（分块报告经 §4 分片核验后拼接），冻结
  `review_issue_facts[] = {issue_id, rule, category, hard_reject, acceptable_limitation}` 进命令；
  apply **只读冻结事实**，不回读报告、不访问文件（不做 IO）。冻结范围覆盖全部审核项，不只
  前 200 条：内联上限只影响流转携带的对象数量，不限制可申请限制的范围。
- **合并报告的读取基准是内联投影**：分页、摘要（P/M）与冻结事实都以报告内联的合并投影为
  审核项；`issues_ref` 明细只供明细追溯与二次核验。冻结路径不得改用明细列表，否则冻结的
  `issue_id` 与流转 `must_handle_ids` 对不上，审核被判 `qc_stale` 或拿错问题事实。
- 冻结事实缺字段 → `invalid_request`；未被报告标记 `acceptable_limitation=true` →
  拒绝；命中硬拒绝/身份/配置类 → 拒绝（禁止用作限制）。
- 问题不在当前报告中 → 409 `qc_stale`；报告或 generation 变化后必须重新审核。
- **`issue_id` 必须同源生成**：核验建 ID、分页与冻结事实三条路径共用同一函数
  （`sha256(report_sha256 + "/" + rule|event_id|stream|window_us + "/" + n)` 前 24 位），且
  `n` 必须取**同一列表**的位置：合并报告三条路径都取内联投影下标，非合并报告与分块报告取
  拼接后的明细下标（此时明细即审核项）。任何路径另写公式（含跨列表混用下标）都是缺陷，必须
  同源修复；不能以“第 201 条以外也对不上所以无所谓”或“序号 0 恰好一致”作为例外。
  现有编号缺口是窗口数组未单独编码（`scalarText(window_us)` 为空，数组形状窗口只靠 `n`
  区分）：为兼容存量编号本轮**暂不迁移**，属待评估的兼容性欠账，不重新定义成设计上不可消除，
  见 [问题分块契约 §6](ai-annotation-qc-issues-chunking.md#6-计数id-与已知限制)。
- 冻结事实与核验 ID 的对应关系依赖上一条：冻结读到哪份列表，`n` 就必须按哪份列表计。

> 状态：`review_issue_facts` 冻结与 apply 只读事实已落地。合并报告上三条路径（核验、分页、
> Leader 冻结）都以内联投影为列表，`n` 取投影序号：
>
> - 核验按 `jsReport.value("issues")` 逐个建 ID，合并报告该列表即内联投影；
>   `jsOriginalIssues`（明细）只用于投影复算与明细重建正文，不参与建 ID。
> - 分页与 `readQcReportIssues` 在 `issues_merged=true` 时同样返回内联投影。
>
> 该结论来自静态阅读，一致性由测试固定，未取得证据前不视为通过验收；改动后须按新快照重核。
> 核对时点见 [实施状态](ai-annotation-qc-p1-p2-implementation-status.md#代码核对快照)。

## 8. 整集审核曲线（schema=2 可选）

整集曲线是只供审核查看的附件，不属于 `evidence_index`，不参与机器结论、人工审核门槛、训练资格、冻结或导出正文。已发布 QC 包仍按既有版本引用保护；其 manifest 可列出曲线路径，不表示曲线正文是训练交付的一部分。

逐集报告可声明 `curves_ref: {path, sha256, size, schema_version}`。`path` 固定为
`qc/episodes/<六位补零集序号>.curves.json`，`sha256` 为小写 64 位十六进制，`size` 为准确字节数且不超 2 MiB，`schema_version` 为 `1`。正文也可只写 `curves_unavailable_reason`，值为 `timebase_unavailable`、`time_axis_invalid`、`insufficient_samples`、`no_streams` 或 `budget_exceeded`。两字段互斥；两者都缺的历史报告仍有效，读取端不猜路径或回填。

曲线文件包含 `schema_version: 1`、`episode_index`、`timebase`、`t_us`、`gaps_us` 和 `series`：

- `timebase` 沿用已声明的 `unit: "us"`、`clock_domain`、`timestamp_kind`、`reference_stream`。`t_us` 首项为 0，至少两项，按源帧严格递增。时间以首帧为零点，不用标称帧率推算。只有实际预览帧时间与曲线逐帧相符（允许两种取整方式带来的 1µs 误差）才开启视频联动；否则不显示同步游标、不联动定位。
- `gaps_us` 与报告的 `time_axis/MM-T02` 项相同，样本数与该项 `sample_count` 一致。`[]` 表示已核验且无缺口；区间数组的端点为相邻源帧时间，折线不跨该区间；`null` 表示连续性未核验，只画采样点，不连线。
- `series[]` 每项为 `{stream, kind, dims, values}`。`stream` 为 `arm/left`、`arm/right`、`gripper/left`、`gripper/right`，`kind` 为 `recorded`（记录）或 `command`（目标）；同一对只出现一次。按冻结布局取列与通道顺序，`values` 为逐帧数组，每行长度等于 `dims`；缺值为 `null`，无有效值的系列不返回。两种值不相互替代，不重排、插值、补零或降采样；超限明确不提供。

服务端核对声明的曲线与同一 QC 发布版本的清单及正文。读取端从当前 `qc_ref` 绑定的报告获取引用，再按固定版本核验路径、字节数和摘要；不新增接口，不使用 latest 或裸 Blob 作为身份。切集、切项目、换报告或换代均不得显示旧曲线。本节是首版契约，不表示混跑或 B4 已验收。
