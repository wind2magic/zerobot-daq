"""`openai_response` 纯协议适配测试：真实夹具、请求形状、base_url、响应拒绝分支。

- 标注与 QC 两组官方 `responses-*-json_schema` 夹具必须能被原样重建和解析。
- 不联网：只读 `docs/examples/ai-v1` 的合成字节，不发送 HTTP。
- 错误文案不得回显 provider 正文、凭据或证据。
"""

from __future__ import annotations

import base64
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_responses_protocol as proto

k_fixture_dir = k_repo_root / "docs" / "examples" / "ai-v1"
k_jpeg = b"\xff\xd8\xff\xd9"
k_expected_model = "example-vision-fixed-001"


# ---------------------------------------------------------------------------
# 夹具与 envelope 辅助
# ---------------------------------------------------------------------------

def _fixture_bytes(str_name: str) -> bytes:
    """读取合成 wire 文件原始字节。"""
    return (k_fixture_dir / str_name).read_bytes()


def _fixture_json(str_name: str) -> dict:
    """读取合成 wire JSON。"""
    return json.loads(_fixture_bytes(str_name))


def _request_parts(js_request: dict) -> list:
    """从夹具请求的内容还原有序 protocol part。"""
    lst_parts = []
    for js_part in js_request["input"][0]["content"]:
        if js_part["type"] == "input_text":
            lst_parts.append(proto.InputText(js_part["text"]))
            continue
        str_prefix = "data:image/jpeg;base64,"
        assert js_part["type"] == "input_image"
        assert js_part["image_url"].startswith(str_prefix)
        lst_parts.append(proto.InputImage(
            base64.b64decode(js_part["image_url"][len(str_prefix):])))
    return lst_parts


def _rebuild_request(str_fixture: str) -> dict:
    """按夹具内容构造请求，返回解析后的 JSON。"""
    js_request = _fixture_json(str_fixture)
    js_format = js_request["text"]["format"]
    b_body = proto.build_responses_request(
        model=js_request["model"],
        instructions=js_request["instructions"],
        parts=_request_parts(js_request),
        json_schema=js_format["schema"],
        schema_name=js_format["name"],
        max_output_tokens=js_request["max_output_tokens"],
    )
    return json.loads(b_body)


def _envelope(
    str_output_text: str,
    *,
    status: str = "completed",
    model: str = k_expected_model,
    incomplete_details=None,
    output=None,
    usage=None,
) -> bytes:
    """构造一个最小官方 Responses envelope。"""
    if output is None:
        output = [{
            "id": "msg-1",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": str_output_text,
                "annotations": [],
            }],
        }]
    js_envelope = {
        "id": "resp-1",
        "object": "response",
        "status": status,
        "model": model,
        "incomplete_details": incomplete_details,
        "output": output,
        "usage": usage,
    }
    return json.dumps(js_envelope, ensure_ascii=False).encode("utf-8")


