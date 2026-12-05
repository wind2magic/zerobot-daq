"""storage-server 测试启动器：集成冒烟、崩溃恢复与 TLS 测试共用。

后端为分布式引擎（Raft + RocksDB + ChunkStore）。职责：启动/停止服务端子进程、
等待就绪、经 storage-server 的离线引导子命令创建项目/令牌/用户（写入引擎本地
状态机，无需数据库）。

**服务端二进制路径只经本模块解析**（`server_bin` / `server_bin_or_skip` /
`require_server_bin_for_script`）：优先级恒为 `SP_TEST_SERVER_BIN`（显式）→ 调用方
传入的默认路径 → `<仓库>/build/storage-server`。测试模块与脚本不得再自行拼
`build/storage-server`，否则指定别的构建目录（build-grpc/build-fp）时会出现
"一部分用例静默跳过、一部分用错二进制"。
"""

from __future__ import annotations

import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

import requests

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"

# 唯一默认位置；不要在别处再拼这条路径（要用默认值就调用 server_bin()）。
k_default_server_bin = k_repo_root / "build" / "storage-server"


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _env_truthy(str_env_key: str) -> bool:
    """环境变量是否为真值（1/true/yes/on，大小写不敏感）。"""
    return os.environ.get(str_env_key, "").strip().lower() in {"1", "true", "yes", "on"}


def _bin_unusable_reason(path_bin: Path) -> str | None:
    """返回二进制不可用的原因；可用则返回 None。"""
    if not path_bin.is_file():
        return "路径不存在或不是普通文件"
    if not os.access(path_bin, os.X_OK):
        return "文件没有可执行权限"
    return None


def server_bin(str_env_key: str = "SP_TEST_SERVER_BIN",
               path_default: Path | None = None) -> Path:
    """定位服务端二进制；唯一入口，优先级：显式环境变量 → path_default → 仓库默认值。

    解析顺序：`str_env_key`（默认 `SP_TEST_SERVER_BIN`）→ `path_default` →
    `<仓库>/build/storage-server`。

    - 显式配置（`str_env_key` 已设置）指向不可用路径时抛 `RuntimeError`：显式配置
      下静默退化会让"我指定了 build-grpc 的二进制"变成"用例假装跑过了"，这条通路
      比直接失败危险得多，因此显式配置不得静默跳过、也不得悄悄回退到默认值。
    - 未设置环境变量而默认路径不可用时抛 `FileNotFoundError`（沿用原有调用方语义，
      由 `server_bin_or_skip` / `require_server_bin_for_script` 决定跳过还是硬错误）。
    """
    str_explicit = os.environ.get(str_env_key, "")
    if str_explicit:
        path_bin = Path(str_explicit)
        str_reason = _bin_unusable_reason(path_bin)
        if str_reason is not None:
            raise RuntimeError(
                f"{str_env_key} 指定的服务端二进制不可用：{path_bin}（{str_reason}）。"
                f"请修正或取消 {str_env_key}；取消后回退到 {k_default_server_bin}。"
                f"显式配置无效时不会静默跳过。")
        return path_bin
    path_bin = Path(path_default) if path_default is not None else k_default_server_bin
    str_reason = _bin_unusable_reason(path_bin)
    if str_reason is not None:
        raise FileNotFoundError(
            f"未找到服务端二进制：{path_bin}（{str_reason}）。"
            f"请先 cmake --build build，或用 SP_TEST_SERVER_BIN 指定其它构建目录的二进制。")
    return path_bin


