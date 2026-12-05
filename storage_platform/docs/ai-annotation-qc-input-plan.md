# QC 两阶段输入规划契约（V2）

对应方案 §6.2 与本次交接决策：父进程负责网络下载，**规划与执行都在无网络沙箱子进程**中完成；
规划结果只能引用固定源 Manifest 里已有的条目，不能指定任意 URL 或 Blob。

## 1. 执行链

```text
固定源版本 + Manifest
  → 父进程下载 phase-A：meta/**、目标标注 JSONL、conversion/report.json
  → 无网络规划子进程：解析目标集输入，输出 plan.json
  → 父进程校验 plan：episode、路径 ∈ Manifest、摘要/大小预算
  → 父进程下载 plan 条目（parquet / video）
  → 无网络执行子进程：convert() + QC
```

- 旧转换器（无规划方法）保持现状：`required_input_paths` 一次选定、一次下载。
- QC 转换器实现 `plan_inputs`，未实现时退化为一次下载，不得声称已完成逐集规划。

## 2. 规划输入与输出

规划子进程参数（写入工作目录的参数文件）：

```json
{
  "converter": "lerobot-event-qc",
  "entries": [{"path": "...", "role": "...", "blob_id": "...", "size": 123, "sha256": "..."}],
  "input_dir": "/.../input",
  "parameters": {"quality_config": {...}, "episodes": [0], "quality_mode": "..."}
}
```

规划结果 `plan.json`：

```json
{
  "episode_index": 0,
  "items": [
    {"path": "data/chunk-000/file-000.parquet", "kind": "parquet", "feature": "",
     "range_us": null, "size": 123, "sha256": "..."},
    {"path": "videos/observation.images.head_0_rgb/chunk-000/file-000.mp4",
     "kind": "video", "feature": "observation.images.head_0_rgb",
     "range_us": [120000, 480000], "size": 4567, "sha256": "..."}
  ],
  "insufficient": []
}
```

- `episode_index` 必须等于任务 `parameters.episodes` 的唯一元素。
- `path` 必须是 Manifest 中真实存在、大小与 `sha256` 一致的条目；父进程拒绝其他值。
- `kind` 取 `parquet` / `video`；`feature` 对视频必填，来自冻结配置 `layout.cameras[].feature`。
- `range_us` 是目标集在该 MP4 内的解码窗口（可从前置关键帧开始解码，按真实 PTS 过滤）；
  **不能承诺只下载该字节段**——LeRobot v3 的 MP4 可能跨集共享。
- `insufficient` 用于无法定位的相机/流：`[{stream, code, reason}]`，由执行阶段写入覆盖与
  `training_blockers`，不阻断其他流。

规划器不得读写网络、数据库或输入目录之外的路径；不得把 `plan.json` 之外的内容返回父进程。

## 3. 父进程校验与预算

- 计划条目数上限 `SP_QC_MAX_PLAN_ITEMS`（默认 64）。
- 计划下载总字节上限 `SP_QC_MAX_DOWNLOAD_BYTES`（默认 2 GiB）；phase-A 与计划合计超限 →
  `QC_FAILED`，**不得改成抽样检查**。
- 单文件大小取自 Manifest；实际下载后再核对 SHA-256，不符 → `QC_FAILED`。
- 路径必须是 Manifest 条目的精确字符串；拒绝绝对路径、`..`、URL、未登记路径。
- 规划与执行共用任务的租约、取消信号与超时；规划超时按执行失败处理。
- `git`/`curl` 等宿主工具不在沙箱 allowlist 内。

## 4. 失败语义

| 情况 | 结果 |
|---|---|
| 规划器异常/超时/输出非法 | `QC_FAILED`（重试按执行失败处理） |
| 计划引用未登记路径或摘要不符 | `QC_FAILED` |
| 下载/磁盘/网络失败 | `QC_FAILED` |
| 某路相机在 Manifest 中缺条目 | 执行继续，该流 `insufficient`，相应用途阻断 |
| 预算超限 | `QC_FAILED`，不降级为抽样 |

## 5. 已实现的环境变量与入口

| 变量 | 默认 | 作用 |
|---|---|---|
| `SP_QC_MAX_PLAN_ITEMS` | 64 | 计划条目上限 |
| `SP_QC_MAX_DOWNLOAD_BYTES` | 2 GiB | phase-A + 计划总字节上限；超限 QC_FAILED |
| `SP_QC_PLAN_TIMEOUT_SECONDS` | 120 | 规划子进程超时（与转换共用取消/进程组清理） |

- 入口：`converter_child.py` 参数文件 `mode=convert|plan`；`sandbox.run_planner_in_subprocess`；
  `sp_worker.input_plan.validate_plan` 做父进程校验；`runner` 只对新模式任务启用规划。
- 规划器参数会剔除审核快照等执行期大字段；执行阶段通过 `parameters.input_plan` 获得计划
  （含 `insufficient`），供后续相机覆盖与训练阻断映射使用。

## 6. 兼容

- 旧任务（无 `quality_config`、无规划器）继续 `required_input_paths` 一次下载。
- 新任务（`quality_config` 存在）若转换器未实现规划器：记录 `input_plan_missing` 限制并
  在需要逐集视频的检查上记 `insufficient`，不静默全量下载。
