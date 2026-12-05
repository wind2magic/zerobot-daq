"""转换器子进程入口：读参数文件、执行转换或输入规划、写结果文件。

- 独立进程运行的原因见 `sandbox.py` 的模块注释。
- 参数文件带 `mode`：`convert`（缺省）执行转换，`plan` 执行两阶段输入的规划；
  两种模式都走同一套 Landlock allowlist 与缓存重定向。
- 参数文件与结果文件可以由父进程指定（规划与转换分目录），默认在任务工作目录内。
- 不作为公开 API。
"""

from __future__ import annotations

import json
import os
import sys
from pathlib import Path

from .sandbox import (k_arguments_filename, k_child_mode_convert, k_child_mode_plan,
                      k_result_filename, resolve_converter)
from .sandbox_child import plugin_extra_paths, setup_filesystem_sandbox

def redirect_caches(path_work: Path) -> None:
    """把第三方库的默认缓存从 `~/.cache` 重定向到任务工作目录。

    Args:
        path_work: 任务工作目录，缓存落在其下的 `cache/`。

    Note:
        - 沙箱只允许任务目录、`/tmp` 与 `/dev/shm` 可写，HOME 刻意关闭。
        - LeRobot 0.6 与 datasets 解析本地数据集时仍会在 `~/.cache/huggingface` 建缓存
          目录和文件锁，不重定向时在 Landlock 内必然 EACCES（`datasets/*.lock`）。
        - 缓存随任务目录删除，不跨任务共享，也不扩大 allowlist。
    """
    path_cache = path_work / "cache"
    map_dirs = {
        "XDG_CACHE_HOME": path_cache,
        "HF_HOME": path_cache / "huggingface",
        "HF_DATASETS_CACHE": path_cache / "huggingface" / "datasets",
        "HF_HUB_CACHE": path_cache / "huggingface" / "hub",
        "HF_LEROBOT_HOME": path_cache / "huggingface" / "lerobot",
    }
    for str_key, path_dir in map_dirs.items():
        path_dir.mkdir(parents=True, exist_ok=True)
        os.environ[str_key] = str(path_dir)


def _jsonable(v_entries: list) -> list:
    """把条目里的 Path 转成字符串，使结果可 JSON 序列化。

    Args:
        v_entries: 转换器产出的条目。

    Returns:
        新列表；`local_path` 已转字符串，父进程侧会重新包装为 Path。
    """
    v_result = []
    for item in v_entries:
        js_entry = dict(item)
        if "local_path" in js_entry:
            js_entry["local_path"] = str(js_entry["local_path"])
        v_result.append(js_entry)
    return v_result


def _child_paths(path_work: Path, v_args: list) -> tuple[Path, Path]:
    """解析参数文件与结果文件路径，并限定在任务工作目录内。

    Args:
        path_work: 任务工作目录（沙箱 allowlist 的根）。
        v_args: 命令行参数；一个参数表示两者都在工作目录内，三个参数依次是
            工作目录、参数文件、结果文件。

    Returns:
        `(参数文件, 结果文件)`。

    Raises:
        ValueError: 参数个数不对，或两个文件路径越出任务工作目录。

    Note:
        规划与转换分目录时由父进程给出显式路径；只接受工作目录内的路径，避免子进程
        被诱导读写沙箱之外的位置。
    """
    if len(v_args) == 1:
        return path_work / k_arguments_filename, path_work / k_result_filename
    path_arguments = Path(v_args[1])
    path_result = Path(v_args[2])
    path_root = path_work.resolve()
    for path_file in (path_arguments, path_result):
        try:
            path_file.resolve().relative_to(path_root)
        except ValueError as exc:
            raise ValueError(f"子进程文件路径越出工作目录：{path_file}") from exc
    return path_arguments, path_result


def _run_child(js_args: dict) -> dict:
    """按 `mode` 执行转换或规划，返回结果对象。

    Args:
        js_args: 参数文件内容。

    Returns:
        `{"ok": True, "entries": [...]}` 或 `{"ok": True, "plan": {...}}`。

    Raises:
        BaseException: 由调用方统一转成 `{"ok": False, "error": ...}`。
    """
    converter = resolve_converter(js_args.get("spec"), str(js_args["converter"]))
    str_mode = str(js_args.get("mode") or k_child_mode_convert)
    if str_mode == k_child_mode_plan:
        js_plan = converter.plan_inputs(js_args["entries"], js_args["parameters"],
                                        Path(js_args["input_dir"]))
        return {"ok": True, "plan": js_plan}
    if str_mode == k_child_mode_convert:
        v_output = converter.convert(js_args["entries"], Path(js_args["input_dir"]),
                                     Path(js_args["output_dir"]), js_args["parameters"])
        return {"ok": True, "entries": _jsonable(v_output)}
    raise ValueError(f"未知子进程模式：{str_mode!r}")


def main(v_argv=None) -> int:
    """子进程入口：建沙箱、重定向缓存、执行转换或规划并写结果文件。

    Args:
        v_argv: 命令行参数；None 时取 sys.argv。
            1 个参数：任务工作目录（参数/结果文件在目录内）。
            3 个参数：任务工作目录、参数文件、结果文件（规划用独立子目录）。

    Returns:
        退出码：0 成功，1 执行失败，2 参数不可读或用法错误，125 沙箱建立失败。
    """
    v_args = list(v_argv if v_argv is not None else sys.argv[1:])
    if len(v_args) not in (1, 3):
        print("用法: python -m sp_worker.converter_child <work_dir> "
              "[arguments_file result_file]", file=sys.stderr)
        return 2
    path_work = Path(v_args[0])
    try:
        path_arguments, path_result = _child_paths(path_work, v_args)
    except ValueError as exc:
        print(f"用法错误：{exc}", file=sys.stderr)
        return 2
    # 参数文件先读出来：spec 里的插件路径必须在建立 allowlist 之前确定，否则沙箱里
    # 按文件加载会失败并被当成"插件不可用"。读参数本身不接触凭据（只有任务参数）。
    try:
        js_args = json.loads(path_arguments.read_text("utf-8"))
    except (OSError, ValueError) as exc:
        print(f"参数文件不可读：{type(exc).__name__}: {exc}", file=sys.stderr)
        return 2
    # 直接由测试/嵌入方启动时也必须建立相同的文件 allowlist，不能因为绕过
    # sandbox.py 的父进程入口而让转换器获得宿主文件读取能力。
    try:
        setup_filesystem_sandbox(path_work, v_extra_paths=plugin_extra_paths(js_args))
    except BaseException as exc:  # noqa: BLE001 - 沙箱失败必须被父进程识别为隔离错误
        print(f"sandbox: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 125

    # 必须在任何第三方库（lerobot/datasets/huggingface_hub）导入前生效：它们在导入时
    # 读取这些环境变量并缓存路径，晚于导入再改不会生效。
    redirect_caches(path_work)

    try:
        js_result = _run_child(js_args)
    except BaseException as exc:  # noqa: BLE001 - 子进程必须把所有失败转成结果文件
        js_result = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}

    path_result.write_text(json.dumps(js_result, ensure_ascii=False), encoding="utf-8")
    return 0 if js_result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
