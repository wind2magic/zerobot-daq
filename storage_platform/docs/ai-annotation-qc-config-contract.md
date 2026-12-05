# 新版 QC 项目配置契约（v1.1）

对应方案：[ai-annotation-qc-p1-p2-implementation-plan.md](ai-annotation-qc-p1-p2-implementation-plan.md)
§4.1。本文固定字段名与语义，Worker 不再按配置字段猜测含义。

**版本：v1.1（2026-11-17）。** 相对 v1 收窄 §1 的“复检换配置 128 KiB”表述：请求侧已校验，
apply 侧只对结构与摘要做确定性复核。所有“已落地”只表示代码存在，**不表示测试通过**。

## 1. 版本与边界

- `config_contract_version` 固定为字符串 `"1"`。没有该字段的存量配置按**旧契约 0**处理：
  仍可启用与冻结，但不提供新模式的映射/阈值，对应检查进入 `insufficient/unknown`。
- 创建后不可修改；128 KiB 上限按**规范化 JSON 的 UTF-8 字节数**计算（`131072` 字节，
  `kProjectConfigMaxCanonicalBytes`），创建与合并校验。
- **复检换配置同样受 128 KiB 约束**：`recheck` 命令携带的目标配置正文在**请求侧**先做规范化
  大小校验（同一函数 `validateProjectConfigSize`、同一上限），超限一律 422 `invalid_request`，
  不进入日志。校验位置：创建路径在 `engine_workflow.cpp` 的 `project-config-create` 预检与
  apply 两处；提交冻结路径在 `workflow.cpp` 的提交校验处。
  - **apply 侧现状（逐路径不同，不能一概而论）**：
    - 创建 `create_quality_project_config`：apply 自身也调 `validateProjectConfigSize`，上限生效。
    - 提交冻结：apply 侧只核摘要一致，大小由提交路径的上限校验保证。
    - **复检换代（`target_quality_config`）**：apply 只做 `projectConfigDigest` 一致性与
      `validateProjectConfig` 结构校验，**不调** `validateProjectConfigSize`。
  - 因此“apply 收到的命令必然在限内”这一结论**依赖 Leader 侧预检全部生效**，对复检路径是
    “依赖请求侧拒绝”而非 apply 自身兜底。若未来新增写入方或绕过预检，该路径没有第二道防线。
    “复检 apply 自身也包一层大小校验”仍是**未落地的加固项**，本文件不宣称已闭合。
- 提交时随任务冻结配置正文（`parameters.quality_config`），同时保留
  `quality_config_id/digest`；Worker 必须校验正文摘要后再执行。
- 任务能力要求增加 `config_contract_versions`；Worker 按自身支持的契约版本声明。

## 2. 字段

### 2.1 顶层

| 字段 | 类型 | 说明 |
|---|---|---|
| `config_contract_version` | string | 必填，`"1"` |
| `mode` | string | 必填，`annotated_multimodal_v1` |
| `rules_version` / `extractor_version` | string | 必填非空 |
| `report_schema_version` | string | 必填，`"2"` |
| `mapping_version` | string \| 非负整数 | 必填 |
| `labels` | array | 可空；见 2.2 |
| `layout` | object | 必填；见 2.3 |
| `robot` | object | 必填；见 2.4 |
| `time` | object | 必填；见 2.5 |
| `thresholds` | object | 必填；见 2.6 |
| `training` | object | 必填；见 2.7 |
| `evidence` | object | 必填；见 2.8 |

所有对象拒绝未知字段。

### 2.2 `labels[]`

`label_id`、`name`、`event_kind`（`instant`/`interval`）、`start_definition`、
`end_definition`、`arm_requirement`（`none`/`required`/`optional`）必填；
`allowed_arms` 可选，取 `left`/`right`/`both` 的非空唯一数组。`label_id` 全局唯一。

### 2.3 `layout`

```json
{
  "cameras": [{"role": "head", "feature": "observation.images.head_0_rgb", "required": true}],
  "arms": {
    "left": {
      "recorded": {"column": "observation.state", "indices": [0,1,2,3,4,5,6],
                   "joint_names": ["l1","l2","l3","l4","l5","l6","l7"]},
      "command":  {"column": "action", "indices": [0,1,2,3,4,5,6],
                   "joint_names": ["l1","l2","l3","l4","l5","l6","l7"]}
    }
  },
  "grippers": {
    "left": {
      "recorded": {"column": "observation.state", "indices": [7], "joint_names": ["left_gripper"]},
      "command":  {"column": "action", "indices": [7], "joint_names": ["left_gripper"]},
      "normalization": {"closed_value": 0.0, "open_value": 1.0}
    }
  }
}
```

- `cameras` 1–3 项，`role`/`feature` 唯一且非空；`required` 必填布尔。
- `arms` 至少一侧；只允许 `left`/`right`；`recorded`/`command` 都必填。
- 列映射：`column` 非空；`indices` 非空、非负、严格递增；`joint_names` 与 `indices`
  等长且非空。
- `grippers` 每侧 `recorded`/`command`/`normalization` 必填；`closed_value`/`open_value`
  为有限数且不相等；内部统一 **0 闭合、1 张开**，该配置只描述原始值到这两个值的映射。

### 2.4 `robot`

```json
{"arms": {"left": {"control_mode": "position",
  "joints": [{"name": "l1", "type": "revolute", "input_unit": "rad",
              "wrap": {"value": false, "confirmed": true, "source_ref": "robot02_v3"},
              "limits": {"min": -3.1, "max": 3.1, "confirmed": true,
                         "source_ref": "robot02_v3"}}]}}}
```

