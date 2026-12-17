"""血缘 v1 SDK 客户端契约测试（不启动服务端）。

在 Transport 边界注入记录型假实现，逐方法断言**精确的**方法、路径、查询参数、请求头与
请求体：写请求必须带 Idempotency-Key（并在配置项目时带 X-Project-ID），读请求两者都不带
（导出是读，但按项目固定 X-Project-ID、不带幂等键）；
游标与登记水位原样下发（水位 0 不能被当成"未指定"丢掉）；导出返回原始字节与下载头。

错误路径同样在 Transport 边界模拟：400/404/409/410 必须经 errors.error_from_response 落进
既有 SpApiError 子类，不得另建异常层次；409/410 是终态，客户端只发一次请求（没有隐藏的
重试循环）。
"""

from __future__ import annotations

import types

import pytest

import sp_client
from sp_client.errors import (
    SpApiError,
    SpConflictError,
    SpGoneError,
    SpInvalidRequestError,
    SpNotFoundError,
    SpUnavailableError,
    error_from_response,
)
from sp_client.lineage import LineageClient, QueryExportResult
from sp_client.retry import is_retryable_error

k_project = "p" * 32
k_absent = object()


class _StubResponse:
    """最小 requests.Response 形状：只提供客户端与错误映射读取的字段。"""

    def __init__(
        self,
        n_status: int = 200,
        js_body: object = None,
        map_headers: object = None,
        by_body: bytes = b"",
    ) -> None:
        self.status_code = n_status
        self.headers = dict(map_headers or {})
        self._js_body = {} if js_body is None else js_body
        self._by_body = by_body
        self.b_closed = False
        self.text = ""
        # error_from_response 只用 method 与 path_url 拼错误位置描述。
        self.request = types.SimpleNamespace(method="POST", path_url="/v1/lineage/imports")

    def json(self):
        return self._js_body

    @property
    def content(self) -> bytes:
        return self._by_body

    def close(self) -> None:
        self.b_closed = True


class _FakeTransport:
    """记录 Transport 边界的调用：客户端若擅自重试，调用条数会立刻暴露。

    Note:
        request_json 与真实 Transport 一样委托给 request，因此每次逻辑请求只记录一条。
    """

    def __init__(self, opt_response=None, opt_error=None) -> None:
        self.m_opt_response = opt_response
        self.m_opt_error = opt_error
        self.v_calls: list = []

    def request(self, str_method: str, str_path: str, **kwargs):
        self.v_calls.append({"method": str_method, "path": str_path, "kwargs": kwargs})
        if self.m_opt_error is not None:
            raise self.m_opt_error
        return self.m_opt_response if self.m_opt_response is not None else _StubResponse()

    def request_json(self, str_method: str, str_path: str, **kwargs):
        return self.request(str_method, str_path, **kwargs).json()


def _client(fake: _FakeTransport, str_project: str = k_project) -> LineageClient:
    return LineageClient(fake, str_project)


def _only_call(fake: _FakeTransport) -> dict:
    assert len(fake.v_calls) == 1, fake.v_calls
    return fake.v_calls[0]


def _assert_write_call(
    fake: _FakeTransport,
    str_method: str,
    str_path: str,
    js_body: object,
    str_key: str,
    str_project: str = k_project,
) -> None:
    """写请求：精确方法/路径/请求体 + 幂等键，项目非空时另带项目头。"""

    call = _only_call(fake)
    assert call["method"] == str_method
    assert call["path"] == str_path
    assert call["kwargs"]["opt_json"] == js_body
    map_headers = {"Idempotency-Key": str_key}
    if str_project:
        map_headers["X-Project-ID"] = str_project
    assert call["kwargs"]["map_headers"] == map_headers


def _assert_read_call(
    fake: _FakeTransport,
    str_method: str,
    str_path: str,
    map_params: object = k_absent,
) -> None:
    """读请求：不带项目头、不带幂等键、不带请求体；分页参数按需精确匹配。"""

    call = _only_call(fake)
    assert call["method"] == str_method
    assert call["path"] == str_path
    assert "map_headers" not in call["kwargs"]
    assert "opt_json" not in call["kwargs"]
    if map_params is k_absent:
        assert "opt_params" not in call["kwargs"]
    else:
        assert call["kwargs"]["opt_params"] == map_params


