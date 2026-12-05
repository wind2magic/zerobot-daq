# 主动学习固定证据格式 v1

本文固定主动学习证据归一化单元读取/产出的 artifact 形状，供实现、HTTP 夹具与外部交付方对齐。它与[主动学习人工工作流契约](active-learning-workflow-contract.md)配套：**本单元只做只读归一化和确认 CAS，不写库、不派发、不运行模型**。人工理由、确认和持久化由工作流/持久化单元负责。

## 1. 接口与边界

引擎侧只读入口：

```text
prepareActiveLearningEvidence(project, kind, artifact)
  kind = feedback | inventory | record
  artifact = {package_id, version, manifest_digest, path, sha256}
  成功 200：{record, guards}
  失败：{error:{code,message}}，状态沿用固定证据错误（400/403/404/409/410/413/422/503）
```

确认 CAS：

```text
activeLearningEvidenceGuardsCurrent(project, guards) -> bool
```

它只重算 guard 中捕获的元数据状态（包版本、Blob 对象、质检流转、训练 split 键），不读 Blob 正文、不读时钟、不写状态。任一前提变化都返回 `false`，调用方必须整体 409，不得落半条记录。

所有输入与产出都受硬上限约束（`include/engine/active_learning_evidence.h`）：单文件 8 MiB、单清单 512 episode、数组/字符串有界；任一超限整份拒绝，不截断后声称完整。

### 1.1 固定引用

完整 artifact 引用必须包含：

```json
{"package_id":"<32 hex>","version":2,"manifest_digest":"<64 hex>","path":"relative/path","sha256":"<64 hex>"}
```

`path` 是包内相对路径，`sha256` 是实际字节摘要。包必须属于当前项目、版本为 `PUBLISHED`、Manifest 摘要一致、路径唯一、Blob 已提交，实际字节摘要必须同时等于查询参数、Manifest 条目（若声明）与 Blob 元数据。任何不一致 fail closed。

嵌套引用可写完整 pin，也可只写 `{path,sha256}`，此时沿用顶层 artifact 的固定包/版本。**本单元会实际读取每个“计划级必需引用”的字节**（反馈嵌套证据、控制证据、使用记录、隔离数据集、派生数据条目）；只钉路径不算已解析。

### 1.2 规范 source 身份

`source_group_id` 是**规范内容身份**，必须等于已核验的原始 HDF5 文件 SHA-256（64 位小写十六进制）。别名、采集批次名、文件名和自填组名都不是 source 身份：

- 库存 episode 的 `source_group_id` 与 provenance 的 `source_group_id` 都必须等于原始 Manifest 中实际 HDF5 条目的摘要。
- 任一不一致（含用派生包摘要代替原始摘要）都使该 episode 不可进入选择，并使 `inventory_complete=false`。
- 使用记录和隔离保护也使用该规范 id；平台不会把“看起来同组”的不同摘要合并。

## 2. 反馈（kind=`feedback`）