def server_bin_or_skip() -> Path:
    """pytest 模块级 gate：返回服务端二进制；缺失时按环境决定跳过还是硬错误。

    优先级与 `server_bin` 相同（`SP_TEST_SERVER_BIN` → `<仓库>/build/storage-server`）：

    1. `SP_TEST_SERVER_BIN` 已设置 → 直接用（不经过默认值）；无效则 `RuntimeError`
       ——显式配置不得静默跳过，否则"指定了别的二进制"会变成"用例无声没跑"。
    2. 否则 `SP_REQUIRE_SERVER_BIN` 为真值（`1/true/yes/on`，大小写不敏感）→ 二进制
       缺失是**硬错误**（`RuntimeError`）：CI 上的必需用例一旦静默跳过就等于没有覆盖，
       而"0 skipped"应当如实反映覆盖缺失。
    3. 否则 `pytest.skip(..., allow_module_level=True)`：保留本地开发"没编译就跳过"
       的便利，跳过原因里给出修复方式。
    """
    try:
        return server_bin()
    except FileNotFoundError as exc:
        if _env_truthy("SP_REQUIRE_SERVER_BIN"):
            raise RuntimeError(
                f"SP_REQUIRE_SERVER_BIN 已开启，{exc} "
                f"CI 必需用例不得静默跳过。") from exc
        # 延迟导入：本模块也被非 pytest 的 cluster 脚本导入，脚本侧不应依赖 pytest。
        import pytest

        pytest.skip("需要已编译的 build/storage-server（先 cmake --build build，"
                    "或用 SP_TEST_SERVER_BIN 指定）", allow_module_level=True)


def require_server_bin_for_script() -> Path:
    """非 pytest 脚本（cluster_*/compat_*/worker_* smoke）解析二进制并按结果退出。

    优先级与 `server_bin` 相同（`SP_TEST_SERVER_BIN` → `<仓库>/build/storage-server`）：

    - 显式配置无效 → 打印实际路径与修复方式，`sys.exit(2)`：显式配置不得静默跳过，
      否则脚本会以 0 退出而实际上什么都没验证（CI 会把这种"绿色"当成通过）。
    - `SP_REQUIRE_SERVER_BIN` 为真值而二进制缺失 → 同样打印错误并 `sys.exit(2)`。
    - 其它缺失情形 → 打印 `SKIP 缺少 <路径>` 并 `sys.exit(0)`，保持这些脚本当前
      "本地没编译就跳过"的行为；CI 上加 `SP_REQUIRE_SERVER_BIN=1` 即可把跳过变成失败。

    调用方在模块级调用即可：缺失时脚本以 0 退出、配置错误时以 2 退出。
    """
    try:
        return server_bin()
    except FileNotFoundError as exc:
        if _env_truthy("SP_REQUIRE_SERVER_BIN"):
            print(f"错误：SP_REQUIRE_SERVER_BIN 已开启，但{exc}", file=sys.stderr)
            sys.exit(2)
        print(f"SKIP 缺少 {k_default_server_bin}"
              f"（先 cmake --build build，或用 SP_TEST_SERVER_BIN 指定）")
        sys.exit(0)
    except RuntimeError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        sys.exit(2)


def _extract(str_stdout: str, str_field: str) -> str:
    return next(line.split(": ", 1)[1] for line in str_stdout.splitlines()
                if line.startswith(f"{str_field}:"))


def _bootstrap(*v_argv: str, path_root: Path, map_extra_env: dict | None = None) -> str:
    """运行 storage-server 的引导子命令（项目/令牌/用户初始化）。

    引导直接写引擎本地状态机（RocksDB），因此只需 STORAGE_ROOT。
    显式令牌走 SP_BOOTSTRAP_TOKEN，不得出现在命令行。
    """
    path_bin = server_bin()
    return subprocess.run(
        [str(path_bin), *v_argv],
        env=dict(os.environ, STORAGE_ROOT=str(path_root), **(map_extra_env or {})),
        capture_output=True, text=True, check=True).stdout


def bootstrap_project(str_name: str, path_root: Path) -> str:
    return _extract(_bootstrap("bootstrap-project", str_name, path_root=path_root),
                    "project_id")


def bootstrap_token(str_project: str, path_root: Path, b_write: bool = False) -> str:
    v_args = ["bootstrap-token", str_project]
    if b_write:
        v_args.append("--write")
    return _extract(_bootstrap(*v_args, path_root=path_root), "token")