def _error_code(b_raw: bytes, **kwargs) -> str:
    """断言解析失败并返回结构化 code。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b_raw, **kwargs)
    return exc_info.value.code


# ---------------------------------------------------------------------------
# 请求：真实夹具形状
# ---------------------------------------------------------------------------

def test_annotation_request_matches_fixture():
    """标注严格 Schema 请求与官方夹具逐字段一致。"""
    js_expected = _fixture_json("responses-annotation-json_schema-request.json")
    js_actual = _rebuild_request("responses-annotation-json_schema-request.json")

    assert js_actual == js_expected
    assert js_actual["stream"] is False
    assert js_actual["store"] is False
    assert "tools" not in js_actual
    assert "previous_response_id" not in js_actual
    assert "conversation" not in js_actual
    assert "background" not in js_actual
    assert js_actual["text"]["format"]["strict"] is True


def test_reasoning_effort_is_opt_in_and_maps_to_nested_reasoning():
    """缺省不发送；显式 opt-in 只映射为 reasoning.effort。"""
    js_args = {
        "model": "example-vision-fixed-001",
        "instructions": "Return JSON.",
        "parts": [proto.InputText("context")],
        "json_schema": {"type": "object"},
        "schema_name": "ai_annotation_v1",
    }
    js_default = json.loads(proto.build_responses_request(**js_args))
    assert "reasoning" not in js_default

    js_high = json.loads(proto.build_responses_request(
        **js_args, reasoning_effort="high"))
    assert js_high["reasoning"] == {"effort": "high"}

    for bad in ("default", "minimal", "", 1):
        with pytest.raises(proto.ResponsesProtocolError) as exc_info:
            proto.build_responses_request(**js_args, reasoning_effort=bad)
        assert exc_info.value.code == proto.k_err_invalid_request


def test_qc_request_matches_fixture():
    """QC 严格 Schema 请求与官方夹具逐字段一致。"""
    js_expected = _fixture_json("responses-qc-json_schema-request.json")
    js_actual = _rebuild_request("responses-qc-json_schema-request.json")

    assert js_actual == js_expected
    assert js_actual["text"]["format"]["type"] == "json_schema"
    assert js_actual["text"]["format"]["name"] == "ai_qc_v1"


def test_parts_keep_order_and_inline_jpeg_data_url():
    """文本/图像按传入顺序排列，图像只走内联 data URL。"""
    js_body = json.loads(proto.build_responses_request(
        model="example-vision-fixed-001",
        instructions="Return JSON.",
        parts=[proto.InputText("before"), proto.InputImage(k_jpeg),
               proto.InputText("after")],
        json_schema={"type": "object"},
        schema_name="s1",
        max_output_tokens=99,
    ))
    lst_content = js_body["input"][0]["content"]

    assert [js_part["type"] for js_part in lst_content] == [
        "input_text", "input_image", "input_text"]
    assert lst_content[1]["image_url"].startswith("data:image/jpeg;base64,")
    assert lst_content[1]["detail"] == "low"
    assert "http" not in lst_content[1]["image_url"]
    assert js_body["text"]["format"] == {
        "type": "json_schema", "name": "s1", "strict": True,
        "schema": {"type": "object"}}


def test_temperature_only_sent_when_explicit():
    """temperature=None 不发送，显式数值才进入请求。"""
    js_base = dict(model="m", instructions="i",
                   parts=[proto.InputText("t")],
                   json_schema={"type": "object"}, schema_name="s")
    assert "temperature" not in json.loads(
        proto.build_responses_request(**js_base))
    assert json.loads(proto.build_responses_request(
        **js_base, temperature=0))["temperature"] == 0


@pytest.mark.parametrize("js_kwargs", [
    {"model": "latest"},
    {"model": "gpt-4o-latest"},
    {"model": "m", "schema_name": "bad name"},
    {"model": "m", "schema_name": "s\n"},
    {"model": "m", "schema_name": "x" * 65},
    {"model": "m", "temperature": -0.1},
    {"model": "m", "temperature": 2.1},
    {"model": "m", "temperature": 10 ** 1000},
    {"model": "m", "max_output_tokens": 0},
    {"model": "m", "max_output_tokens": 32769},
    {"model": "m", "max_images": proto.k_max_images + 1},
    {"model": "m", "parts": []},
])
def test_request_rejects_invalid_parameters(js_kwargs):
    """非法模型/名称/温度/token 预算/空片段被结构化拒绝。"""
    js_args = {
        "model": "m",
        "instructions": "i",
        "parts": [proto.InputText("t")],
        "json_schema": {"type": "object"},
        "schema_name": "s",
    }
    js_args.update(js_kwargs)
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(**js_args)
    assert exc_info.value.code == proto.k_err_invalid_request


def test_request_rejects_override_above_payload_hard_cap():
    """max_payload_bytes 只能向下调，不能覆盖 32 MiB 硬顶。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputText("t")],
            json_schema={"type": "object"}, schema_name="s",
            max_payload_bytes=proto.k_max_payload_bytes + 1)
    assert exc_info.value.code == proto.k_err_invalid_request


def test_request_rejects_too_many_parts():
    """V1 片段数在物化后仍不得超过窄范围上限。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputText("t")] * (proto.k_max_parts + 1),
            json_schema={"type": "object"}, schema_name="s")
    assert exc_info.value.code == proto.k_err_capacity_exceeded


def test_request_image_budget_rejects_before_encoding():
    """图片 base64 下界预算超限时按容量错误拒绝。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputImage(k_jpeg)],
            json_schema={"type": "object"}, schema_name="s",
            max_payload_bytes=16)
    assert exc_info.value.code == proto.k_err_capacity_exceeded


def test_request_rejects_non_jpeg_image():
    """非 JPEG 字节不能进入 input_image。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputImage(b"\x89PNG\r\n")],
            json_schema={"type": "object"}, schema_name="s")
    assert exc_info.value.code == proto.k_err_invalid_request


def test_request_rejects_too_many_images():
    """图像数超过显式上限时按容量错误拒绝。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputImage(k_jpeg), proto.InputImage(k_jpeg)],
            json_schema={"type": "object"}, schema_name="s",
            max_images=1)
    assert exc_info.value.code == proto.k_err_capacity_exceeded