- `type` 取 `revolute`/`prismatic`；`input_unit` 取 `rad`/`m`（关节内部只用这两种）。
- `wrap` 可选，对象 `{value, confirmed, source_ref}`。
- `limits` 可选，对象 `{min, max, confirmed, source_ref}`，`min < max`。
- `confirmed=true` 时 `source_ref` 必须非空。未确认的参数保持未知，不得由 Worker 代填。

### 2.5 `time`

```json
{
  "streams": {
    "state": {"timestamp_column": "timestamp", "unit": "s",
              "clock_domain": "host_monotonic", "timestamp_kind": "recorded"},
    "annotation": {"timestamp_column": "start_us", "unit": "us",
                   "clock_domain": "host_monotonic", "timestamp_kind": "recorded"}
  },
  "alignment": {"reference_stream": "state", "transform": {"scale": 1.0, "offset_us": 0},
                "max_error_us": 20000, "confirmed": false, "source_ref": ""}
}
```

- `streams` 至少一项；名称唯一；`unit` 取 `s`/`ms`/`us`；其余字段非空字符串。
  - `expected_rate_hz` 可选，正数：Worker 用它换算预期帧间隔（`1e6 / hz`），评估
    掉帧率与周期偏差；未给出时不评估（记 unknown/limitation），不回落旧 profile
    或默认 FPS。该字段只在配置里出现即视为可信来源。
- `alignment` 必填 `reference_stream`（必须存在于 `streams`）、`transform` 对象、
  非负整数 `max_error_us`、`confirmed`；确认时 `source_ref` 非空。
  - `max_error_us` 只在 `confirmed=true` 时被 Worker 用于同步偏移评估；未确认或
    缺失时偏移记 unknown 并写入 limitations，不按旧全局同步窗（20ms）判定。
  - 掉帧、周期偏差与同步偏移都只产生 MM-T02 提示（可接受限制、训练影响 none），
    不触发 REJECT；v2 的硬拒绝只来自 MM-T01 已证实的时间轴损坏。

### 2.6 `thresholds`

- `arms.<side>.joints.<joint_name>`（规范形状）或等价的平铺
  `arms.<side>.<joint_name>`（历史配置兼容）：可选 `velocity_max`、
  `acceleration_max`、`follow_error_max`（非负数）、`follow_delay_ms`、`duration_ms`
  （非负整数），`confirmed` 必填，确认时 `source_ref` 非空。关节名必须出现在
  `robot.arms.<side>.joints`。
  - 两种形状按同一套字段/类型/关节声明/确认规则校验；同一侧禁止把规范包装与平铺
    关节混用，`joints` 下同时出现对象与标量值视为形状不明确并拒绝。
  - 关节名允许就叫 `joints`：`joints` 下的值全是对象时按规范包装解释；全是标量时
    按“名为 `joints` 的平铺关节”的阈值对象解释。空 `"joints": {}` 仅在
    `robot.arms.<side>.joints` 没有同名关节时是空包装；存在同名关节时按平铺阈值
    校验，空对象会因缺少 `confirmed` 被拒绝。
  - 校验与 Worker 执行都只读原文，不改写冻结配置或其摘要。
- `grippers.<side>`：可选 `hysteresis`、`change_delta`、`follow_error`（非负数）、
  `min_hold_ms`、`oscillation_count`（非负整数），`confirmed` 必填，确认时要求
  `source_ref`。
- 两侧的 `side` 必须已在 `layout` 中声明。

### 2.7 `training`

`required_streams`、`required_rules`：字符串数组，元素非空且唯一；可空。

### 2.8 `evidence`

`search_padding_us` 可选，默认 `500000`，范围 `0..5000000`；
`chunk_size_bytes` 可选，正整数。证据目录与索引见方案 §7.4，附件预算见
[证据契约 §1](ai-annotation-qc-evidence-contract.md#1-路径与上限)（单文件 ≤4 MiB、
单集证据合计 ≤16 MiB、问题附件合计 ≤16 MiB）。

- `search_padding_us` 只扩大证据搜索窗口，不是可接受误差，也不改变硬拒绝判定。
- `chunk_size_bytes` 只影响附件分片粒度，不改变预算上限，也不能把超限报告变成合法报告。

## 3. 规范化与摘要

- 规范化 JSON：对象键按 UTF-8 字节升序、紧凑分隔符、UTF-8 原样输出；数字按 nlohmann
  3.12 的 `dump` 结果（最短往返表示，整值浮点带 `.0`）。
- 摘要：`sha256(canonical_json(config))`，小写十六进制；`config_id` 取前 32 位。
- 配置字符串拒绝 C0 控制字符（U+0000–U+001F），避免跨语言转义差异。
- 跨语言夹具：[worker/tests/fixtures/config_contract_cases.json](../worker/tests/fixtures/config_contract_cases.json)，
  C++ 与 Python 各自计算摘要并与同一期望值比较。

## 4. Worker 使用约束

- 摘要不符、契约版本高于支持范围、字段缺失导致无法执行 → `QC_FAILED`，不得改用默认值。
- 未确认的限位/环绕/对齐/阈值 → 对应检查 `insufficient/unknown`，不能当通过。
- 相机 `feature` 指向 LeRobot 视频特征，不写死 MP4 路径；逐集视频段由两阶段输入规划解析。
- 阈值语义：`max_error_us`、`velocity_max` 等只在 `confirmed=true` 且给出 `source_ref` 后
  参与判定；Worker 不代填、不改判，也不回落到旧全局同步窗或默认 FPS。
- 配置正文重算摘要与 `quality_config_digest` 不一致时整次执行失败，不得只在报告里记 limitation。