# ---------------------------------------------------------------------------
# 能力与解析器
# ---------------------------------------------------------------------------


def test_capability_is_a_read_without_write_headers():
    """GET capability：只读，不能带项目头或幂等键，响应原样返回。"""

    fake = _FakeTransport(_StubResponse(js_body={"enabled": True, "registration_seq": 7}))
    assert _client(fake).capability() == {"enabled": True, "registration_seq": 7}
    _assert_read_call(fake, "GET", "/v1/lineage/capability")


def test_capability_optional_atomic_outbox_is_passed_through():
    """新服务端的全局标记原样返回；旧响应不含该键也保持原样。"""

    fake = _FakeTransport(
        _StubResponse(js_body={"enabled": True, "atomic_outbox": True})
    )
    assert _client(fake).capability() == {"enabled": True, "atomic_outbox": True}
    _assert_read_call(fake, "GET", "/v1/lineage/capability")


def test_parsers_is_a_read_without_write_headers():
    """GET parsers：注册表全表不分页，因此不发送 limit/cursor。"""

    fake = _FakeTransport(_StubResponse(js_body={"schema_version": 1, "items": []}))
    assert _client(fake).parsers() == {"schema_version": 1, "items": []}
    _assert_read_call(fake, "GET", "/v1/lineage/parsers")


# ---------------------------------------------------------------------------
# 导入任务
# ---------------------------------------------------------------------------


def test_create_import_sends_exact_body_and_write_headers():
    """POST imports：import_create 六个字段原样发送，幂等键与项目头齐全。"""

    js_source_ref = {"package_id": "a" * 32, "version": 3, "manifest_digest": "b" * 64}
    fake = _FakeTransport(_StubResponse(202, js_body={"import_id": "c" * 32, "state": "QUEUED"}))
    result = _client(fake).create_import(
        js_source_ref,
        "index/records.json",
        "d" * 64,
        "transfer/manifest.json",
        "e" * 64,
        "transfer-batch-a-1",
        opt_idempotency_key="import-1",
    )
    assert result["state"] == "QUEUED"
    _assert_write_call(
        fake,
        "POST",
        "/v1/lineage/imports",
        {
            "source_ref": js_source_ref,
            "index_path": "index/records.json",
            "index_sha256": "d" * 64,
            "transfer_manifest_path": "transfer/manifest.json",
            "transfer_manifest_sha256": "e" * 64,
            "transfer_id": "transfer-batch-a-1",
        },
        "import-1",
    )


def test_create_import_generates_key_when_missing():
    """未给幂等键时生成 32 位小写 hex 随机键；同一次调用只发一次。"""

    js_source_ref = {"package_id": "a" * 32, "version": 1, "manifest_digest": "b" * 64}
    fake = _FakeTransport(_StubResponse(202, js_body={}))
    _client(fake).create_import(js_source_ref, "index.json", "d" * 64, "manifest.json", "e" * 64, "tr")
    call = _only_call(fake)
    str_key = call["kwargs"]["map_headers"]["Idempotency-Key"]
    assert len(str_key) == 32
    assert all(str_char in "0123456789abcdef" for str_char in str_key)


@pytest.mark.parametrize("v_blank", ["", None])
def test_blank_idempotency_key_is_never_silently_replaced(v_blank):
    """只有 None 才生成键；显式 "" 报 ValueError，不发请求。

    Note:
        ``"" or uuid4()`` 会把"我传了空键"静默变成"一次全新写入"：调用方以为在重放
        同一意图，服务端却按新写入处理。空串在这里必须失败，而不是换一个随机键。
    """

    fake = _FakeTransport(_StubResponse(js_body={}))
    if v_blank is None:
        # None 与"根本不给"等价：生成键并发出请求。
        _client(fake).create_backfill(opt_idempotency_key=None)
        str_key = _only_call(fake)["kwargs"]["map_headers"]["Idempotency-Key"]
        assert len(str_key) == 32
        return
    with pytest.raises(ValueError):
        _client(fake).create_backfill(opt_idempotency_key=v_blank)
    assert fake.v_calls == []


