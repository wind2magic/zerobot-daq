#!/usr/bin/env python3
"""为 web/smoke_real_annotation.mjs 准备真实的标注数据环境（不做任何断言退让）。

职责边界（重要）：
- 本夹具**只经公开上传/发布接口造数据**，不做任何断言、不调用任何标注写接口：
  发布一个最小 LeRobot v3 形状的源包（含 HDF5 内转 provenance）、一个预览包和一个
  质检报告包。预览索引与质检报告是夹具自建的（绕过媒体生成与 QC 规则计算），
  但都由服务端真实校验：索引不合法时 prepare 会停在 QUEUED/FAILED，质检报告包
  经 converted_by/source_package/source_version 标签由**服务端**检索。
  这与 python/tests/test_annotation_smoke.py 的 `_publish_preview` 同一口径。
- 能力识别、标签、prepare、Worker 回报（conversions/claim + complete → READY）以及
  claim/draft/submit/review 全部由 web/smoke_real_annotation.mjs 自己发起，
  其中 claim/draft/submit/review 由 Chromium 里的真实交互驱动。

输出（stdout 最后一行单行 JSON，供 Node 侧解析）：
  {package_id, version, episode, camera, frame_count, duration_us,
   preview_package_id, preview_version, qc_package_id, qc_version}

用法（令牌优先取环境变量，避免出现在进程列表里）：
  SP_FIXTURE_TOKEN=<write-token> python3 web/test_fixtures/real_annotation_fixture.py \
      --endpoint http://127.0.0.1:PORT --project <32hex> --work-dir <dir>
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

kCameraKey = "cam0"
kCameraPath = f"previews/episodes/000000/{kCameraKey}.mp4"
kEpisodeIndex = 0
kFrameCount = 30
kDurationUs = 1_000_000
kFrameTimestampsUs = [33_333, 66_666, 1_000_000]
kInfoJson = {
    "codebase_version": "v3.0",
    "robot_type": "e2e",
    "fps": 30,
    "features": {
        "observation.images.cam0": {"dtype": "video", "shape": [480, 640, 3]},
        "action": {"dtype": "float32", "shape": [7]},
    },
}


def _die(str_message: str, n_code: int = 3) -> "None":
    print(f"fixture-error: {str_message}", file=sys.stderr)
    raise SystemExit(n_code)


def _import_client(str_repo_root: Path):
    """导入仓库内 sp_client（不依赖已安装包）。"""
    # 注意：sys.path 只接受 str/bytes，Path 对象会被导入系统**静默忽略**。
    v_paths = [str(str_repo_root / "python")]
    for str_path in v_paths:
        if str_path not in sys.path:
            sys.path.insert(0, str_path)
    try:
        from sp_client.client import StorageClient  # noqa: PLC0415
        from sp_client.manifest import build_manifest  # noqa: PLC0415
    except Exception as exc:  # pragma: no cover - 环境缺失
        _die(f"无法导入 sp_client（{exc}），需要仓库 python/ 目录与 requests")
    return StorageClient, build_manifest


def main() -> int:
    h_parser = argparse.ArgumentParser(description="真实标注 E2E 数据夹具")
    h_parser.add_argument("--endpoint", required=True)
    h_parser.add_argument("--project", required=True)
    # 令牌优先从环境变量读：命令行参数会出现在进程列表里（仓库规范要求凭据不进
    # 命令行），--token 仅作为本地手工调试的兜底。
    h_parser.add_argument("--token", default=os.environ.get("SP_FIXTURE_TOKEN", ""),
                          help="项目写令牌（默认取环境变量 SP_FIXTURE_TOKEN）")
    h_parser.add_argument("--work-dir", required=True)
    args = h_parser.parse_args()
    if not args.token:
        _die("缺少项目写令牌：请用环境变量 SP_FIXTURE_TOKEN 传入")

    path_repo = Path(__file__).resolve().parents[2]
    StorageClient, build_manifest = _import_client(path_repo)
    path_work = Path(args.work_dir)
    path_work.mkdir(parents=True, exist_ok=True)
    path_tmp = path_work / "upload"
    path_tmp.mkdir(exist_ok=True)
    n_serial = 0

    def _upload(client, str_name: str, by_data: bytes) -> str:
        nonlocal n_serial
        n_serial += 1
        path_file = path_tmp / f"{n_serial:03d}-{str_name}"
        path_file.write_bytes(by_data)
        return client.upload_file(path_file).str_blob_id

    client = StorageClient(
        args.endpoint,
        args.token,
        str_project=args.project,
        path_state_dir=str(path_work / "client-state"),
    )
    try:
        # 1) 最小 LeRobot v3 源包：meta/info.json + episodes/data parquet + videos mp4。
        js_v3 = {
            "ds/meta/info.json": json.dumps(kInfoJson).encode(),
            "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes-parquet-e2e",
            "ds/data/chunk-000/file-000.parquet": b"data-parquet-e2e",
            f"ds/videos/{kCameraKey}/chunk-000/file-000.mp4": b"\x00\x00\x00\x18ftypmp42video-e2e",
        }
        v_entries = [{"path": str_path, "role": "raw", "blob_id": _upload(client, Path(str_path).name, by_data)}
                     for str_path, by_data in js_v3.items()]

        # 1a) 上游闸门（0-7）：标注能力只对「由 HDF5 内转产生」的派生包开放。真实链路里
        #     Worker 的 hdf5-to-lerobot-v3 会产出 source→HDF5 归档、converted_by 标签与
        #     provenance 转换报告；这里用公开的上传/发布接口复刻同一口径（与
        #     python/tests/sp_server.py::derive_materials 一致），不绕过服务端校验。
        hpkg = client.create_package()
        hver = client.create_version(hpkg.str_package_id, 0, opt_note="e2e hdf5 archive")
        hres = client.set_manifest(
            hpkg.str_package_id, hver.n_version,
            build_manifest([{"path": "episode_386.hdf5", "role": "raw",
                             "blob_id": _upload(client, "episode_386.hdf5", b"HDF5-ARCHIVE-BYTES")}]))
        client.publish_version(hpkg.str_package_id, hver.n_version, hres.str_manifest_digest)
        v_entries.append({
            "path": "conversion/report.json",
            "role": "auxiliary",
            "blob_id": _upload(client, "conversion-report.json", json.dumps({
                "converter": {"name": "hdf5-to-lerobot-v3", "version": "1.0.0"},
                "provenance": {
                    "hdf5_digest": "0" * 64,
                    "lerobot_digest": "1" * 64,
                    "lerobot_content_digest": "1" * 64,
                    "recorder_profile": "recorder-v0-force",
                    "mapping_config_version": "1",
                    "time_axis": {"time_axis": "non_canonical"},
                },
            }).encode()),
        })

        pkg = client.create_package()
        ver = client.create_version(
            pkg.str_package_id, 0, opt_note="e2e annot source",
            opt_source={"package_id": hpkg.str_package_id, "version": hver.n_version},
        )
        js_manifest = build_manifest(
            v_entries,
            opt_device="robot-e2e",
            opt_task="e2e-pick-place",
            opt_captured_at="2026-09-24T03:00:00Z",
            opt_tags={"scene": "e2e", "converted_by": "hdf5-to-lerobot-v3@1.0.0"},
        )
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

        str_source = pkg.str_package_id
        n_source_version = ver.n_version
        # 2) 预览包（索引 + 一路相机视频 + raw 锚点）：服务端在推进 READY 时会真实校验
        #    索引结构与 source 一致性，条目缺失/来源不符都会拒绝。
        js_index = {
            "schema_version": 1,
            "source": {"package_id": str_source, "version": n_source_version},
            "cameras": [kCameraKey],
            "episodes": [{
                "episode_index": kEpisodeIndex,
                "frame_count": kFrameCount,
                "duration_us": kDurationUs,
                "frame_timestamps_us": kFrameTimestampsUs,
                "cameras": {kCameraKey: kCameraPath},
            }],
        }
        ppkg = client.create_package()
        pver = client.create_version(ppkg.str_package_id, 0, opt_note="e2e preview")
        js_preview_manifest = build_manifest(
            [
                {"path": "meta/info.json", "role": "raw",
                 "blob_id": _upload(client, "preview-info.json", json.dumps(kInfoJson).encode())},
                {"path": "previews/index.json", "role": "auxiliary",
                 "blob_id": _upload(client, "index.json", json.dumps(js_index).encode())},
                {"path": kCameraPath, "role": "auxiliary",
                 "blob_id": _upload(client, kCameraPath.rsplit("/", 1)[-1], bytes(range(256)) * 40)},
            ],
            opt_device="robot-e2e", opt_task="e2e-pick-place",
        )
        pres = client.set_manifest(ppkg.str_package_id, pver.n_version, js_preview_manifest)
        client.publish_version(ppkg.str_package_id, pver.n_version, pres.str_manifest_digest)

        # 3) 质检报告包：带 converted_by/source_package/source_version 检索标签，source 指向
        #    源包版本——浏览器端 QC 面板按这三个标签经**服务端**检索到它。报告内容为空问题集
        #    （等价于 QC Worker 判定"无问题"），因此审核面板给出"通过"决策入口。
        js_qc_index = {
            "schema_version": 1,
            "episode_index": kEpisodeIndex,
            "qc_rule_version": "qc_v2.0",
            "robot_profile_version": "robot02_v3",
            "template_versions": {"pick_place_single_arm": "tpl_v1"},
        }
        js_qc_report = {
            "schema_version": 1,
            "episode_index": kEpisodeIndex,
            "decision": "PASS",
            "priority": "P3",
            "scores": {},
            "events": [],
            "issues": [],
        }
        qpkg = client.create_package()
        qver = client.create_version(
            qpkg.str_package_id, 0, opt_note="e2e qc report",
            opt_source={"package_id": str_source, "version": n_source_version},
        )
        js_qc_manifest = build_manifest(
            [
                # 发布契约要求至少一个 raw 条目：以源包 info.json 作为 raw 锚点。
                {"path": "meta/info.json", "role": "raw",
                 "blob_id": _upload(client, "qc-info.json", json.dumps(kInfoJson).encode())},
                {"path": "qc/index.json", "role": "auxiliary",
                 "blob_id": _upload(client, "qc-index.json", json.dumps(js_qc_index).encode())},
                {"path": "qc/episodes/000000.json", "role": "auxiliary",
                 "blob_id": _upload(client, "qc-report.json", json.dumps(js_qc_report).encode())},
            ],
            opt_device="robot-e2e", opt_task="e2e-pick-place",
            opt_tags={
                "converted_by": "lerobot-event-qc@1.0.0",
                "source_package": str_source,
                "source_version": str(n_source_version),
            },
        )
        qres = client.set_manifest(qpkg.str_package_id, qver.n_version, js_qc_manifest)
        client.publish_version(qpkg.str_package_id, qver.n_version, qres.str_manifest_digest)

        js_out = {
            "package_id": str_source,
            "version": n_source_version,
            "episode": kEpisodeIndex,
            "camera": kCameraKey,
            "frame_count": kFrameCount,
            "duration_us": kDurationUs,
            "preview_package_id": ppkg.str_package_id,
            "preview_version": pver.n_version,
            "qc_package_id": qpkg.str_package_id,
            "qc_version": qver.n_version,
        }
        print(json.dumps(js_out, ensure_ascii=False))
        return 0
    finally:
        try:
            client.close()
        except Exception:  # pragma: no cover
            pass


if __name__ == "__main__":
    raise SystemExit(main())
