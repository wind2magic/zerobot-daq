"""测试用两阶段输入转换器：不依赖真实数据集，按参数返回固定计划。

- 由 `test_input_plan.py` 通过 `converter_spec` 的 `module_file` 在沙箱子进程里加载，
  因此模块内不能有 pytest 夹具或测试函数。
- `initial_input_paths` 只选元数据/标注/转换报告；`plan_inputs` 固定选目标集的 data
  与 head 相机视频，尺寸与摘要从传入 Manifest 条目复制（父进程会逐项核对）。
"""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Dict, List


class PlanStubConverter:
    """两阶段输入的确定性桩转换器。"""

    name = "plan-stub"
    version = "1.0.0"

    def initial_input_paths(self, v_entries: List[Dict], js_parameters: Dict) -> List[str]:
        """phase-A：只下载元数据、目标集标注 JSONL 与转换报告。"""
        v_episodes = js_parameters.get("episodes") or []
        n_target = int(v_episodes[0]) if len(v_episodes) == 1 else None
        v_paths = []
        for js_entry in v_entries:
            str_path = str(js_entry.get("path") or "")
            if str_path.startswith("meta/") or str_path.endswith("conversion/report.json"):
                v_paths.append(str_path)
                continue
            if "/lerobot_events/" not in str_path or not str_path.endswith(".jsonl"):
                continue
            js_match = re.search(r"episode-(\d+)\.jsonl$", str_path)
            if n_target is None or not js_match or int(js_match.group(1)) == n_target:
                v_paths.append(str_path)
        return v_paths

    def required_input_paths(self, v_entries: List[Dict], js_parameters: Dict) -> List[str]:
        """旧任务路径：全量下载（用于验证新旧分派）。"""
        return [str(js_entry.get("path") or "") for js_entry in v_entries]

    def plan_inputs(self, v_entries: List[Dict], js_parameters: Dict,
                    path_input_dir: Path) -> Dict:
        """返回固定计划：目标集 data parquet + head 相机视频段。"""
        map_entries = {str(js_entry.get("path") or ""): js_entry
                       for js_entry in v_entries}
        n_target = int((js_parameters.get("episodes") or [0])[0])
        if js_parameters.get("bad_plan_episode"):
            n_target += 1
        v_items = []
        for str_path, str_kind, str_feature, v_range in (
                ("data/chunk-000/file-000.parquet", "parquet", "", None),
                ("videos/observation.images.head_0_rgb/chunk-000/file-000.mp4",
                 "video", "observation.images.head_0_rgb", [0, 1_000_000])):
            js_entry = map_entries[str_path]
            v_items.append({
                "path": str_path, "kind": str_kind, "feature": str_feature,
                "range_us": v_range, "size": int(js_entry.get("size") or 0),
                "sha256": str(js_entry.get("sha256") or ""),
            })
        return {"episode_index": n_target, "items": v_items, "insufficient": []}

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """携带 raw，另写一份执行阶段可见的输入清单与计划。"""
        v_paths = sorted(str(path_file.relative_to(path_input_dir))
                         for path_file in Path(path_input_dir).rglob("*")
                         if path_file.is_file()
                         and "/.sp_client/" not in f"/{path_file.relative_to(path_input_dir).as_posix()}")
        path_out = path_output_dir / "qc/seen.json"
        path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(json.dumps({
            "paths": v_paths,
            "input_plan": js_parameters.get("input_plan"),
        }, ensure_ascii=False), encoding="utf-8")
        v_output = [{"path": str(js_entry["path"]), "role": str(js_entry.get("role") or "raw"),
                     "source": "carry", "blob_id": str(js_entry["blob_id"])}
                    for js_entry in v_entries if str(js_entry.get("role")) == "raw"]
        v_output.append({"path": "qc/seen.json", "role": "auxiliary",
                         "source": "converted", "local_path": path_out})
        return v_output
