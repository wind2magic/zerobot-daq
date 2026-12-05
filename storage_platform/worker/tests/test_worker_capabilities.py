"""Worker 领取能力声明（§5.1）：默认不声明 mm 模式，开关打开才声明。

- 默认能力集合只含本进程真实注册的转换器与已实现的规则/提取器版本。
- `SP_QC_MM_MODE=1` 才声明 `annotated_multimodal_v1` 与报告 schema `2`。
- claim 请求体带 `capabilities`；省略时保持旧请求形状，旧服务端与旧调用方不受影响。
"""

from __future__ import annotations

from sp_worker import capabilities
from sp_worker.api import TaskClient
from sp_worker.converters import list_converters
from sp_worker.runner import WorkerRunner

k_capability_keys = {"converters", "modes", "report_schema_versions",
                     "qc_rule_versions", "extractor_versions"}


def test_default_capabilities_do_not_declare_mm_mode():
    """默认（未设置开关）不声明 mm 模式，也不声明报告 schema 2。"""
    js_caps = capabilities.build_capabilities(env={})

    assert set(js_caps) == k_capability_keys
    assert js_caps["modes"] == []
    assert js_caps["report_schema_versions"] == []
    assert "annotated_multimodal_v1" not in js_caps["modes"]
    assert "2" not in js_caps["report_schema_versions"]


def test_default_capabilities_omit_config_contract_versions():
    """关闭 mm 模式时省略配置契约声明，旧请求形状不变。"""
    js_caps = capabilities.build_capabilities(env={})

    assert "config_contract_versions" not in js_caps
    assert set(js_caps) == k_capability_keys


def test_mm_mode_declares_supported_config_contract_versions():
    """开启 mm 模式时声明契约 0 与 1：存量任务按 0 兼容。"""
    from qc.config_contract import k_supported_contract_versions

    js_caps = capabilities.build_capabilities(env={"SP_QC_MM_MODE": "1"})

    assert js_caps["config_contract_versions"] == \
        list(k_supported_contract_versions) == ["0", "1"]
    assert set(js_caps) == k_capability_keys | {"config_contract_versions"}


def test_mm_mode_declared_when_env_injected():
    """参数注入 SP_QC_MM_MODE=1 时声明 mm 模式与 schema 2，不碰进程环境。"""
    js_caps = capabilities.build_capabilities(env={"SP_QC_MM_MODE": "1"})

    assert js_caps["modes"] == ["annotated_multimodal_v1"]
    assert js_caps["report_schema_versions"] == ["2"]


def test_mm_mode_follows_process_env_with_monkeypatch(monkeypatch):
    """进程环境里的 SP_QC_MM_MODE 生效，且 monkeypatch 负责还原。"""
    monkeypatch.delenv("SP_QC_MM_MODE", raising=False)
    assert capabilities.build_capabilities()["modes"] == []

    monkeypatch.setenv("SP_QC_MM_MODE", "1")
    js_enabled = capabilities.build_capabilities()
    assert js_enabled["modes"] == ["annotated_multimodal_v1"]
    assert js_enabled["report_schema_versions"] == ["2"]

    # 只有显式 1 才开启：其它取值一律按关闭处理。
    for str_value in ("0", "true", ""):
        monkeypatch.setenv("SP_QC_MM_MODE", str_value)
        assert capabilities.build_capabilities()["modes"] == []


def test_converters_include_registered_lerobot_event_qc():
    """converters 与注册表一致，且 lerobot-event-qc 的 name/version 都非空。"""
    v_converters = capabilities.build_capabilities(env={})["converters"]

    assert v_converters == list_converters()
    map_by_name = {js_item["name"]: js_item for js_item in v_converters}
    assert "lerobot-event-qc" in map_by_name
    for js_item in v_converters:
        assert js_item["name"]
        assert js_item["version"]
        assert set(js_item) == {"name", "version"}


def test_qc_and_extractor_versions_come_from_implemented_constants():
    """规则/提取器版本取当前 QC 实现里的常量，不写死字面量。"""
    from qc.versions.cache import k_extractor_version, k_qc_rule_version

    js_caps = capabilities.build_capabilities(env={})

    assert js_caps["qc_rule_versions"] == [k_qc_rule_version]
    assert js_caps["extractor_versions"] == [k_extractor_version]


def _recording_client(js_response):
    """构造 TaskClient 并用假 _request 捕获请求体。"""
    client = TaskClient("http://127.0.0.1:1", "token")
    list_calls = []

    def _fake_request(str_method, str_path, js_body=None, b_retry=False,
                      n_retries=3):
        list_calls.append({"method": str_method, "path": str_path, "body": js_body,
                           "retry": b_retry})
        return js_response

    client._request = _fake_request
    return client, list_calls


def test_claim_body_carries_capabilities():
    """claim 请求体带 capabilities，路径与返回语义不变。"""
    client, list_calls = _recording_client((204, None))
    js_caps = {"converters": [{"name": "lerobot-event-qc", "version": "1.0.0"}],
               "modes": [], "report_schema_versions": [],
               "qc_rule_versions": ["qc_v2.0"], "extractor_versions": ["fx_v1.3"]}

    assert client.claim("w-test", js_caps) is None
    assert list_calls[0]["method"] == "POST"
    assert list_calls[0]["path"] == "/v1/conversions/claim"
    assert list_calls[0]["body"] == {"worker_id": "w-test", "capabilities": js_caps}


def test_claim_without_capabilities_keeps_old_request_shape():
    """省略 capabilities 时不报错，请求体保持旧形状（旧 Worker 语义）。"""
    client, list_calls = _recording_client((200, {"task_id": "t1"}))

    assert client.claim("w-test") == {"task_id": "t1"}
    assert list_calls[0]["body"] == {"worker_id": "w-test"}


def test_runner_claim_next_task_passes_current_capabilities(monkeypatch):
    """Runner 每次领取都传入现构造的能力，不缓存跨版本结果。"""
    runner = WorkerRunner("http://127.0.0.1:1", "token", "project",
                          str_worker_id="w-cap")
    list_calls = []

    def _fake_claim(str_worker_id, js_capabilities=None):
        list_calls.append((str_worker_id, js_capabilities))
        return {"task_id": "t-cap"}

    monkeypatch.setattr(runner.m_tasks, "claim", _fake_claim)
    assert runner._claim_next_task() == {"task_id": "t-cap"}
    assert runner._claim_next_task() == {"task_id": "t-cap"}

    assert [str_worker for str_worker, _ in list_calls] == ["w-cap", "w-cap"]
    js_first = list_calls[0][1]
    assert set(js_first) == k_capability_keys
    assert js_first["converters"] == list_converters()
    assert js_first["modes"] == []
    # 每次领取重新构造：两次拿到的是不同对象，声明随后续环境变化。
    assert list_calls[0][1] is not list_calls[1][1]