@pytest.mark.parametrize("str_bad_key", ["", "   ", "a" * 129, "键", "tab\tkey", "has space"])
def test_idempotency_key_rejects_empty_and_non_ascii(str_bad_key):
    """空、含空格、超长、非 ASCII 键都在本地失败。

    Note:
        服务端 ``src/common/pathcheck.cpp`` 的 ``isPrintableAscii`` 是 ``0x21..0x7E``，
        空格（0x20）**不在**其中，所以「1–128 个可打印 ASCII」在服务端实际拒绝含空格的键。
        这里按同一口径提前失败，并且**不**做 strip/trim：调用方给的键是不透明标识，
        悄悄改写等于换成另一个幂等意图。
    """

    fake = _FakeTransport(_StubResponse(js_body={}))
    with pytest.raises(ValueError):
        _client(fake).create_rebuild("p" * 32, opt_idempotency_key=str_bad_key)
    assert fake.v_calls == []


def test_idempotency_key_accepts_boundary_printable_without_trimming():
    """合法键原样发送：不 trim、不改写、不改大小写。"""

    str_key = "~" * 128
    fake = _FakeTransport(_StubResponse(js_body={}))
    _client(fake).create_backfill(opt_idempotency_key=str_key)
    assert _only_call(fake)["kwargs"]["map_headers"]["Idempotency-Key"] == str_key


@pytest.mark.parametrize("str_space_key", [" a", "a ", "a b", "a\x20b"])
def test_space_in_idempotency_key_is_rejected_not_stripped(str_space_key):
    """含空格的键：本地拒绝，绝不 trim 成另一个键发出去。"""

    fake = _FakeTransport(_StubResponse(js_body={}))
    with pytest.raises(ValueError):
        _client(fake).create_backfill(opt_idempotency_key=str_space_key)
    assert fake.v_calls == []


def test_idempotency_key_accepts_all_printable_ascii_ranges():
    """可打印区间两端（0x21 '!' 与 0x7E '~'）在 1–128 长度内都合法。"""

    for str_key in ("!", "~", "!" + "~" * 127):
        fake = _FakeTransport(_StubResponse(js_body={}))
        _client(fake).create_backfill(opt_idempotency_key=str_key)
        assert _only_call(fake)["kwargs"]["map_headers"]["Idempotency-Key"] == str_key


def test_idempotency_key_rejects_non_string():
    """非字符串键给出清晰的 TypeError 语义（ValueError），不静默 str() 转换。"""

    fake = _FakeTransport(_StubResponse(js_body={}))
    with pytest.raises(ValueError):
        _client(fake).create_backfill(opt_idempotency_key=12345)  # type: ignore[arg-type]
    assert fake.v_calls == []



def test_list_imports_forwards_state_limit_cursor():
    """GET imports：state/limit/cursor 按提供值下发，其余过滤不下发。"""

    fake = _FakeTransport(_StubResponse(js_body={"items": [], "next_cursor": "cur", "watermark": 9}))
    result = _client(fake).list_imports(opt_state="PARTIAL", opt_limit=25, opt_cursor="cur-1")
    assert result["watermark"] == 9
    _assert_read_call(
        fake,
        "GET",
        "/v1/lineage/imports",
        {"state": "PARTIAL", "limit": 25, "cursor": "cur-1"},
    )


def test_list_imports_omits_absent_filters():
    """未提供的过滤/分页参数不下发，默认值由服务端决定（本层不复制默认值）。"""

    fake = _FakeTransport(_StubResponse(js_body={"items": []}))
    _client(fake).list_imports()
    _assert_read_call(fake, "GET", "/v1/lineage/imports", {})


def test_get_import_reads_by_id():
    """GET imports/{id}：详情与逐项列表分开，不把整批记录塞进详情。"""

    fake = _FakeTransport(_StubResponse(js_body={"import_id": "i" * 32}))
    assert _client(fake).get_import("i" * 32)["import_id"] == "i" * 32
    _assert_read_call(fake, "GET", f"/v1/lineage/imports/{'i' * 32}")