def bootstrap_user(str_username: str, str_password: str, v_projects: list,
                   path_root: Path, b_admin: bool = False) -> str:
    """创建账号（distributed）：密码经 stdin 传入，不出现在命令行。

    b_admin=True 时传 `--admin`（评审方案 §5.9.3 的布尔管理员角色；在线管理入口只接受
    管理员用户会话）。"""
    v_args = ["bootstrap-user", str_username, "--display-name", str_username]
    if b_admin:
        v_args.append("--admin")
    for tp_project in v_projects:
        str_project_id, b_write = tp_project
        v_args += ["--project", str_project_id]
        if b_write:
            v_args.append("--write")
    path_bin = server_bin()
    res = subprocess.run(
        [str(path_bin), *v_args],
        env=dict(os.environ, STORAGE_ROOT=str(path_root)),
        input=str_password + "\n", capture_output=True, text=True, check=True)
    return _extract(res.stdout, "user_id")


def bootstrap_revoke_project(str_user_id: str, str_project: str, path_root: Path) -> None:
    """撤销用户对项目的授权（distributed）：验证撤权后会话不再可读该项目。"""
    path_bin = server_bin()
    subprocess.run(
        [str(path_bin), "bootstrap-revoke-project", str_user_id, str_project],
        env=dict(os.environ, STORAGE_ROOT=str(path_root)),
        capture_output=True, text=True, check=True)


# 集成用例的常用别名（均作用于分布式引擎本地状态机）。
def create_project(str_name: str, path_root: Path) -> str:
    return bootstrap_project(str_name, path_root)


def issue_token(str_project: str, path_root: Path, b_write: bool = False) -> str:
    return bootstrap_token(str_project, path_root, b_write=b_write)


def create_user(str_username: str, str_password: str, v_projects: list, path_root: Path,
                b_admin: bool = False) -> str:
    return bootstrap_user(str_username, str_password, v_projects, path_root, b_admin=b_admin)


def launch_distributed_server(path_root: Path, map_extra_env: dict | None = None,
                              path_bin: Path | None = None, n_ready_seconds: float = 30.0,
                              str_log_tag: str = "sp-dist",
                              b_tls: bool = False) -> tuple[subprocess.Popen, str]:
    """启动分布式引擎（单节点）并等待 /health/ready。

    就绪探测会等待 Raft 选出 Leader（启动需数百毫秒），因此 n_ready_seconds 默认给足。
    b_tls=True 时就绪探测使用 https 并跳过证书校验（测试自签证书）。
    """
    path_bin = path_bin or server_bin()
    n_port = free_port()
    map_env = dict(os.environ)
    map_env.update({
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1",
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port),
        "LOG_PATH": f"/tmp/{str_log_tag}.log",
        # 集成用例沿用项目令牌流程；切到账号会话前以 shadow 运行（旧 Token 认证仍
        # 可用但附 Deprecation/Sunset）。拒绝模式由专门用例显式覆盖。
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
        # 登录限流（§8.3，H2：IP 与用户名双维度）会让"错误码一致性/幂等"类用例
        # 相互干扰——同一 IP 的多次失败登录会撞上默认 10/min 的上限。测试服务器
        # 放宽上限，限流本身由 test_login_rate_limit.py 用低上限单独验证。
        "WEB_LOGIN_RATE_LIMIT": "600/min",
    })
    map_env.update(map_extra_env or {})
    str_scheme = "https" if b_tls else "http"
    h_log = open(f"/tmp/{str_log_tag}-stderr.log", "w")
    proc = subprocess.Popen([str(path_bin)], env=map_env, stdout=h_log, stderr=subprocess.STDOUT)
    try:
        tp_deadline = time.monotonic() + n_ready_seconds
        while time.monotonic() < tp_deadline:
            if proc.poll() is not None:
                raise RuntimeError(
                    f"storage-server 提前退出（code={proc.returncode}），请检查 {h_log.name}")
            try:
                if requests.get(f"{str_scheme}://127.0.0.1:{n_port}/health/ready",
                                timeout=1, verify=False).status_code == 200:
                    return proc, f"{str_scheme}://127.0.0.1:{n_port}"
            except requests.RequestException:
                time.sleep(0.2)
        raise RuntimeError(f"storage-server {n_ready_seconds:.0f} 秒内未就绪")
    except Exception:
        terminate(proc)
        raise
    finally:
        h_log.close()


