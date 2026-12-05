"""隔离的 AI 预览解码子进程入口（无网络、无凭据、无模型调用）。

父进程 `ai_task_run` 只把一条已校验的物料化请求写成 owner-only JSON 文档，并在固定
硬截止内等待本进程写出 JSON 结果。本模块只做本地 `cv2`/`ffprobe` 解码、缩放与 JPEG
编码；不读取平台会话、不构造 sender、不联网，也不从命令行接收凭据（环境由
`cleaned_child_env` 清理）。数据交换只用 `ai_media_ipc` 的 JSON + base64 文档，
不传 pickle，避免把子进程可控数据变成父进程的代码执行路径。

之所以必须独立进程：`cv2.VideoCapture.read()` 是同步 C 调用，Python 侧截止检查只能
在两次 `read()` 之间生效；读取本身卡住时，只有父进程终止整个进程组才能让常驻 QC
循环继续处理下一个任务。本模块不声称提供超出“独立进程 + 无凭据环境”的沙箱隔离。
"""

from __future__ import annotations

import sys
from typing import Any

from . import ai_media_ipc as ipc
from . import ai_window_media as media

# 与 ai_task_run.k_err_media_process 保持同一稳定 code；子进程不导入父模块以避免
# 把任务运行/网络依赖带进隔离边界。
k_err_child_process = "ai_task_run_media_process_failed"


def main(argv: Any) -> int:
    """读取 JSON 请求、执行指定的物料化入口并写出 JSON 结果/稳定错误码。"""
    if len(argv) != 3:
        return 2
    path_request, path_result = argv[1], argv[2]
    try:
        js_payload = ipc.read_document(path_request)
        str_method, request = ipc.decode_request(js_payload)
        # 显式进程拓扑：ffprobe 留在本解码子进程的进程组内，父 Worker 的组级
        # 硬截止清理才能覆盖它；单独使用 ai_window_media 时保持原有独立组行为。
        media.enter_supervised_decoder_process()
        if str_method == "single":
            result = media.materialize_preview_segment(request)
        elif str_method == "sync":
            result = media.materialize_sync_preview_segments(request)
        else:
            raise ValueError(ipc.k_err_ipc_invalid)
        js_out = {"schema": ipc.k_ipc_schema_version, "ok": True,
                  "result": ipc.encode_result(result)}
    except media.AiWindowMediaError as exc:
        js_out = {"schema": ipc.k_ipc_schema_version, "ok": False,
                  "code": exc.code, "message": exc.message}
    except BaseException:
        js_out = {"schema": ipc.k_ipc_schema_version, "ok": False,
                  "code": k_err_child_process}
    try:
        ipc.write_document(path_result, js_out)
    except (OSError, ValueError):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