def test_list_import_items_forwards_status_and_cursor():
    """GET imports/{id}/items：状态过滤用 status（不是 state）。"""

    fake = _FakeTransport(_StubResponse(js_body={"items": [], "next_cursor": None}))
    _client(fake).list_import_items("i" * 32, opt_status="pending_reference", opt_limit=10,
                                    opt_cursor="c-2")
    _assert_read_call(
        fake,
        "GET",
        f"/v1/lineage/imports/{'i' * 32}/items",
        {"status": "pending_reference", "limit": 10, "cursor": "c-2"},
    )


def test_cancel_import_sends_task_action():
    """POST imports/{id}/cancel：固定路由 + task_action 请求体。"""

    fake = _FakeTransport(_StubResponse(js_body={"state": "CANCELED"}))
    _client(fake).cancel_import("i" * 32, 4, "不再需要这批材料", opt_idempotency_key="cancel-1")
    _assert_write_call(
        fake,
        "POST",
        f"/v1/lineage/imports/{'i' * 32}/cancel",
        {"expected_revision": 4, "reason": "不再需要这批材料"},
        "cancel-1",
    )


def test_retry_import_sends_task_action():
    """POST imports/{id}/retry：与 cancel 同为 task_action，但路径必须不同。"""

    fake = _FakeTransport(_StubResponse(js_body={"state": "QUEUED"}))
    _client(fake).retry_import("i" * 32, 5, "基础设施暂时失败", opt_idempotency_key="retry-1")
    _assert_write_call(
        fake,
        "POST",
        f"/v1/lineage/imports/{'i' * 32}/retry",
        {"expected_revision": 5, "reason": "基础设施暂时失败"},
        "retry-1",
    )


# ---------------------------------------------------------------------------
# trace / impact / 报告
# ---------------------------------------------------------------------------


def test_trace_sends_query_create_body():
    """POST trace：query_create 全字段原样发送，方向由路由固定。"""

    js_root = {
        "kind": "annotation",
        "id": "a" * 32,
        "version": 6,
        "episode_index": 0,
        "digest": "e" * 64,
    }
    fake = _FakeTransport(_StubResponse(js_body={"query_id": "q" * 32, "direction": "TRACE"}))
    result = _client(fake).trace(
        js_root,
        v_purposes=["train", "val", "test", "snapshot"],
        opt_max_depth=8,
        opt_max_nodes=100,
        opt_max_edges=200,
        opt_limit=50,
        opt_as_of_registration_seq=7,
        opt_idempotency_key="trace-1",
    )
    assert result["direction"] == "TRACE"
    _assert_write_call(
        fake,
        "POST",
        "/v1/lineage/trace",
        {
            "root": js_root,
            "purposes": ["train", "val", "test", "snapshot"],
            "max_depth": 8,
            "max_nodes": 100,
            "max_edges": 200,
            "limit": 50,
            "as_of_registration_seq": 7,
        },
        "trace-1",
    )


def test_impact_uses_impact_route_with_same_request_type():
    """POST impact：与 trace 共用 query_create，但路径固定为 impact。"""

    js_root = {"kind": "episode", "id": "robot_007/batch-a/attempt-000001"}
    fake = _FakeTransport(_StubResponse(js_body={"direction": "IMPACT"}))
    _client(fake).impact(js_root, v_purposes=["source"], opt_idempotency_key="impact-1")
    _assert_write_call(
        fake,
        "POST",
        "/v1/lineage/impact",
        {"root": js_root, "purposes": ["source"]},
        "impact-1",
    )


def test_query_omits_absent_optional_fields():
    """未给出的遍历限制/水位不下发；不能补 0 冒充调用方意图。"""

    js_root = {"kind": "episode", "id": "robot_007/batch-a/attempt-000002"}
    fake = _FakeTransport(_StubResponse(js_body={}))
    _client(fake).trace(js_root, opt_idempotency_key="trace-min")
    call = _only_call(fake)
    assert call["kwargs"]["opt_json"] == {"root": js_root}
    assert set(call["kwargs"]["opt_json"]) == {"root"}


