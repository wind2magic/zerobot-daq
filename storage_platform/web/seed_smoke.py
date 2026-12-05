#!/usr/bin/env python3
"""为 Web UI 冒烟测试造种子数据（smoke_transfers.mjs、smoke_annotation_guard.mjs、
 smoke_batch5_a11y.mjs 依赖固定设备/标签/版本）。

冒烟测试断言的是具体文案与数据（device=robot-01、tags.scene=warehouse、v2 为
发布头、含 annotations/labels.jsonl）。这些数据在仓库里没有出处，此前冒烟脚本
因此无法运行。本脚本用公开 API 造出同样的数据，使冒烟可重复执行。

用法（服务端已启动）：
    python3 web/seed_smoke.py --endpoint http://127.0.0.1:18080 \
        --project <32hex> --token <写令牌>

产物：1 个数据包、2 个已发布版本（v1 只有 raw，v2 增加 annotation），
latest_version=2；raw 路径在两版之间保持一致（满足 R08 冻结约束）。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import urllib.error
import urllib.request

kDevice = "robot-01"
kTask = "capture-20260924-001"


def _post(str_endpoint: str, str_path: str, str_token: str, js_body: dict,
          opt_key: str | None = None) -> dict:
    map_headers = {"Authorization": f"Bearer {str_token}",
                   "Content-Type": "application/json"}
    if opt_key:
        map_headers["Idempotency-Key"] = opt_key
    req = urllib.request.Request(str_endpoint + str_path, method="POST",
                                data=json.dumps(js_body).encode(), headers=map_headers)
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            raw = res.read()
            return json.loads(raw) if raw else {}
    except urllib.error.HTTPError as exc:
        raise SystemExit(f"POST {str_path} 失败 {exc.code}: {exc.read().decode()[:300]}")


def _put(str_endpoint: str, str_path: str, str_token: str, js_body: dict,
         map_extra: dict | None = None) -> dict:
    map_headers = {"Authorization": f"Bearer {str_token}",
                   "Content-Type": "application/json", **(map_extra or {})}
    req = urllib.request.Request(str_endpoint + str_path, method="PUT",
                                data=json.dumps(js_body).encode(), headers=map_headers)
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            raw = res.read()
            return json.loads(raw) if raw else {}
    except urllib.error.HTTPError as exc:
        raise SystemExit(f"PUT {str_path} 失败 {exc.code}: {exc.read().decode()[:300]}")


def _upload(str_endpoint: str, str_token: str, by_data: bytes, str_key: str) -> str:
    """经分片接口上传一段字节，返回 blob_id。"""
    str_sha = hashlib.sha256(by_data).hexdigest()
    js_upload = _post(str_endpoint, "/v1/uploads", str_token,
                      {"size": len(by_data), "sha256": str_sha}, f"{str_key}-u")
    str_upload = js_upload["upload_id"]
    map_headers = {"Authorization": f"Bearer {str_token}",
                   "X-Content-SHA256": str_sha,
                   "Content-Type": "application/octet-stream"}
    req = urllib.request.Request(
        f"{str_endpoint}/v1/uploads/{str_upload}/parts/0", method="PUT",
        data=by_data, headers=map_headers)
    try:
        with urllib.request.urlopen(req, timeout=60) as _:
            pass
    except urllib.error.HTTPError as exc:
        raise SystemExit(f"分片上传失败 {exc.code}: {exc.read().decode()[:300]}")
    js_done = _post(str_endpoint, f"/v1/uploads/{str_upload}/complete", str_token, {})
    return js_done["blob_id"]


def main(v_argv=None) -> int:
    parser = argparse.ArgumentParser(description="为 Web 冒烟造种子数据")
    parser.add_argument("--endpoint", required=True)
    parser.add_argument("--project", required=True)
    parser.add_argument("--token", required=True)
    args = parser.parse_args(v_argv)
    str_ep = args.endpoint.rstrip("/")
    str_token = args.token

    by_raw = b"seed-mcap-payload" * 100
    by_annotation = b'{"frame": 1, "label": "pallet"}\n{"frame": 2, "label": "forklift"}\n'
    str_blob_raw = _upload(str_ep, str_token, by_raw, "seed-raw")
    str_blob_ann = _upload(str_ep, str_token, by_annotation, "seed-ann")

    js_pkg = _post(str_ep, "/v1/packages", str_token, {}, "seed-pkg")
    str_pkg = js_pkg["package_id"]

    # v1：只有 raw（R08 要求 raw 映射在包内冻结，v2 必须完全一致）
    js_v1 = _post(str_ep, f"/v1/packages/{str_pkg}/versions", str_token,
                  {"expected_parent_version": 0}, "seed-v1")
    n_v1 = js_v1["version"]
    js_m1 = _put(str_ep, f"/v1/packages/{str_pkg}/versions/{n_v1}/manifest", str_token, {
        "metadata": {"device": kDevice, "task": kTask,
                     "captured_at": "2026-09-24T03:00:00Z",
                     "tags": {"scene": "warehouse", "split": "train"}},
        "entries": [{"path": "raw/session.mcap", "role": "raw",
                     "blob_id": str_blob_raw}],
    })
    _post(str_ep, f"/v1/packages/{str_pkg}/versions/{n_v1}/publish", str_token,
          {"manifest_digest": js_m1["manifest_digest"]}, "seed-pub1")

    # v2：同一 raw 路径（冻结约束）+ 新增 annotation
    js_v2 = _post(str_ep, f"/v1/packages/{str_pkg}/versions", str_token,
                  {"expected_parent_version": n_v1}, "seed-v2")
    n_v2 = js_v2["version"]
    js_m2 = _put(str_ep, f"/v1/packages/{str_pkg}/versions/{n_v2}/manifest", str_token, {
        "metadata": {"device": kDevice, "task": kTask,
                     "captured_at": "2026-09-24T03:00:00Z",
                     "tags": {"scene": "warehouse", "split": "train"}},
        "entries": [{"path": "raw/session.mcap", "role": "raw", "blob_id": str_blob_raw},
                    {"path": "annotations/labels.jsonl", "role": "annotation",
                     "blob_id": str_blob_ann}],
    })
    _post(str_ep, f"/v1/packages/{str_pkg}/versions/{n_v2}/publish", str_token,
          {"manifest_digest": js_m2["manifest_digest"]}, "seed-pub2")

    print(f"package_id: {str_pkg}")
    print(f"versions: {n_v1}, {n_v2}（latest={n_v2}，device={kDevice}，"
          f"tags.scene=warehouse）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