def test_request_rejects_payload_over_limit():
    """最终 UTF-8 JSON 字节（含 base64 膨胀）超限即拒绝。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_request(
            model="m", instructions="i",
            parts=[proto.InputText("t")],
            json_schema={"type": "object"}, schema_name="s",
            max_payload_bytes=10)
    assert exc_info.value.code == proto.k_err_capacity_exceeded


# ---------------------------------------------------------------------------
# base_url 规范化
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("str_url", [
    None,
    "https://api.openai.com/v1",
    "https://api.openai.com/v1/",
    "https://api.openai.com:443/v1",
    "https://api.openai.com:443/v1/",
    "https://API.OPENAI.COM/v1/",
])
def test_normalize_accepts_official_roots(str_url):
    """官方根及无歧义等价写法都归一为唯一 HTTPS 根。"""
    assert proto.normalize_base_url(str_url) == proto.k_default_base_url


@pytest.mark.parametrize("str_url", [
    "",
    123,
    "http://api.openai.com/v1",
    "ftp://api.openai.com/v1",
    "api.openai.com/v1",
    "https://api.openai.com.evil.example/v1",
    "https://api.openai.com/v2",
    "https://api.openai.com",
    "https://api.openai.com/",
    "https://api.openai.com/v1/responses",
    "https://api.openai.com/v1//",
    "https://api.openai.com/v1%2F",
    "https://api.openai.com:8443/v1",
    "https://api.openai.com:/v1",
    "https://user:pass@api.openai.com/v1",
    "https://api.openai.com/v1?x=1",
    "https://api.openai.com/v1?",
    "https://api.openai.com/v1#frag",
    " https://api.openai.com/v1",
    "https://api.openai.com/v1\n",
    "https://[::1]/v1",
])
def test_normalize_rejects_non_official_roots(str_url):
    """非官方主机/协议/路径/端口/凭据/查询/片段都拒绝。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.normalize_base_url(str_url)
    assert exc_info.value.code == proto.k_err_invalid_base_url


def test_build_responses_url_appends_suffix_once():
    """只在规范化根后追加一次 `/responses`。"""
    assert proto.build_responses_url(None) == \
        "https://api.openai.com/v1/responses"
    assert proto.build_responses_url("https://api.openai.com/v1/") == \
        "https://api.openai.com/v1/responses"
    assert proto.build_responses_url(
        "https://api.openai.com:443/v1").count("/responses") == 1


def test_normalize_base_url_still_rejects_approved_r4codes_without_binding():
    """默认入口不因新增绑定而放宽；r4.codes 必须显式 approved。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.normalize_base_url(proto.k_approved_r4codes_base_url)
    assert exc_info.value.code == proto.k_err_invalid_base_url


def test_resolve_approved_endpoint_defaults_and_exact_bindings():
    """None 仍回官方默认；两个精确 canonical 根各自返回固定绑定。"""
    assert proto.resolve_approved_endpoint(None) == proto.k_official_endpoint
    assert proto.resolve_approved_endpoint(
        proto.k_default_base_url) == proto.k_official_endpoint
    endpoint = proto.resolve_approved_endpoint(
        proto.k_approved_r4codes_base_url)
    assert endpoint == proto.k_r4codes_endpoint
    assert endpoint.base_url == "https://api.r4.codes/v1"
    assert endpoint.host == "api.r4.codes"
    assert endpoint.port == 443
    assert endpoint.binding == "r4codes"


@pytest.mark.parametrize("str_url", [
    123,
    "",
    "http://api.r4.codes/v1",
    "https://api.r4.codes/v1/",
    "https://api.r4.codes/v2",
    "https://api.r4.codes",
    "https://api.r4.codes/v1/responses",
    "https://api.r4.codes:8443/v1",
    "https://user:pass@api.r4.codes/v1",
    "https://api.r4.codes/v1?x=1",
    "https://api.r4.codes/v1#frag",
    "https://api.r4.codes.evil.example/v1",
    "https://evil.example/v1",
    "https://api.openai.com/v1/",
    "https://API.OPENAI.COM/v1",
])
def test_resolve_approved_endpoint_rejects_spoofed_or_noncanonical(str_url):
    """只有精确 canonical 根可绑定；变体/混淆/其它 host 全部拒绝。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.resolve_approved_endpoint(str_url)
    assert exc_info.value.code == proto.k_err_invalid_base_url
    if isinstance(str_url, str) and str_url:
        assert str_url not in str(exc_info.value)