def test_query_forwards_zero_registration_seq():
    """as_of_registration_seq=0 表示空图，是显式水位：必须发送而不是当作未指定。"""

    fake = _FakeTransport(_StubResponse(js_body={}))
    _client(fake).trace({"kind": "run", "id": "run-1"},
                        opt_as_of_registration_seq=0, opt_idempotency_key="trace-zero")
    call = _only_call(fake)
    assert call["kwargs"]["opt_json"]["as_of_registration_seq"] == 0


def test_get_query_forwards_limit_and_cursor():
    """GET queries/{id}：续页只带 limit/cursor，不能带新条件。"""

    fake = _FakeTransport(_StubResponse(js_body={"has_next_page": False}))
    _client(fake).get_query("q" * 32, opt_limit=50, opt_cursor="offset-50")
    _assert_read_call(
        fake,
        "GET",
        f"/v1/lineage/queries/{'q' * 32}",
        {"limit": 50, "cursor": "offset-50"},
    )


def test_export_query_returns_raw_bytes_and_download_headers():
    """导出 CSV：原始字节 + Content-Type/Content-Disposition；带项目头但无幂等键。"""

    by_body = "row_type,query_id\r\nREPORT,abc\r\n".encode("utf-8")
    res = _StubResponse(
        200,
        map_headers={
            "Content-Type": "text/csv; charset=utf-8",
            "Content-Disposition": 'attachment; filename="lineage-abc-7.csv"',
        },
        by_body=by_body,
    )
    fake = _FakeTransport(res)
    out = _client(fake).export_query("abc", "csv")
    call = _only_call(fake)
    assert call["method"] == "GET"
    assert call["path"] == "/v1/lineage/queries/abc/export"
    assert call["kwargs"]["opt_params"] == {"format": "csv"}
    # 导出按客户端项目固定（与写请求同口径），但 GET 不带幂等键。
    assert call["kwargs"]["map_headers"] == {"X-Project-ID": k_project}
    assert "Idempotency-Key" not in call["kwargs"]["map_headers"]
    assert out == QueryExportResult(
        by_body=by_body,
        opt_content_type="text/csv; charset=utf-8",
        opt_content_disposition='attachment; filename="lineage-abc-7.csv"',
    )
    assert res.b_closed is True


def test_export_query_without_project_sends_no_project_header():
    """未配置项目时不伪造 X-Project-ID：导出沿用会话当前项目。"""

    res = _StubResponse(200, by_body=b"{}")
    fake = _FakeTransport(res)
    _client(fake, str_project="").export_query("q" * 32, "json")
    assert _only_call(fake)["kwargs"]["map_headers"] == {}


@pytest.mark.parametrize(
    "n_status,str_code,cls_exc",
    [
        (410, "lineage_query_purged", SpGoneError),
        (404, "not_found", SpNotFoundError),
        (409, "lineage_disabled", SpConflictError),
    ],
)
def test_export_query_errors_are_raised_not_returned_as_bytes(n_status, str_code, cls_exc):
    """导出失败不被当成正文：错误映射抛出，调用方拿不到"看起来正常"的字节。"""

    exc = error_from_response(
        _StubResponse(n_status, js_body={"error": {"code": str_code, "message": "导出失败"}})
    )
    fake = _FakeTransport(opt_error=exc)
    with pytest.raises(cls_exc) as exc_info:
        _client(fake).export_query("q" * 32, "json")
    assert exc_info.value is exc
    assert len(fake.v_calls) == 1


def test_export_query_defaults_to_json_format():
    """导出默认 format=json；响应字节不解码。"""

    by_body = b'{"report":{},"report_sha256":"00","availability_overlay":{}}'
    res = _StubResponse(
        200,
        map_headers={
            "Content-Type": "application/json; charset=utf-8",
            "Content-Disposition": 'attachment; filename="lineage-q-3.json"',
        },
        by_body=by_body,
    )
    fake = _FakeTransport(res)
    out = _client(fake).export_query("q")
    assert _only_call(fake)["kwargs"]["opt_params"] == {"format": "json"}
    assert out.by_body == by_body
    assert out.opt_content_type == "application/json; charset=utf-8"