原始文件沿用[主动学习设计 §2.2/§5.2](active-learning-design.md#22-最小字段)的字段；本单元额外要求计划级引用可读取：

- `model_evidence_refs`：至少一项固定引用。
- `data_ref`：按来源满足现有观察器形状；`offline_validation` 必须同时有 `snapshot_id`、`snapshot_sha256`、`splits_sha256`、`split` 与 `members_ref`；`robot_validation`/`online_feedback` 必须同时有 `attempts_ref` 与 `session_evidence_ref`。缺项时观察器已是 `pending`，不可规划。
- `evaluation_config_ref`、`context_mapping_ref`：固定引用。
- `groups[].source_report_refs`：非空；为空时必须给出 `source_report_gap_reason`，且仍不可规划。
- `groups[].case_refs`：可为空，但必须给出 `case_gap_reason`。
- `groups[].task_id/scene_id`：非空；同一 `(task_id,scene_id)` 重复出现视为歧义，不可规划。
- `dataset_role=independent_test`、`inspection.status!=unverified`、任一必需引用读取失败：`plannable=false`。

`plannable` 只是**有界来源资格**：固定报告、固定嵌套证据、可定位任务×场景、非独立测试、非待补/审计状态。它不等于人工确认、登记或可执行计划；人工审批由工作流单元记录。

归一化记录：

```json
{
  "schema_version": 1,
  "kind": "feedback",
  "artifact": {"project_id":"...","package_id":"...","version":2,"state":"PUBLISHED","manifest_digest":"...","path":"...","role":"auxiliary","blob_id":"...","sha256":"...","size_bytes":1234,"byte_validation":"passed","current_readable":true,"observed_at":"..."},
  "inspection": {"status":"unverified|pending|audit_only|malformed|unsupported","status_reason":null,"plannable":false,"plannable_reason":"...","audit_only":false},
  "feedback": {
    "schema_version":1,"feedback_id":"...","revision":1,"source_kind":"offline_validation|robot_validation|online_feedback","dataset_role":"validation|diagnostic|independent_test",
    "produced_by":"...","producer_version":"...","produced_at":"...","evaluation_id":"...",
    "model_ref": {"kind":"native_checkpoint|release","run_id":"...","attempt_id":"...","step":1000,"checkpoint_inventory_sha256":"...","resolution":"not_checked","comparison_digest":"<64 hex>"},
    "model_evidence_refs": [{"path":"...","sha256":"..."}],
    "data_ref": {"...":"...","members_ref":{"path":"...","sha256":"..."}},
    "evaluation_config_ref": {"path":"...","sha256":"..."},
    "context_mapping_ref": {"path":"...","sha256":"..."}
  },
  "groups": [ /* 现有观察器投影，保留原始指标/计数/引用 */ ],
  "context_mapping_ref": {"path":"...","sha256":"..."},
  "nested_refs": [{"field":"model_evidence_refs","path":"...","sha256":"...","package_id":"...","version":2,"file_size_bytes":88,"resolution":"bytes_verified"}],
  "gaps": [],
  "exclusions": [],
  "plannable": false,
  "plannable_reasons": ["required_nested_ref_incomplete"],
  "verification": {"status":"unverified","nested_ref_resolution":"bytes_verified|incomplete","byte_validation":"passed"},
  "comparability": "not_evaluated",
  "authority": "not_verified"
}
```

`feedback.model_ref` 只做结构归一化与 `comparison_digest`，不解析、不声称已核验模型身份。`groups` 里的独立测试仍保持只读审计语义。

## 3. 库存（kind=`inventory`）

### 3.1 原始文件 v1

```json
{
  "schema_version": 1,
  "inventory_id": "inv-dr02-20261015-001",
  "observed_at": "2026-10-15T03:00:00Z",
  "scope": {
    "kind": "explicit_episode_scope_v1",
    "description": "候选池：本清单枚举的批次与同源组",
    "collection_batches": ["batch-cand-a", "batch-cand-b"],
    "source_groups": ["<raw HDF5 sha 1>", "<raw HDF5 sha 2>"],
    "episode_count": 2,
    "unresolved_source_aliases": []
  },
  "reference_model_ref": {
    "kind": "native_checkpoint",
    "run_id": "run-dr02-20261015-001",
    "attempt_id": "attempt-001",
    "step": 1000,
    "checkpoint_inventory_sha256": "<64 hex>"
  },
  "context_mapping_ref": {"path": "source/task-scene-map.json", "sha256": "<64 hex>"},
  "episodes": [
    {
      "episode_id": "robot_007/batch-cand-a/attempt-000001",
      "task_id": "pick_cup",
      "scene_id": "table_01",
      "collection_batch_id": "batch-cand-a",
      "source_group_id": "<raw HDF5 sha 1>",
      "started_at": "2026-10-14T08:00:00Z",
      "original": {
        "package_id": "<32 hex>",
        "version": 1,
        "manifest_digest": "<64 hex>",
        "path": "raw/episode_1.hdf5",
        "sha256": "<raw HDF5 sha 1>"
      },
      "derived": {
        "package_id": "<32 hex>",
        "version": 2,
        "manifest_digest": "<64 hex>",
        "episode_index": 0,
        "data_entry_ref": {"path": "data/chunk-000/episode_000000.parquet", "sha256": "<64 hex>"}
      },
      "provenance_ref": {"path": "provenance/attempt-000001.json", "sha256": "<64 hex>"}
    }
  ],
  "actual_use_ref": {"package_id": "<32 hex>", "version": 3, "manifest_digest": "<64 hex>", "path": "usage/data-usage.json", "sha256": "<64 hex>"},
  "isolation_ref": {"package_id": "<32 hex>", "version": 4, "manifest_digest": "<64 hex>", "path": "isolation/protected.json", "sha256": "<64 hex>"}
}
```

`scope` 必须显式枚举批次/规范同源组，`episode_count` 必须等于实际 episodes 数；不接受裸 `inventory_complete:true`。任一 episode 身份无法解析、`source_group_id` 不是规范 raw sha、或 `unresolved_source_aliases` 非空，`inventory_complete=false`。

### 3.2 原始/派生闭包

- `original`、`derived` 必须是完整包 pin；版本必须 `PUBLISHED` 且属于当前项目。
- 派生版本的固定 `source` 必须指向 `original.package_id`/`version`；声明的 `manifest_digest`（若有）必须等于原始版本摘要。
- 派生版本 Manifest 必须含唯一 `conversion/report.json`。其 `provenance.hdf5_digest` 必须等于原始 HDF5 条目实际摘要，`provenance.lerobot_digest` 必须是 SHA-256，`provenance.episode_map`（兼容顶层）必须把 `derived.episode_index` 唯一映射到原始 HDF5 路径。
- `derived.data_entry_ref` 必须命中派生 Manifest 唯一、已提交、摘要一致的文件；不接受只写 `episode_index`。
- `provenance_ref` 必须可读且内容满足 §3.3。

### 3.3 provenance 记录（人工结果 + 全程纯遥操作）

```json
{
  "schema_version": 1,
  "episode_id": "robot_007/batch-cand-a/attempt-000001",
  "collection_batch_id": "batch-cand-a",
  "task_id": "pick_cup",
  "scene_id": "table_01",
  "started_at": "2026-10-14T08:00:00Z",
  "recording_status": "saved",
  "outcome": "success",
  "outcome_source": "operator",
  "marked_by": "operator_001",
  "marked_at": "2026-10-14T08:02:00Z",
  "source_group_id": "<raw HDF5 sha 1>",
  "control": {
    "mode": "teleop_only",
    "coverage": "complete",
    "autonomous_intervals": 0,
    "takeover_count": 0,
    "evidence_ref": {"path": "provenance/control-000001.jsonl", "sha256": "<64 hex>"}
  }
}
```

- `episode_id`、`collection_batch_id`、`task_id`、`scene_id` 必须与库存声明一致；`started_at` 是源时间，缺失即未知（不回退 mtime）。
- `outcome=success` 且 `outcome_source=operator` 才算可信人工结果；录制器 `result_raw`、固定 `control_mode` 或自填 `teleop_only` 不够。
- `control.evidence_ref` 必须实际读取并校验字节；全程纯遥操作要求 `mode=teleop_only`、`coverage=complete`、无自主区间、无接管。
- 即使仍待标注（`awaiting_annotation`），也必须先满足以上人工结果与全程遥操作；否则为 `pending_evidence`。

### 3.4 质量资格

`review_eligibility` 只来自服务端既有质检流转与 `workflow::admission`：

| 条件 | 资格 |
| --- | --- |
| provenance 冲突 / 身份矛盾 / 质量流转不可读 | `invalid` |
| provenance 缺失或不完整 | `pending_evidence` |
| 流转 `QUARANTINED` 或审核 `REJECT_DATA` | `rejected` |
| 流转 `APPROVED` 且 admission eligible | `approved` |
| 流转 `APPROVED` 但 admission 不 eligible；`RETURNED`/`NEEDS_CONFIRMATION`/`QC_FAILED` | `pending_evidence` |
| 无流转或其它进行中状态 | `awaiting_annotation` |

证据文件里的 `qualification`、`eligible` 不参与判定。

### 3.5 实际使用（usage）

顶层 `actual_use_ref` 指向固定使用证据：

```json
{
  "schema_version": 1,
  "reference_checkpoint_ref": {
    "kind": "native_checkpoint",
    "run_id": "run-dr02-20261015-001",
    "attempt_id": "attempt-001",
    "step": 1000,
    "checkpoint_inventory_sha256": "<64 hex>",
    "parent_comparison_digest": "<上一检查点 comparison_digest 或 null>"
  },
  "parent_chain": [
    {
      "kind": "native_checkpoint",
      "run_id": "run-dr02-20261014-001",
      "attempt_id": "attempt-001",
      "step": 500,
      "checkpoint_inventory_sha256": "<64 hex>",
      "parent_comparison_digest": null
    }
  ],
  "runtime_lists": [
    {
      "runtime_id": "trainer-dr02-20261015",
      "checkpoint_ref": {
        "kind": "native_checkpoint",
        "run_id": "run-dr02-20261015-001",
        "attempt_id": "attempt-001",
        "step": 1000,
        "checkpoint_inventory_sha256": "<64 hex>"
      },
      "records_ref": {"path": "usage/runtime-20261015.json", "sha256": "<64 hex>"}
    }
  ]
}
```

每个 `records_ref` 必须实际读取，内容为：

```json
{
  "schema_version": 1,
  "checkpoint_ref": {"kind":"native_checkpoint","run_id":"...","attempt_id":"...","step":1000,"checkpoint_inventory_sha256":"..."},
  "consumed_episode_ids": ["robot_007/batch-cand-a/attempt-000001"],
  "consumed_source_group_ids": ["<raw HDF5 sha 1>"],
  "snapshot_contains_episode_ids": ["<仅诊断，不参与使用判定>"]
}
```

闭合规则：

- `reference_checkpoint_ref` 必须与库存 `reference_model_ref` 归一化后相同。
- `parent_chain` 按 oldest→newest 排列；**每个条目都必须显式带 `parent_comparison_digest`**：首项必须显式 `null`，后续项必须是规范 SHA-256 且等于上一项摘要；参考检查点也必须显式带 `parent_comparison_digest`，有链时等于链尾摘要，空链时必须显式 `null`。字段缺失、非规范、重复或断链都使 `usage_complete=false`。
- 参考检查点 + 每个父链检查点都必须有且仅有一条 `runtime_list`；每条的 `records_ref` 必须独立固定、可读、`checkpoint_ref` 与所属检查点一致。缺失、重复、额外或读取失败都使 `usage_complete=false`。
- 只接受显式 `consumed_episode_ids`/`consumed_source_group_ids`；`consumed_source_group_ids` 每项必须是规范 64 位小写 SHA-256（原始 HDF5 内容身份）。缺失、非字符串或非规范摘要使 `usage_complete=false`，已有效的显式命中仍保留；`snapshot_contains_episode_ids` 永不当作已使用。
- 不使用 `complete`/`checked` 布尔值作为闭合证明；闭合由上述覆盖关系推导。
- 不完整时，未命中 episode 的使用状态为 `unknown`；命中仍确定性记为 `used`，但不得据不完整范围断言“未使用”。

### 3.6 隔离（isolation）

```json
{
  "schema_version": 1,
  "scope": {
    "kind": "external_evaluation_scope_v1",
    "datasets": [
      {
        "dataset_id": "val-dr02-20261015",
        "dataset_ref": {"path": "isolation/val-members.json", "sha256": "<64 hex>"},
        "signed_off_by": "data_owner_001",
        "signed_off_at": "2026-10-15T02:30:00Z",
        "unresolved_source_aliases": [],
        "protected_episodes": [
          {
            "episode_id": "robot_007/batch-val/attempt-000001",
            "collection_batch_id": "batch-val",
            "source_group_id": "<raw HDF5 sha>"
          }
        ]
      }
    ]
  }
}
```

`dataset_ref` 必须指向固定的 v1 数据集成员文件，其正文：

```json
{
  "schema_version": 1,
  "protected_episodes": [
    {
      "episode_id": "robot_007/batch-val/attempt-000001",
      "collection_batch_id": "batch-val",
      "source_group_id": "<raw HDF5 sha>"
    }
  ]
}
```

- 只接受外部评估数据集负责人显式签核的范围，不接受“平台全部数据”声明。
- 每个数据集必须有固定 `dataset_ref`（实际读取并解析）、`signed_off_by`、`signed_off_at`、非空 `protected_episodes`。
- 签核摘要的 `protected_episodes` 必须与固定 `dataset_ref` 正文**逐三元组完全相等**（不能是子集，也不能多出）；重复、缺失、省略、非法或不可解析的成员都使 `isolation_complete=false` 并写 gap。若省略签核摘要，则只使用固定正文，且正文必须自洽。
- 保护三元组的 `source_group_id` 必须是规范 raw sha；重复、冲突或无法解析的别名都使 `isolation_complete=false`。
- 平台还会合并 `training/split/<project>/<batch>` 与 `training/source-split/<project>/<source>` 中当前非 `train` 的划分：命中库存 episode 的批次/同源即追加保护；split 值未知或读取失败也 fail closed。
- `inventory_complete=false` 或 `isolation_complete=false` 时不得声明覆盖完整或生成确定名单。

### 3.7 归一化记录

```json
{
  "schema_version": 1,
  "kind": "inventory",
  "artifact": { /* 同 §2 artifact 形状 */ },
  "inventory_id": "...",
  "observed_at": "...",
  "scope": { /* 原始显式 scope */ },
  "reference_model_ref": { /* 归一化模型身份 + comparison_digest */ },
  "context_mapping_ref": {"package_id":"...","version":2,"manifest_digest":"...","path":"...","sha256":"..."},
  "selection_input": {
    "episodes": [{
      "episode_id":"...","task_id":"...","scene_id":"...","collection_batch_id":"...",
      "source_group_id":"<raw HDF5 sha>","started_at":"...|null",
      "original":{"package_id":"...","version":1,"manifest_digest":"..."},
      "derived":{"package_id":"...","version":2,"manifest_digest":"...","episode_index":0},
      "source_evidence":{"path":"...","sha256":"..."},
      "review_eligibility":"pending_evidence|awaiting_annotation|approved|rejected|invalid"
    }],
    "protected_episodes":[{"episode_id":"...","collection_batch_id":"...","source_group_id":"<raw sha>"}],
    "consumed_episode_ids":["..."],
    "consumed_source_group_ids":["<raw sha>"],
    "inventory_complete":true,
    "isolation_complete":true,
    "usage_complete":true,
    "inventory_gaps":[],"usage_gaps":[],"isolation_gaps":[]
  },
  "watermark": {
    "inventory_id":"...","observed_at":"...","artifact_sha256":"...",
    "selection_input_sha256":"...","usage_ref_sha256":"...","isolation_ref_sha256":"..."
  },
  "episodes": [ /* 逐 episode 归一化：original/derived/data_entry/provenance/review_basis/gaps */ ],
  "usage": { /* status, checkpoints, runtime_lists, consumed ids, snapshot ids(诊断), gaps */ },
  "isolation": {
    "status": "complete|incomplete|missing|invalid|unavailable",
    "datasets": [{
      "dataset_id":"...","signed_off_by":"...","signed_off_at":"...",
      "dataset_ref":{"package_id":"...","version":1,"manifest_digest":"...","path":"isolation/val-members.json","sha256":"..."},
      "protected_count":1,"membership_source":"signed_off_summary_exact|pinned_dataset_doc"
    }],
    "protected_episodes": [], "platform_split_protections": [], "gaps": []
  },
  "gaps": [],
  "plannable": true,
  "plannable_reasons": [],
  "verification": {"status":"unverified","byte_validation":"passed","inventory_scan_complete":true}
}
```

`selection_input` 是后续选择策略（`batch_round_robin_v1`）的唯一输入接口；`watermark` 是内部生成的确定性摘要，不含时钟，可用于确认 CAS 之外的展示/对账。工作流在草稿/确认时可通过 `record.isolation.datasets[].dataset_ref`（完整 `{package_id,version,manifest_digest,path,sha256}`）与所选报告的 `members_ref` / 数据集成员引用逐项对账和关联。

## 4. 结果/执行记录（kind=`record`）

原始记录沿用[主动学习设计 §5.5](active-learning-design.md#55-实际复采反馈片段)的字段。本单元默认只验证顶层固定文件与形状并标注 `unverified`；仅当 episode 证据声明完整库存单 episode 形状时才做下述严格资格复核，且不影响记录级审计状态。

- 必须：`schema_version=1`、`result_id`、`revision>0`、`plan_id`、`plan_revision>0`、`produced_by/producer_version/produced_at`。
- `collection_task_ref` 必须含 `collection_task_id`、正整数 `revision`、`sha256`。
- `execution_order_refs`、`subsequent_feedback_refs` 只能是固定引用数组（每项必须有 `sha256`）。
- `episodes[]` 必须有 `episode_id`、固定 `episode_evidence_ref`；可选 `derived_ref`（完整包 pin + `episode_index`）。`episode_evidence_ref` 会在同项目/租户下实际读取并核对摘要：可读时输出 `resolution="bytes_verified"`、`byte_validation="passed"`、`current_readable=true` 并加入 package/object guard；不可读时输出 `resolution="pending_or_unavailable"`、`byte_validation="not_performed"`、`current_readable=false`（附稳定 `read_error`），**不得**声称已校验。
- 声明的 `qualification`、`target_met`、`counts`、`eligible` 不当作已裁决事实；本单元输出 `declared_*`/`declared_qualification_trusted=false`。
- 可选 `derived_ref` 存在时，会读取服务端质检流转与 `workflow::admission`，输出逐 episode `admission`；否则 `reasons=["derived_ref_missing"]`。
- 严格资格复核仅当 `episode_evidence_ref` 可读且其 JSON 声明完整库存单 episode 形状（`episode_id/task_id/scene_id/collection_batch_id/source_group_id`、完整 `original`/`derived` + `data_entry_ref`、`provenance_ref`）时尝试；复用库存 episode 复核，验证固定转换、原始/派生身份、全程纯遥操作与操作员成功。记录顶层 `episode_id/task_id/scene_id/collection_batch_id` 必须与该 episode 一致。还必须满足**服务端**质检流转 `state=APPROVED`、`workflow::admission` eligible、`annotation_version` 精确等于派生版本、`training_evidence` 的 task/scene/batch 与 episode 一致；源时间必须可被 `parseRfc3339` 解析，并输出规范化 RFC3339。任一项失败、证据读取失败或形状不完整都只输出 `qualified_evidence=null` 与 `verified_episode_reasons`，不据 payload 自填 `qualified`/`eligible` 放行。相关包、Blob、质检流转与 split 状态全部进入 guards。
- 记录顶层 `qualified_evidence` 仅在存在合格 episode 时输出服务端对象，否则 `null`；逐 episode 同时保留 `verified_episode`、`verified_episode_reasons`、`qualified_evidence` 审计字段。确认后的采集时间、计划匹配、既有库存排除与去重由状态/持久化单元处理，不在本单元生成。

归一化记录：

```json
{
  "schema_version": 1,
  "kind": "record",
  "artifact": { /* 同 §2 */ },
  "result_id": "...", "revision": 1, "plan_id": "...", "plan_revision": 1,
  "produced_by": "...", "producer_version": "...", "produced_at": "...",
  "task_id": "...", "scene_id": "...", "collection_batch_id": "...",
  "collection_task_ref": {"collection_task_id":"...","revision":1,"sha256":"..."},
  "execution_order_refs": [ /* 原样固定引用 */ ],
  "episodes": [{
    "episode_id":"...","recording_status":"saved|not_saved",
    "operator_outcome":"success|partial_success|failure|ambiguous",
    "declared_qualification":"qualified|rejected|excluded_*",
    "declared_qualification_trusted":false,
    "verified_episode":false,
    "verified_episode_reasons":["annotation_version_mismatch"],
    "qualified_evidence":null,
    "admission":{"eligible":false,"reasons":["derived_ref_missing"]},
    "episode_evidence_ref":{
      "package_id":"...","version":1,"manifest_digest":"...","path":"...","sha256":"...",
      "resolution":"bytes_verified|pending_or_unavailable",
      "byte_validation":"passed|not_performed",
      "current_readable":true,
      "read_error":"not_found (仅 pending/unavailable)"
    }
  }],
  "declared_counts": { /* 原样 + computed 小计 */ },
  "target": 3, "shortfall": 2, "target_met": false,
  "training_usage": {"status":"unknown","verified":false},
  "subsequent_feedback_refs": [],
  "qualified_evidence": {
    "episode_id":"robot_007/batch-cand-a/attempt-000001",
    "source_group_id":"<raw HDF5 sha>",
    "collection_batch_id":"batch-cand-a",
    "task_id":"pick_cup",
    "scene_id":"table_01",
    "started_at":"2026-10-14T08:00:00Z"
  },
  "verification": {"status":"unverified","reason":"fixed_file_not_adjudicated","byte_validation":"passed"},
  "case_status":"unverified",
  "result_status":"unverified"
}
```

### 4.1 标注、质量、训练和后续验证结果

`POST /v1/active-learning/plans/{id}/records` 的 `kind` 为 `annotation`、`quality`、
`training` 或 `validation` 时，`artifact` 使用下列类型化记录，不需要采集任务、执行单或复采尝试列表。
`recollection` 继续使用上文的复采记录格式。

四种记录共有 `schema_version:1`、`result_type`（必须等于请求 `kind`）、`result_id`、正整数 `revision`、
`plan_id`、正整数 `plan_revision`、`task_id`、`scene_id`、`produced_by`、`producer_version`、
带时区的 `produced_at`。它们只能关联已确认的精确计划版本和该版本中的任务×场景。下面的 `_ref`
均为固定文件引用，支持完整包版本引用或当前结果包内的相对 `{path,sha256}`，核对实际文件字节。

| `result_type` | 结果特有字段 | 固定文件校验与输出边界 |
| --- | --- | --- |
| `annotation` | `episode_id`、`annotation_ref` | 固定文件 v1 包含 `episode_id`、`package_id`、`episode_index`、`annotation_version`、`annotation_digest`、`submitted_by`、`submitted_at`；集号和派生包与确认名单条目对应。登记外部提交证据，不等同于 QC 或审核通过。 |
| `quality` | `episode_id`、`qc_ref`、`review_ref` | 两份 v1 文件的 episode、包、集号、标注版本和标注摘要必须一致。QC `decision` 为 `PASS`/`REJECT`；审核为 `APPROVE`/`REJECT`，带 `reviewed_by`、`reviewed_at`、实际 QC 文件的 `qc_sha256`。登记所报告的决定，不据此改变服务端现有质量状态。 |
| `training` | `usage_ref` | 引用固定的血缘 `data_usage` v1 检查点消费记录；保留 run、attempt、快照、检查点、覆盖范围及实际使用条目声明。train、val、test 不混用，仅列入快照不能证明消费，缺记录也不等于未消费。恢复来源、窗口和标注引用以 `declarations` 保留，状态为 `reported_not_resolved`。 |
| `validation` | `feedback_ref` | 引用固定的 `evaluation-feedback.json` v1（见 §2），验证报告必须有与计划分组对应的指标或观察。独立测试只供审计，不建立薄弱项或效果改善结论；未运行新验证，也不自动判定可比。 |

查询已确认版本或导出时，类型化结果保留在 `records[].record`，并列出固定文件引用、审计状态和该类型的归一化证据。
同一计划版本、类型、`result_id/revision` 同摘要只登记一次，异摘要返回冲突。不触发质检、训练、验证、部署或采集，
也不增加复采目标的已合格计数；复采入账仍按独立的复采核验规则执行。
cv15 对已经读取的证据保存服务端实际观察到的 `blob_id`、`size_bytes`，提交时再次核对清单条目与同一 Blob。
同一 Blob 可有多个固定路径；逐路径核对清单映射。历史 cv14 守卫不套用这套新规则。

## 5. 确认 CAS guards

```json
{
  "schema_version": 1,
  "project_id": "proj1",
  "complete": true,
  "packages": [{"package_id":"...","version":2,"present":true,"state":"PUBLISHED","manifest_digest":"...","digest":"<canonical projection sha>"}],
  "objects": [{"blob_id":"...","path":"...","expected_sha256":"...","expected_size_bytes":1234,"present":true,"state":"COMMITTED","sha256":"...","size_bytes":1234,"digest":"<canonical projection sha>"}],
  "quality": [{"package_id":"...","episode_index":0,"present":true,"state":"APPROVED","revision":3,"digest":"<canonical flow sha>"}],
  "splits": [{"kind":"batch|source","key":"...","present":true,"split":"val","digest":"<canonical split sha>"}]
}
```

- `complete=false` 或任一条目不可读：确认必须失败。
- 重算使用相同规范化投影；`observed_at`、人工理由、展示时间不进入 guard。
- 包版本、Blob 对象状态/摘要/大小、质检流转全文摘要、split 值任一变化都使 CAS 失败。
- 质检 guard 绑定资格判定实际使用的那一次读取快照，不在构建 guard 时重新读取并替换；同一 `(package_id, episode_index)` 在本次准备中出现多次时必须逐字一致，否则 `guards.complete=false`、相关 episode 不可计入 `qualified_evidence`。准备后发生吊销只会在 apply CAS 时被新读取发现并拒绝；同一秒内的采集时间边界由状态/持久化单元按拒绝相等边界处理。

## 6. 合成夹具（HTTP/引擎测试）

不要复制示例摘要；夹具必须对真实字节计算 SHA-256。推荐步骤：

1. 用现有上传 API（`createUpload` → `putPart` → `completeUpload`）保存每个文件，得到 `blob_id`。
2. 创建包与版本（`createPackage` → `createVersion`），用 `setManifest` 写入条目 `{path,role,blob_id}`；`publishVersion` 发布。
3. 按发布后的版本记录计算/读取：`package_id`、`version`、`manifest_digest`、`path`、`sha256`（Blob 实际摘要）。
4. 最小可信库存夹具：
   - 原始包：`raw/episode_1.hdf5`（任意非空字节，代表 HDF5；测试不需真实 HDF5 内容）。
   - 派生包：`conversion/report.json`（含 `provenance.hdf5_digest`=原始 HDF5 sha、`lerobot_digest`=64 hex、`episode_map`=`[{ "episode_index":0,"path":"raw/episode_1.hdf5" }]`）、`data/chunk-000/episode_000000.parquet`。
   - 派生版本 `source` 指向原始包/版本（通过 `createVersion(..., source=...)` 或现有命令携带）。
   - provenance、control、usage、records、isolation 文件按 §3 保存并填真实摘要。
   - `inventory.json` 的 `source_group_id` 与 provenance 的 `source_group_id` 都填原始 HDF5 sha；`scope.source_groups` 同一值。
5. 质量流转：需要 `approved` 时，按现有标注/QC/审核流程提交并审核通过；测试只做候选池可接受 `awaiting_annotation` 时可不建流转。
6. split 保护：通过现有冻结快照流程把某 batch/source 分到 `val`/`test`；或在引擎单测中直接向 `training/split/...` 写入同形记录（只用于测试）。
7. 调用 `prepareActiveLearningEvidence(project, "inventory", artifactRef)`，断言：
   - `record.selection_input.inventory_complete/isolation_complete/usage_complete`；
   - `record.selection_input.episodes[].source_group_id` 等于原始 HDF5 sha；
   - `record.selection_input.protected_episodes` 同时包含外部数据集与平台 val/test 成员；
   - `guards.complete=true`，随后调用 `activeLearningEvidenceGuardsCurrent` 返回 true；改动版本/对象/流转/split 后返回 false。

反馈夹具最少需要：反馈文件 + `model_evidence_refs`、`data_ref.members_ref`、`evaluation_config_ref`、`context_mapping_ref`、每组 `source_report_refs` 的实际文件；所有文件与反馈文件放在同一发布版本（或用完整 pin）。缺任一文件的反馈只能得到 `plannable=false`。

## 7. 失败与保守分类

- 顶层 artifact 不可读/摘要不符：`400/404/409/410/413/422/503`，不返回半份 record。
- 嵌套 episode 证据不可读/矛盾：该 episode `review_eligibility=invalid|pending_evidence`，写 gap，并使 `inventory_complete=false`；不得伪造完整。
- usage/isolation 缺失或不完整：对应 `_complete=false`；未命中使用状态为 `unknown`，不声称未使用。
- 独立测试、待补、审计状态：可展示/审计，但 `plannable=false`。