def test_resolve_approved_endpoint_rejects_str_subclass_spoof():
    """str 子类不能通过自定义相等性把非可信 origin 伪装成获批绑定。"""
    class _SpoofStr(str):
        def __eq__(self, other):
            return True

        def __hash__(self):
            return 0

    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.resolve_approved_endpoint(_SpoofStr("https://evil.example/v1"))
    assert exc_info.value.code == proto.k_err_invalid_base_url


def test_build_responses_url_approved_r4codes_appends_suffix_once():
    """获批替代根只在末尾追加一次 `/responses`。"""
    str_url = proto.build_responses_url(
        approved_base_url=proto.k_approved_r4codes_base_url)
    assert str_url == "https://api.r4.codes/v1/responses"
    assert str_url.count("/responses") == 1
    assert "?" not in str_url and "#" not in str_url


def test_build_responses_url_rejects_both_base_url_sources():
    """官方 base_url 与 approved_base_url 不能同时给出。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.build_responses_url(
            proto.k_default_base_url,
            approved_base_url=proto.k_approved_r4codes_base_url)
    assert exc_info.value.code == proto.k_err_invalid_base_url


# ---------------------------------------------------------------------------
# 响应：真实夹具
# ---------------------------------------------------------------------------

def test_parse_annotation_response_fixture():
    """标注完成 envelope 解析出的对象与 model-annotation 一致。"""
    result = proto.parse_responses_response(
        _fixture_bytes("responses-annotation-json_schema-response.json"),
        expected_model=k_expected_model)

    assert result.output == _fixture_json("model-annotation.json")
    assert result.model == k_expected_model
    assert result.response_id == "fixture-response-001"
    assert result.usage == {
        "input_tokens": 120, "output_tokens": 80, "total_tokens": 200}


def test_parse_qc_response_fixture():
    """QC 完成 envelope 解析出的对象与 model-qc 一致。"""
    result = proto.parse_responses_response(
        _fixture_bytes("responses-qc-json_schema-response.json"),
        expected_model=k_expected_model)

    assert result.output == _fixture_json("model-qc.json")
    assert result.model == k_expected_model
    assert result.output["task_kind"] == "QC_ADVISORY"


def test_parse_allows_harmless_reasoning_item():
    """官方 reasoning item 可存在；仍只取唯一 completed assistant output_text。"""
    b_raw = _envelope("", output=[
        {
            "id": "rs-1",
            "type": "reasoning",
            "summary": [],
        },
        {
            "id": "msg-1",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{"type": "output_text", "text": '{"a":1}'}],
        },
    ])
    result = proto.parse_responses_response(b_raw)
    assert result.output == {"a": 1}


def test_parse_empty_candidate_fixture_shape():
    """合法空 items 是成功结果，不能与调用失败混淆。"""
    result = proto.parse_responses_response(
        _envelope(json.dumps(_fixture_json("model-empty.json"),
                             ensure_ascii=False)))
    assert result.output == _fixture_json("model-empty.json")
    assert result.output["items"] == []


def test_parse_usage_missing_counts_are_null():
    """usage 缺失为 None；缺单项用 None，不推算、不填 0。"""
    assert proto.parse_responses_response(_envelope("{}")).usage is None
    result = proto.parse_responses_response(
        _envelope("{}", usage={"input_tokens": 3}))
    assert result.usage == {
        "input_tokens": 3, "output_tokens": None, "total_tokens": None}


# ---------------------------------------------------------------------------
# 响应：拒绝分支
# ---------------------------------------------------------------------------

def test_parse_refusal_hides_provider_text():
    """拒答按结构化错误返回，且不回显 provider 正文。"""
    b_raw = _envelope("", output=[{
        "id": "msg-1",
        "type": "message",
        "status": "completed",
        "role": "assistant",
        "content": [{"type": "refusal", "refusal": "provider-secret-refusal"}],
    }])
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b_raw)
    assert exc_info.value.code == proto.k_err_refused
    assert "provider-secret-refusal" not in str(exc_info.value)


def test_parse_incomplete_response():
    """status=incomplete 或任何非空 incomplete_details（含空对象）都视为截断。"""
    assert _error_code(_envelope(
        "{}", status="incomplete",
        incomplete_details={"reason": "max_output_tokens"})) == \
        proto.k_err_incomplete
    assert _error_code(_envelope(
        "{}", incomplete_details={"reason": "content_filter"})) == \
        proto.k_err_incomplete
    assert _error_code(_envelope(
        "{}", incomplete_details={})) == proto.k_err_incomplete


def test_parse_not_completed_response():
    """failed 等非 completed 状态不能作为候选。"""
    assert _error_code(_envelope("{}", status="failed")) == \
        proto.k_err_not_completed


def test_parse_missing_assistant_output():
    """空 output 或全空白 output_text 都是缺失，不转成空候选。"""
    assert _error_code(_envelope("", output=[])) == \
        proto.k_err_missing_output
    assert _error_code(_envelope("   ")) == proto.k_err_missing_output


def test_parse_multiple_text_parts():
    """多个 output_text（即使附加的是空串）不拼接、不择一。"""
    b_raw = _envelope("", output=[{
        "id": "msg-1",
        "type": "message",
        "status": "completed",
        "role": "assistant",
        "content": [
            {"type": "output_text", "text": "{}"},
            {"type": "output_text", "text": "   "},
        ],
    }])
    assert _error_code(b_raw) == proto.k_err_multiple_texts


def test_parse_multiple_assistant_messages_one_empty():
    """两个 assistant 消息（一个空、一个非空）也必须拒绝。"""
    b_raw = _envelope("", output=[
        {"id": "msg-1", "type": "message", "status": "completed",
         "role": "assistant",
         "content": [{"type": "output_text", "text": "   "}]},
        {"id": "msg-2", "type": "message", "status": "completed",
         "role": "assistant",
         "content": [{"type": "output_text", "text": "{}"}]},
    ])
    assert _error_code(b_raw) == proto.k_err_multiple_texts


def test_parse_refusal_after_output_text_still_rejected():
    """拒答不受 content 顺序影响；先文本后拒答仍整窗失败。"""
    b_raw = _envelope("", output=[{
        "id": "msg-1", "type": "message", "status": "completed",
        "role": "assistant",
        "content": [
            {"type": "output_text", "text": "{}"},
            {"type": "refusal", "refusal": "provider-secret-refusal"},
        ],
    }])
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b_raw)
    assert exc_info.value.code == proto.k_err_refused
    assert "provider-secret-refusal" not in str(exc_info.value)


def test_parse_message_status_missing_is_invalid():
    """官方 wire 的 message.status 缺失按 invalid envelope，不默认 completed。"""
    b_raw = _envelope("", output=[{
        "id": "msg-1", "type": "message", "role": "assistant",
        "content": [{"type": "output_text", "text": "{}"}],
    }])
    assert _error_code(b_raw) == proto.k_err_invalid_envelope


def test_approved_r4_accepts_missing_assistant_status_only_on_completed_envelope():
    message = {"type": "message", "role": "assistant",
               "content": [{"type": "output_text", "text": '{"shape":"circle"}'}]}
    b_raw = _envelope("", output=[message])
    assert proto.parse_responses_response(b_raw, endpoint=proto.k_r4codes_endpoint).output == {"shape": "circle"}
    assert _error_code(b_raw) == proto.k_err_invalid_envelope
    body = json.loads(b_raw)
    body["status"] = "incomplete"
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(json.dumps(body).encode(), endpoint=proto.k_r4codes_endpoint)
    assert exc_info.value.code == proto.k_err_incomplete


@pytest.mark.parametrize("status", ["incomplete", "in_progress", 7, None])
def test_approved_r4_rejects_explicit_incomplete_or_invalid_assistant_status(status):
    b_raw = _envelope("", output=[{
        "type": "message", "role": "assistant", "status": status,
        "content": [{"type": "output_text", "text": "{}"}],
    }])
    with pytest.raises(proto.ResponsesProtocolError):
        proto.parse_responses_response(b_raw, endpoint=proto.k_r4codes_endpoint)


def test_parse_reasoning_plus_tool_is_not_candidate():
    """reasoning 可忽略，但同批出现工具输出仍拒绝。"""
    b_raw = _envelope("", output=[
        {"id": "rs-1", "type": "reasoning", "summary": []},
        {"id": "call-1", "type": "function_call", "name": "x", "arguments": "{}"},
        {"id": "msg-1", "type": "message", "status": "completed",
         "role": "assistant",
         "content": [{"type": "output_text", "text": "{}"}]},
    ])
    assert _error_code(b_raw) == proto.k_err_unsupported_output


def test_parse_rejects_tool_or_unknown_output():
    """工具/未知输出不当作候选文本。"""
    b_raw = _envelope("", output=[{
        "id": "call-1", "type": "function_call", "name": "x", "arguments": "{}",
    }])
    assert _error_code(b_raw) == proto.k_err_unsupported_output


def test_parse_duplicate_keys_in_output():
    """assistant JSON 的重复键整窗失败。"""
    assert _error_code(_envelope('{"a":1,"a":2}')) == \
        proto.k_err_duplicate_key


def test_parse_duplicate_keys_in_envelope():
    """envelope 自身的重复键也拒绝。"""
    b_raw = (b'{"object":"response","object":"response","status":"completed",'
             b'"model":"m","output":[]}')
    assert _error_code(b_raw) == proto.k_err_duplicate_key


@pytest.mark.parametrize("str_text", [
    '{"a": NaN}',
    '{"a": Infinity}',
    '{"a": 1e999}',
])
def test_parse_rejects_nonfinite_output(str_text):
    """非有限数不能进入结构化结果。"""
    assert _error_code(_envelope(str_text)) == proto.k_err_nonfinite


def test_parse_rejects_nonfinite_envelope():
    """envelope 内的非有限数同样拒绝。"""
    b_raw = (b'{"object":"response","status":"completed","model":"m",'
             b'"output":[{"type":"message","role":"assistant","content":'
             b'[{"type":"output_text","text":"{}"}]}],'
             b'"usage":{"input_tokens":NaN}}')
    assert _error_code(b_raw) == proto.k_err_nonfinite


def test_parse_rejects_unsafe_integer():
    """超出 ±(2^53-1) 的整数拒绝。"""
    assert _error_code(_envelope('{"a":9007199254740992}')) == \
        proto.k_err_integer_range


def test_parse_rejects_invalid_unicode():
    """孤立代理项或非 UTF-8 正文拒绝。"""
    assert _error_code(_envelope('{"a":"\\ud800"}')) == \
        proto.k_err_invalid_unicode
    assert _error_code(b"\xff\xfe") == proto.k_err_invalid_unicode


def test_parse_model_mismatch_hides_actual_model():
    """模型精确匹配失败；实际模型名不进入错误文案。"""
    b_raw = _envelope("{}", model="other-secret-model")
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b_raw, expected_model=k_expected_model)
    assert exc_info.value.code == proto.k_err_model_mismatch
    assert "other-secret-model" not in str(exc_info.value)


def test_parse_rejects_non_object_output():
    """assistant 文本必须是单个 JSON 对象。"""
    assert _error_code(_envelope("[1,2]")) == proto.k_err_not_object
    assert _error_code(_envelope('"text"')) == proto.k_err_not_object


def test_parse_rejects_code_fence_and_extra_text():
    """代码围栏或对象前后多余文本不修复。"""
    assert _error_code(_envelope("```json\n{}\n```")) == \
        proto.k_err_invalid_json
    assert _error_code(_envelope("{} trailing")) == \
        proto.k_err_invalid_json


def test_parse_rejects_http_error_status():
    """非 2xx 直接按 HTTP 状态错误返回，并保留状态码。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b"{}", http_status=429)
    assert exc_info.value.code == proto.k_err_http_status
    assert exc_info.value.http_status == 429


def test_parse_rejects_override_above_response_hard_cap():
    """max_response_bytes 只能向下调，不能覆盖 2 MiB 硬顶。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(
            _envelope("{}"),
            max_response_bytes=proto.k_max_response_bytes + 1)
    assert exc_info.value.code == proto.k_err_invalid_request


def test_parse_accepts_memoryview_and_bounds_before_copy():
    """bytes-like 先按 nbytes 验长；合法 memoryview 正常解析。"""
    b_raw = _envelope("{}")
    result = proto.parse_responses_response(memoryview(b_raw))
    assert result.output == {}
    assert _error_code(memoryview(b_raw), max_response_bytes=8) == \
        proto.k_err_capacity_exceeded


def test_parse_rejects_oversized_response():
    """超过原始响应字节上限即按容量错误拒绝。"""
    assert _error_code(_envelope("{}"), max_response_bytes=8) == \
        proto.k_err_capacity_exceeded


def test_parse_errors_do_not_echo_provider_body():
    """语法错误也不能把 provider 正文拼进异常。"""
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(b'{"secret-provider-body"')
    assert "secret-provider-body" not in str(exc_info.value)