def test_purge_query_sends_task_action():
    """POST queries/{id}/purge：expected_revision 与 reason 是清理报告的硬要求。"""

    fake = _FakeTransport(_StubResponse(js_body={"query_id": "q" * 32, "revision": 2}))
    _client(fake).purge_query("q" * 32, 1, "人工清理过期报告", opt_idempotency_key="purge-1")
    _assert_write_call(
        fake,
        "POST",
        f"/v1/lineage/queries/{'q' * 32}/purge",
        {"expected_revision": 1, "reason": "人工清理过期报告"},
        "purge-1",
    )


# ---------------------------------------------------------------------------
# 证据与矛盾
# ---------------------------------------------------------------------------


def test_get_evidence_reads_by_id():
    """GET evidence/{id}：只读证据记录，原文件仍走既有固定版本/Blob API。"""

    fake = _FakeTransport(_StubResponse(js_body={"evidence_id": "e" * 32}))
    assert _client(fake).get_evidence("e" * 32)["evidence_id"] == "e" * 32
    _assert_read_call(fake, "GET", f"/v1/lineage/evidence/{'e' * 32}")


def test_list_conflicts_forwards_state_and_cursor():
    """GET conflicts：state 过滤与游标原样下发。"""

    fake = _FakeTransport(_StubResponse(js_body={"items": [], "next_cursor": "n"}))
    _client(fake).list_conflicts(opt_state="OPEN", opt_limit=20, opt_cursor="c-0")
    _assert_read_call(
        fake,
        "GET",
        "/v1/lineage/conflicts",
        {"state": "OPEN", "limit": 20, "cursor": "c-0"},
    )


def test_get_conflict_reads_by_id():
    """GET conflicts/{id}：矛盾组含双方变体与决定历史。"""

    fake = _FakeTransport(_StubResponse(js_body={"conflict_id": "f" * 32, "state": "OPEN"}))
    assert _client(fake).get_conflict("f" * 32)["state"] == "OPEN"
    _assert_read_call(fake, "GET", f"/v1/lineage/conflicts/{'f' * 32}")


def test_resolve_conflict_sends_reject_all_with_null_selection():
    """REJECT_ALL：selected_record_sha256 键必须存在且为 null。"""

    fake = _FakeTransport(_StubResponse(js_body={"state": "RESOLVED"}))
    _client(fake).resolve_conflict(
        "f" * 32, 3, "REJECT_ALL", "两条声明都不采信", opt_idempotency_key="resolve-1"
    )
    _assert_write_call(
        fake,
        "POST",
        f"/v1/lineage/conflicts/{'f' * 32}/resolve",
        {
            "expected_revision": 3,
            "decision": "REJECT_ALL",
            "selected_record_sha256": None,
            "reason": "两条声明都不采信",
        },
        "resolve-1",
    )


def test_resolve_conflict_selects_declaration_sha():
    """SELECT_DECLARATION：把选中的已登记声明摘要原样发送。"""

    fake = _FakeTransport(_StubResponse(js_body={"state": "RESOLVED"}))
    _client(fake).resolve_conflict(
        "f" * 32,
        4,
        "SELECT_DECLARATION",
        "以更正链父引用为准",
        opt_selected_record_sha256="a" * 64,
        opt_idempotency_key="resolve-2",
    )
    _assert_write_call(
        fake,
        "POST",
        f"/v1/lineage/conflicts/{'f' * 32}/resolve",
        {
            "expected_revision": 4,
            "decision": "SELECT_DECLARATION",
            "selected_record_sha256": "a" * 64,
            "reason": "以更正链父引用为准",
        },
        "resolve-2",
    )


# ---------------------------------------------------------------------------
# 补登记、开关与索引重建
# ---------------------------------------------------------------------------


