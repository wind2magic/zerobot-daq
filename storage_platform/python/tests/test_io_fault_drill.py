"""io_fault_drill 的单元测试：内存版 storage-server + fake 进程，不启动真实服务端。

覆盖：缺二进制/无可用注入点必须 exit 2（SKIP，不能 exit 0 冒充通过）、写失败+重启干净
的通过路径、假成功/重启后残缺会话被拼成对象必须 exit 1（反向断言失败不会被吞）、
注入未命中判 SKIP、连接中断（对应 RLIMIT_FSIZE 的 SIGXFSZ 崩溃）被记录、以及
dry-run/self-check 的快速路径。
"""

from __future__ import annotations

import json
import re
from pathlib import Path

import pytest


@pytest.fixture()
def io_drill(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import io_fault_drill

    return io_fault_drill


class FakeProc:
    def __init__(self):
        self.n_code: int | None = None

    def poll(self):
        return self.n_code

    def terminate(self):
        self.n_code = 0

    def wait(self, timeout=None):
        return self.n_code

    def kill(self):
        self.n_code = -9


class FakeCluster:
    """只实现演练用到的路由；b_injected=True 表示当前是"带注入"的那次启动。"""

    def __init__(self, str_part="fail", str_complete="fail", str_restart_complete="fail"):
        self.str_part = str_part
        self.str_complete = str_complete
        self.str_restart_complete = str_restart_complete
        self.b_injected = True
        self.proc = FakeProc()
        self.uploads: dict[str, dict] = {}
        self.blobs: dict[str, bytes] = {}
        self.v_calls: list[tuple[str, str]] = []
        self.n_next = 1

    def call(self, str_method: str, str_url: str, by_body: bytes | None = None,
             map_headers: dict | None = None, n_timeout: float = 30.0):
        self.v_calls.append((str_method, str_url))
        str_path = re.sub(r"^https?://[^/]+", "", str_url).split("?")[0]
        if str_method == "GET" and str_path == "/health/ready":
            return 200, b"{}"
        if str_method == "POST" and str_path == "/v1/uploads":
            # 真实服务端要求幂等键；返回 400 会让整个演练在 create 阶段假失败。
            assert map_headers is not None
            assert re.fullmatch(r"io-fault-[0-9a-f]{32}",
                                map_headers.get("Idempotency-Key", ""))
            return self._create(by_body or b"")
        match = re.fullmatch(r"/v1/uploads/([^/]+)/parts/(\d+)", str_path)
        if str_method == "PUT" and match:
            return self._part(match.group(1), by_body or b"")
        match = re.fullmatch(r"/v1/uploads/([^/]+)/complete", str_path)
        if str_method == "POST" and match:
            return self._complete(match.group(1))
        match = re.fullmatch(r"/v1/uploads/([^/]+)", str_path)
        if str_method == "GET" and match:
            return self._session(match.group(1))
        match = re.fullmatch(r"/v1/blobs/([^/]+)", str_path)
        if str_method == "GET" and match:
            by_blob = self.blobs.get(match.group(1))
            return (200, by_blob) if by_blob is not None else (404, b'{"error":"not_found"}')
        return 404, b"{}"

    def _create(self, by_body: bytes):
        js_body = json.loads(by_body)
        str_id = f"upload-{self.n_next}"
        self.n_next += 1
        self.uploads[str_id] = {"size": int(js_body["size"]), "state": "OPEN",
                                "blob_id": "", "parts": [], "tainted": self.b_injected}
        return 201, json.dumps({"upload_id": str_id,
                                "part_size": int(js_body["size"]) or 1}).encode()

    def _part(self, str_id: str, by_body: bytes):
        js_upload = self.uploads[str_id]
        if js_upload["tainted"] and self.str_part == "die":
            self.proc.n_code = -25  # SIGXFSZ：进程被信号终止
            raise ConnectionResetError("connection reset by peer")
        if js_upload["tainted"] and self.str_part == "fail":
            return 500, b'{"error":{"code":"system_error"}}'
        js_upload["parts"].append(by_body)
        return 200, b"{}"

    def _complete(self, str_id: str):
        js_upload = self.uploads[str_id]
        str_blob = f"blob-{str_id}"
        if js_upload["tainted"] and self.str_complete == "fail":
            if self.str_restart_complete == "ok_empty":
                # 残缺会话（一个分片都没写成功）在重启后被"拼"成可见对象。
                self.blobs[str_blob] = b"".join(js_upload["parts"])
                js_upload.update(state="COMPLETE", blob_id=str_blob)
                return 200, json.dumps({"blob_id": str_blob}).encode()
            return 500, b'{"error":{"code":"database_unavailable"}}'
        if js_upload["tainted"] and self.str_complete == "ok_without_blob":
            # 假成功：响应说成功且给了 blob_id，但对象根本读不到。
            return 200, json.dumps({"blob_id": str_blob}).encode()
        self.blobs[str_blob] = b"".join(js_upload["parts"])
        js_upload.update(state="COMPLETE", blob_id=str_blob)
        return 200, json.dumps({"blob_id": str_blob}).encode()

    def _session(self, str_id: str):
        js_upload = self.uploads.get(str_id)
        if js_upload is None:
            return 404, b'{"error":"not_found"}'
        return 200, json.dumps({"state": js_upload["state"],
                                "blob_id": js_upload["blob_id"]}).encode()


def mode_available(str_mode: str, b_available: bool = True, str_reason: str = "") -> dict:
    return {"mode": str_mode, "title": f"{str_mode} 标题", "mechanism": f"{str_mode} 机制",
            "available": b_available, "reason": str_reason}


def install_fakes(module, monkeypatch, cluster: FakeCluster, path_bin: Path | None = None,
                  v_modes: list[dict] | None = None):
    class FakeLauncher:
        def __init__(self):
            self.n_launch = 0

        def __call__(self, path_bin_arg, path_root, str_log_path,
                     n_limit_bytes=None, n_part_size=None):
            self.n_launch += 1
            # 每次 run_mode 两次启动：第 1 次带注入、第 2 次干净重启。
            cluster.b_injected = self.n_launch % 2 == 1
            # 每次启动一个独立的假进程：stop() 只该结束那一次启动的进程。
            cluster.proc = FakeProc()
            return module.ServerHandle(
                proc=cluster.proc, base_url="http://fake",
                n_port=9000 + self.n_launch, path_root=Path(path_root),
                n_limit_bytes=n_limit_bytes, str_log_path=str(str_log_path))

    monkeypatch.setattr(module, "launch_server", FakeLauncher())
    monkeypatch.setattr(module, "http_call", cluster.call)
    monkeypatch.setattr(module, "bootstrap_project", lambda *v_args, **map_kwargs: None)
    monkeypatch.setattr(module, "resolve_server_bin",
                        lambda: (path_bin or Path("/nonexistent/storage-server"), ""))
    monkeypatch.setattr(module, "available_modes",
                        lambda: v_modes if v_modes is not None else
                        [mode_available("rlimit-fsize"), mode_available("readonly-dir")])
    return cluster


def read_report(path_report: Path) -> dict:
    return json.loads(path_report.read_text(encoding="utf-8"))


def test_skip_when_server_bin_missing(io_drill, monkeypatch, tmp_path):
    monkeypatch.setattr(io_drill, "resolve_server_bin",
                        lambda: (None, "未找到 storage-server（先 cmake --build build）"))
    monkeypatch.setattr(io_drill, "available_modes",
                        lambda: [mode_available("readonly-dir")])
    monkeypatch.setattr(io_drill, "bootstrap_project",
                        lambda *v_args, **map_kwargs: pytest.fail("缺二进制时不得启动演练"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "readonly-dir", "--out", str(path_report)])
    assert code == io_drill.k_exit_skip
    js_report = read_report(path_report)
    assert js_report["verdict"] == "skip"
    assert "缺 storage-server" in js_report["skip_reason"]


def test_skip_when_no_injection_mode_available(io_drill, monkeypatch, tmp_path):
    monkeypatch.setattr(io_drill, "resolve_server_bin", lambda: (tmp_path / "bin", ""))
    monkeypatch.setattr(io_drill, "available_modes", lambda: [
        mode_available("rlimit-fsize", False, "没有 resource 模块"),
        mode_available("readonly-dir", False, "以 root 运行"),
    ])
    monkeypatch.setattr(io_drill, "bootstrap_project",
                        lambda *v_args, **map_kwargs: pytest.fail("没有注入点不得启动演练"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "auto", "--out", str(path_report)])
    assert code == io_drill.k_exit_skip
    js_report = read_report(path_report)
    assert js_report["verdict"] == "skip"
    assert "没有可用的注入点" in js_report["skip_reason"]
    assert "没有 resource" in js_report["skip_reason"]


def test_pass_when_write_fails_and_restart_is_clean(io_drill, monkeypatch, tmp_path):
    cluster = install_fakes(io_drill, monkeypatch,
                            FakeCluster(str_part="fail", str_restart_complete="fail"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "readonly-dir", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    js_report = read_report(path_report)
    assert js_report["verdict"] == "pass"
    js_run = js_report["runs"][0]
    assert js_run["status"] == "passed"
    map_steps = {js_step["name"]: js_step for js_step in js_run["steps"]}
    assert map_steps["no_fake_success"]["ok"] is True
    assert map_steps["no_half_commit_visible"]["ok"] is True
    assert map_steps["complete_after_restart"]["ok"] is True
    assert map_steps["healthy_after_restart"]["ok"] is True
    assert js_run["write_error"]["status"] == 500
    assert js_run["after_restart"]["visible"] is False
    # 真正跑过两次启动（带注入 + 干净重启）而不是只看 create 失败。
    assert any("parts/0" in str_url for _str_method, str_url in cluster.v_calls)


def test_fake_success_is_failure(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch,
                  FakeCluster(str_part="ok", str_complete="ok_without_blob"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "readonly-dir", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_fail
    js_report = read_report(path_report)
    assert js_report["verdict"] == "fail"
    map_steps = {js_step["name"]: js_step for js_step in js_report["runs"][0]["steps"]}
    assert map_steps["no_fake_success"]["ok"] is False
    assert "假成功" in map_steps["no_fake_success"]["detail"]


def test_half_commit_visible_after_restart_is_failure(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch,
                  FakeCluster(str_part="fail", str_restart_complete="ok_empty"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "readonly-dir", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_fail
    js_report = read_report(path_report)
    assert js_report["verdict"] == "fail"
    map_steps = {js_step["name"]: js_step for js_step in js_report["runs"][0]["steps"]}
    assert map_steps["complete_after_restart"]["ok"] is False
    assert "半提交" in map_steps["complete_after_restart"]["detail"]


def test_ineffective_injection_is_skip(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch, FakeCluster(str_part="ok", str_complete="ok"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "readonly-dir", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_skip
    js_report = read_report(path_report)
    assert js_report["verdict"] == "skip"
    assert js_report["runs"][0]["status"] == "ineffective"
    assert "未命中" in js_report["skip_reason"]


def test_crash_on_write_is_recorded(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch, FakeCluster(str_part="die"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "rlimit-fsize", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    js_run = read_report(path_report)["runs"][0]
    assert js_run["write_error"]["server_died"] is True
    map_steps = {js_step["name"]: js_step for js_step in js_run["steps"]}
    assert map_steps["crash_after_write_error"]["ok"] is True
    assert map_steps["no_half_commit_visible"]["ok"] is True


def test_auto_runs_every_available_mode(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch, FakeCluster(str_part="fail"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "auto", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    js_report = read_report(path_report)
    assert [js_run["mode"] for js_run in js_report["runs"]] == ["rlimit-fsize", "readonly-dir"]
    assert all(js_run["status"] == "passed" for js_run in js_report["runs"])


def test_auto_skips_unavailable_mode(io_drill, monkeypatch, tmp_path):
    install_fakes(io_drill, monkeypatch, FakeCluster(str_part="fail"), v_modes=[
        mode_available("rlimit-fsize", False, "没有 resource 模块"),
        mode_available("readonly-dir"),
    ])
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--mode", "auto", "--root", str(tmp_path / "work"),
                          "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    assert [js_run["mode"] for js_run in read_report(path_report)["runs"]] == ["readonly-dir"]


def test_dry_run_exits_zero_without_starting_server(io_drill, monkeypatch, tmp_path, capsys):
    monkeypatch.setattr(io_drill, "resolve_server_bin", lambda: (tmp_path / "bin", ""))
    monkeypatch.setattr(io_drill, "available_modes",
                        lambda: [mode_available("rlimit-fsize"), mode_available("readonly-dir")])
    monkeypatch.setattr(io_drill, "bootstrap_project",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得引导"))
    monkeypatch.setattr(io_drill, "launch_server",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动服务端"))
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--dry-run", "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    assert read_report(path_report)["verdict"] == "planned"
    str_stdout = capsys.readouterr().out
    assert "RLIMIT_FSIZE" in str_stdout and "chmod 0555" in str_stdout


def test_self_check_passes_with_available_mode(io_drill, monkeypatch, tmp_path):
    monkeypatch.setattr(io_drill, "resolve_server_bin", lambda: (tmp_path / "bin", ""))
    monkeypatch.setattr(io_drill, "available_modes",
                        lambda: [mode_available("rlimit-fsize"), mode_available("readonly-dir")])
    path_report = tmp_path / "report.json"
    code = io_drill.main(["--self-check", "--out", str(path_report)])
    assert code == io_drill.k_exit_pass
    assert read_report(path_report)["verdict"] == "self_check"


def test_self_check_skips_without_injection(io_drill, monkeypatch, tmp_path):
    monkeypatch.setattr(io_drill, "resolve_server_bin", lambda: (tmp_path / "bin", ""))
    monkeypatch.setattr(io_drill, "available_modes", lambda: [
        mode_available("rlimit-fsize", False, "没有 resource 模块"),
        mode_available("readonly-dir", False, "以 root 运行"),
    ])
    code = io_drill.main(["--self-check", "--out", str(tmp_path / "report.json")])
    assert code == io_drill.k_exit_skip


def test_launch_server_keeps_part_size_and_max_file_size_consistent(io_drill, monkeypatch,
                                                                   tmp_path):
    """rlimit-fsize 缩小 PART_SIZE 时必须同步 MAX_FILE_SIZE。

    历史缺陷：4 MiB 分片 + 默认 1 TiB 文件上限超过 MAX_PARTS=16384，服务端在
    bootstrap 前就拒绝启动，注入从未发生。这里钉住启动失败路径的配置组合。
    """
    captured = {}

    class FakeProc:
        def poll(self):
            return None

        def terminate(self):
            pass

        def wait(self, timeout=None):
            return 0

        def kill(self):
            pass

    def fake_popen(argv, env=None, **kwargs):
        captured.update(env or {})
        return FakeProc()

    monkeypatch.setattr(io_drill.subprocess, "Popen", fake_popen)
    io_drill.launch_server(tmp_path / "storage-server", tmp_path / "root",
                           str(tmp_path / "server.log"), 2 << 20, 4 << 20)
    n_part = int(captured["PART_SIZE"])
    n_max_file = int(captured["MAX_FILE_SIZE"])
    assert n_part == 4 << 20
    assert n_max_file >= n_part * 16
    assert (n_max_file + n_part - 1) // n_part <= 16384