# 兼容别名：多数集成用例不关心后端差异，统一走分布式启动器。
def launch_server(path_root: Path, map_extra_env: dict | None = None,
                  path_bin: Path | None = None, n_ready_seconds: float = 30.0,
                  str_log_tag: str = "sp-test",
                  b_tls: bool = False) -> tuple[subprocess.Popen, str]:
    return launch_distributed_server(path_root, map_extra_env=map_extra_env,
                                     path_bin=path_bin, n_ready_seconds=n_ready_seconds,
                                     str_log_tag=str_log_tag, b_tls=b_tls)


def terminate(proc: subprocess.Popen) -> None:
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


k_hdf5_derived_tag = "hdf5-to-lerobot-v3@1.0.0"


def derive_materials(client, v_entries, str_hdf5_digest: str = "0" * 64,
                     str_lerobot_digest: str = "1" * 64) -> tuple[list, dict, dict]:
    """把 LeRobot v3 条目集合补成「由 HDF5 内转产生」的派生包材料（0-7 上游闸门）。

    真实链路里这些由 Worker 的 `hdf5-to-lerobot-v3` 转换任务产出：派生包 `source` 指向
    HDF5 归档版本、manifest `metadata.tags.converted_by` 标记转换器、并携带
    `conversion/report.json`（provenance 含 `hdf5_digest`/`lerobot_digest`）。测试用本函数
    复刻同一口径。返回 `(v_entries + 报告条目, opt_tags, opt_source)`；已有报告条目时不重复追加。
    """
    import json
    import tempfile
    from sp_client.manifest import build_manifest

    v_out = list(v_entries)
    path_tmp = Path(tempfile.mkdtemp(prefix="hdf5-derive-"))
    path_hdf5 = path_tmp / "episode_386.hdf5"
    path_hdf5.write_bytes(b"HDF5-ARCHIVE-BYTES")
    blob_hdf5 = client.upload_file(path_hdf5)
    pkg_hdf5 = client.create_package()
    ver_hdf5 = client.create_version(pkg_hdf5.str_package_id, 0, opt_note="hdf5 archive")
    js_manifest_hdf5 = build_manifest(
        [{"path": "episode_386.hdf5", "role": "raw", "blob_id": blob_hdf5.str_blob_id}])
    res_hdf5 = client.set_manifest(pkg_hdf5.str_package_id, ver_hdf5.n_version, js_manifest_hdf5)
    client.publish_version(pkg_hdf5.str_package_id, ver_hdf5.n_version,
                           res_hdf5.str_manifest_digest)

    if not any(str(item["path"]).endswith("conversion/report.json") for item in v_out):
        js_report = {"converter": {"name": "hdf5-to-lerobot-v3", "version": "1.0.0"},
                     "provenance": {"hdf5_digest": str_hdf5_digest,
                                    "lerobot_digest": str_lerobot_digest,
                                    "lerobot_content_digest": str_lerobot_digest,
                                    "recorder_profile": "recorder-v0-force",
                                    "mapping_config_version": "1",
                                    "time_axis": {"time_axis": "non_canonical"}}}
        path_report = path_tmp / "report.json"
        path_report.write_text(json.dumps(js_report, ensure_ascii=False), encoding="utf-8")
        blob_report = client.upload_file(path_report)
        v_out.append({"path": "conversion/report.json", "role": "auxiliary",
                      "blob_id": blob_report.str_blob_id})
    return v_out, {"converted_by": k_hdf5_derived_tag}, {
        "package_id": pkg_hdf5.str_package_id, "version": ver_hdf5.n_version}