def test_create_backfill_sends_fixed_scope():
    """POST backfills：首版 scope 是常量 AVAILABLE_HISTORY，请求体固定。"""

    fake = _FakeTransport(_StubResponse(202, js_body={"kind": "BACKFILL", "state": "QUEUED"}))
    _client(fake).create_backfill(opt_idempotency_key="backfill-1")
    _assert_write_call(
        fake,
        "POST",
        "/v1/lineage/backfills",
        {"scope": "AVAILABLE_HISTORY"},
        "backfill-1",
    )


def test_get_backfill_reads_by_id():
    """GET backfills/{id}：维护任务读覆盖水位，不需要写头。"""

    fake = _FakeTransport(_StubResponse(js_body={"kind": "BACKFILL"}))
    _client(fake).get_backfill("m" * 32)
    _assert_read_call(fake, "GET", f"/v1/lineage/backfills/{'m' * 32}")


def test_set_feature_sends_feature_write():
    """POST admin/features/lineage：feature_write 的 CAS revision 与开关值。"""

    fake = _FakeTransport(_StubResponse(js_body={"revision": 5, "enabled": True}))
    _client(fake).set_feature(4, True, opt_idempotency_key="feature-1")
    _assert_write_call(
        fake,
        "POST",
        "/v1/admin/features/lineage",
        {"expected_revision": 4, "enabled": True},
        "feature-1",
    )


@pytest.mark.parametrize("b_atomic", [True, False])
def test_set_feature_sends_optional_atomic_outbox_when_explicit(b_atomic):
    """显式给出的全局标记进入请求体；缺省路径由下一个用例证明不发送。"""

    fake = _FakeTransport(_StubResponse(js_body={"revision": 5, "enabled": True}))
    _client(fake).set_feature(
        4,
        True,
        opt_idempotency_key="feature-atomic",
        opt_atomic_outbox=b_atomic,
    )
    _assert_write_call(
        fake,
        "POST",
        "/v1/admin/features/lineage",
        {"expected_revision": 4, "enabled": True, "atomic_outbox": b_atomic},
        "feature-atomic",
    )


def test_set_feature_omits_atomic_outbox_when_not_provided():
    """缺省不发送 atomic_outbox，保持旧服务端请求体兼容。"""

    fake = _FakeTransport(_StubResponse(js_body={"revision": 5, "enabled": True}))
    _client(fake).set_feature(4, True, opt_idempotency_key="feature-default")
    _assert_write_call(
        fake,
        "POST",
        "/v1/admin/features/lineage",
        {"expected_revision": 4, "enabled": True},
        "feature-default",
    )


def test_create_rebuild_sends_project_id():
    """POST admin/lineage/rebuilds：管理路由不依赖当前项目，目标项目在请求体显式指定。"""

    fake = _FakeTransport(_StubResponse(202, js_body={"kind": "REBUILD"}))
    _client(fake).create_rebuild("r" * 32, opt_idempotency_key="rebuild-1")
    _assert_write_call(
        fake,
        "POST",
        "/v1/admin/lineage/rebuilds",
        {"project_id": "r" * 32},
        "rebuild-1",
    )


def test_get_rebuild_reads_by_id():
    """GET admin/lineage/rebuilds/{id}：重建立即读任务状态。"""

    fake = _FakeTransport(_StubResponse(js_body={"kind": "REBUILD"}))
    _client(fake).get_rebuild("m" * 32)
    _assert_read_call(fake, "GET", f"/v1/admin/lineage/rebuilds/{'m' * 32}")


# ---------------------------------------------------------------------------
# 请求头与幂等键规则
# ---------------------------------------------------------------------------


def test_empty_project_omits_project_header():
    """项目为空时省略 X-Project-ID，读写都沿用会话当前项目。"""

    fake = _FakeTransport(_StubResponse(js_body={"revision": 1, "enabled": False}))
    _client(fake, str_project="").set_feature(0, False, opt_idempotency_key="feature-empty")
    _assert_write_call(
        fake,
        "POST",
        "/v1/admin/features/lineage",
        {"expected_revision": 0, "enabled": False},
        "feature-empty",
        str_project="",
    )


@pytest.mark.parametrize("str_bad_key", ["bad\nkey", "k" * 129])
def test_invalid_idempotency_key_fails_before_any_request(str_bad_key):
    """非法幂等键在本地报 ValueError（协议头校验），不发出无意义请求。"""

    fake = _FakeTransport(_StubResponse(js_body={}))
    with pytest.raises(ValueError):
        _client(fake).create_backfill(opt_idempotency_key=str_bad_key)
    assert fake.v_calls == []


# ---------------------------------------------------------------------------
# 错误映射：沿用既有 SpApiError 层次，409/410 不重试
# ---------------------------------------------------------------------------

_STATUS_CASES = [
    (400, "lineage_watermark_out_of_range", SpInvalidRequestError),
    (404, "not_found", SpNotFoundError),
    (409, "lineage_revision_conflict", SpConflictError),
    (410, "lineage_query_purged", SpGoneError),
]


@pytest.mark.parametrize("n_status,str_code,cls_exc", _STATUS_CASES)
def test_http_errors_map_to_existing_exception_hierarchy(n_status, str_code, cls_exc):
    """400/404/409/410 走既有 error_from_response，不新增 parallel 异常类。"""

    exc = error_from_response(
        _StubResponse(
            n_status,
            js_body={
                "error": {"code": str_code, "message": "定位用说明"},
                "details": {"requested_registration_seq": 5, "current_registration_seq": 3},
            },
        )
    )
    assert isinstance(exc, cls_exc)
    assert isinstance(exc, SpApiError)
    assert exc.opt_status == n_status
    assert exc.opt_code == str_code


def test_watermark_error_surfaces_from_trace():
    """水位越界（400 lineage_watermark_out_of_range）在 trace 上按原类型抛出。"""

    exc = error_from_response(
        _StubResponse(
            400,
            js_body={
                "error": {"code": "lineage_watermark_out_of_range", "message": "水位越界"},
                "details": {"requested_registration_seq": 9, "current_registration_seq": 4},
            },
        )
    )
    fake = _FakeTransport(opt_error=exc)
    with pytest.raises(SpInvalidRequestError) as exc_info:
        _client(fake).trace({"kind": "episode", "id": "e-1"}, opt_as_of_registration_seq=9)
    assert exc_info.value is exc
    assert len(fake.v_calls) == 1


@pytest.mark.parametrize(
    "n_status,str_code,cls_exc",
    [
        (409, "lineage_revision_conflict", SpConflictError),
        (410, "lineage_query_purged", SpGoneError),
    ],
)
def test_write_conflict_and_gone_are_not_retried(n_status, str_code, cls_exc):
    """409/410 是终态：写请求只发一次，异常原样上抛，且不在可重试分类里。"""

    exc = error_from_response(
        _StubResponse(
            n_status,
            js_body={"error": {"code": str_code, "message": "定位用说明"}},
        )
    )
    fake = _FakeTransport(opt_error=exc)
    with pytest.raises(cls_exc) as exc_info:
        _client(fake).cancel_import("i" * 32, 3, "并发修改")
    assert exc_info.value is exc
    assert len(fake.v_calls) == 1
    assert is_retryable_error(exc) is False


# ---------------------------------------------------------------------------
# 重试边界：本层不额外包重试
# ---------------------------------------------------------------------------


def test_client_adds_no_retry_layer_for_transient_errors():
    """429/503 的有界重试属于 Transport；本层只转发一次，不再套一层重试循环。"""

    exc = error_from_response(
        _StubResponse(
            503,
            js_body={"error": {"code": "database_unavailable", "message": "暂时不可用"}},
        )
    )
    fake = _FakeTransport(opt_error=exc)
    with pytest.raises(SpUnavailableError) as exc_info:
        _client(fake).get_evidence("e" * 32)
    assert exc_info.value is exc
    assert len(fake.v_calls) == 1
    # 可重试分类本身不变：是否退避重试由 Transport/RetryPolicy 统一决定。
    assert is_retryable_error(exc) is True


# ---------------------------------------------------------------------------
# 公开导出
# ---------------------------------------------------------------------------


def test_lineage_client_exported_from_package():
    """调用方只 import sp_client 也能构造客户端。"""

    assert sp_client.LineageClient is LineageClient
    assert "LineageClient" in sp_client.__all__
