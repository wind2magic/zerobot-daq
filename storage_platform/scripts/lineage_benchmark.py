#!/usr/bin/env python3
"""血缘固定报告「已准备合成数据」只读容量基准（最小版 v2）。

只衡量**读取**已准备好的合成固定报告：并发逐页 ``GET /v1/lineage/queries/{id}``，
按页计时并输出 P50/P95/P99、成功速率与已验证范围。第一版明确**不覆盖**：

- 不创建 trace/impact、不导入、不清理，不写任何业务数据，也不启动集群；
- 不测量遍历/构图/写入耗时，不代表生产级容量或 SLO；
- 不伪造图数据：报告内容由调用方事先准备，任何校验不通过都判失败，不补样本凑数。

契约（只读复用）：``docs/data-lineage-design.md`` §13.3（``limit`` 是**总记录数**、
``counts`` 为完整已枚举计数、overlay 为每次读取变化的动态覆层）、``docs/contracts/
lineage-v1.schema.json``、``python/sp_client/lineage.py`` 的 ``get_query``/``export_query``。

校验口径（失败一律非零退出）：

1. **同报告基线**：每个 query_id 的第一次逐页读取给出基线——身份、该报告自己的
   ``as_of_registration_seq``、``revision``、四类 ``counts`` 与按原序的记录身份表。
   之后每轮逐页、逐记录与它对齐；基线不因"先到"而永远可信，每轮都重过全部校验；
2. **历史水位合法**：报告的 ``as_of_registration_seq`` 取自报告本身，**不要求**等于实时
   ``capability.registration_seq``；历史水位 < 当前登记水位是正常情况。只有在查询
   ``capability`` 时才校验"未来水位"（报告的 ``as_of_registration_seq`` 不得大于当前）；
3. 逐页身份：``query_id`` 与请求一致、``project_id`` 与本进程显式绑定或首页一致、
   ``direction``/``root``/``purposes`` 全页一致；
4. 逐页计数/摘要：``counts`` 四类全页相同、数组长度不超过同类计数；``report_sha256``
   与 ``revision`` 全页相同；
5. 逐页原序：``limit`` 是总记录数，按 nodes→edges→gaps→impacts 展平后按全局位置逐条
   与基线表核对；并有"声明有下一页 ⇒ 本页恰满 limit""末页累计 == counts 合计"；
6. 有界：页数、游标长度、游标重复、单页字节数、导出字节数、总行数都有上限；
7. overlay：``availability_overlay`` 是动态覆层，不参与任何内容比对（只按 item 状态
   判定）；任一 item 不是 ``available`` 时该轮记为动态 overlay 排除，不进延迟样本；
8. 导出（可选）：CSV 核原字节摘要、无 BOM、固定列序、唯一 ``REPORT`` 行与 impact 行数；
   JSON 核 ``report_sha256``、报告水位与报告字段规范化摘要。

安全：只接受 ``ipaddress`` 严格解析出的数字回环（127.0.0.0/8、::1）；每线程会话
``trust_env=False``（禁用环境代理与 netrc）、``allow_redirects=False``（显式拒绝重定向）；
失败只输出本地稳定分类与 HTTP 状态，不输出远端可控的消息文本；会话与项目只从 env 读。
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import io
import ipaddress
import json
import math
import os
import re
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Optional

kScriptVersion = "lineage-benchmark/2"

kCountKinds = ("nodes", "edges", "gaps", "impacts")
kReportKeys = frozenset(
    ("schema_version", "query_id", "project_id", "direction", "root", "purposes",
     "as_of_registration_seq", "observed_at", "nodes", "edges", "gaps", "impacts",
     "coverage", "counts", "truncated", "truncation_reasons")
)
kCsvColumns = (
    "row_type", "query_id", "as_of_registration_seq", "observed_at", "entity_json",
    "classification", "training_basis", "runtime_basis", "is_inherited", "path_json",
    "evidence_ids_json", "gap_codes_json", "truncated", "truncation_reasons_json",
)

# 输入与输出边界：拒绝无界数据，也拒绝把基准跑成压力注入。
kMaxQueryIds = 256
kMaxConcurrency = 32
kMaxRounds = 10
kPageLimitMin = 1
kPageLimitMax = 200
kMaxPagesPerTraversal = 10000
kMaxCursorLen = 4096
kMaxPageBytes = 4 << 20
kMaxExportBytes = 16 << 20
kMaxExportRows = 100000
kDefaultReadTimeout = 60.0
kMaxReadTimeout = 600.0

kIdPattern = re.compile(r"^[0-9a-f]{32}$")
kDigestPattern = re.compile(r"^[0-9a-f]{64}$")

kEnvEndpoint = "SP_LINEAGE_BENCH_ENDPOINT"
kEnvSession = "SP_LINEAGE_BENCH_SESSION"
kEnvProject = "SP_LINEAGE_BENCH_PROJECT"

# 这些代码表示"输入报告本身不合格"，与传输/服务端失败分开计数。
kInvalidSampleCodes = frozenset(
    ("invalid_sample", "counts_mismatch", "identity_drift", "digest_drift", "query_mismatch",
     "limit_exceeded", "record_count_mismatch", "original_order_mismatch",
     "original_order_unproven", "pagination_mismatch", "cursor_cycle", "invalid_page",
     "invalid_cursor", "page_too_large", "row_limit_exceeded", "watermark_mismatch")
)


class BenchmarkError(RuntimeError):
    """面向操作者的本地错误：只有本地 code 与本地说明，不含远端文本。"""

    def __init__(self, str_code: str, str_message: str) -> None:
        super().__init__(f"{str_code}: {str_message}")
        self.str_code = str_code
        self.str_message = str_message


# ---------------------------------------------------------------------------
# 输入解析与校验
# ---------------------------------------------------------------------------


def parse_query_ids(str_raw: str) -> list[str]:
    """逗号分隔的 32 位小写十六进制 query_id，保序去重；越界即拒绝。"""

    v_ids = [str_part.strip() for str_part in str_raw.split(",") if str_part.strip()]
    if not v_ids:
        raise BenchmarkError("empty_query_ids", "query IDs 列表为空")
    if len(v_ids) > kMaxQueryIds:
        raise BenchmarkError("too_many_query_ids", f"query IDs 最多 {kMaxQueryIds} 个")
    v_seen: list[str] = []
    for n_index, str_id in enumerate(v_ids, start=1):
        if not kIdPattern.match(str_id):
            # 不回显可能是敏感值的输入，只报位置与长度。
            raise BenchmarkError("invalid_query_id", f"第 {n_index} 个 query ID 不是 32 位小写十六进制")
        if str_id not in v_seen:
            v_seen.append(str_id)
    return v_seen


def parse_bounded_int(str_name: str, str_code: str, n_value: Any, n_low: int, n_high: int) -> int:
    """把参数限在闭区间内，越界即拒绝（不静默截断）。"""

    if not isinstance(n_value, int) or isinstance(n_value, bool):
        raise BenchmarkError(str_code, f"{str_name} 必须是整数")
    if n_value < n_low or n_value > n_high:
        raise BenchmarkError(str_code, f"{str_name} 必须在 [{n_low}, {n_high}]")
    return n_value


def validate_endpoint(str_endpoint: str) -> str:
    """只接受 ``ipaddress`` 严格解析出的**数字**回环地址（127.0.0.0/8 或 ::1）。

    - 不做 DNS：``localhost`` 与任何主机名一律拒绝，避免解析结果可控；
    - 拒绝 userinfo、路径、查询串、片段与非 http(s) 协议；端口必须显式且合法；
    - 返回规范化后的 ``scheme://[v6]:port``（无末尾斜杠）。

    Raises:
        BenchmarkError: 入口不合法。
    """

    if not isinstance(str_endpoint, str) or not str_endpoint.strip():
        raise BenchmarkError("invalid_endpoint", "endpoint 为空")
    str_endpoint = str_endpoint.strip()
    if any(str_ch in str_endpoint for str_ch in ("\n", "\r", "\x00", " ", "\t")):
        raise BenchmarkError("invalid_endpoint", "endpoint 含控制字符或空白")
    match = re.match(r"^(https?)://([^/?#]+)/?$", str_endpoint)
    if not match:
        raise BenchmarkError("invalid_endpoint", "只接受 scheme://host:port（可带单个末尾 /），且不得带路径或查询串")
    str_scheme, str_authority = match.group(1), match.group(2)
    if "@" in str_authority:
        raise BenchmarkError("invalid_endpoint", "endpoint 不得内嵌凭据")
    match_host = re.match(r"^\[([0-9A-Fa-f:.]+)\]:(\d{1,5})$", str_authority)
    if match_host:
        str_host, str_port = match_host.group(1), match_host.group(2)
    else:
        match_host = re.match(r"^([^:\[\]]+):(\d{1,5})$", str_authority)
        if not match_host:
            raise BenchmarkError("invalid_endpoint", "endpoint 必须显式给出 host:port（IPv6 用 [] 包裹）")
        str_host, str_port = match_host.group(1), match_host.group(2)
    n_port = int(str_port)
    if not 1 <= n_port <= 65535:
        raise BenchmarkError("invalid_endpoint", "endpoint 端口越界")
    try:
        v_ip = ipaddress.ip_address(str_host)
    except ValueError as exc:
        # 主机名（含 localhost）在这里被拒：不做 DNS，不信任名字解析。
        raise BenchmarkError("non_numeric_endpoint", "endpoint 主机必须是数字 IP 字面量") from exc
    if not v_ip.is_loopback:
        raise BenchmarkError("non_loopback_endpoint", "endpoint 必须是回环地址（127.0.0.0/8 或 ::1）")
    str_out_host = f"[{v_ip.compressed}]" if v_ip.version == 6 else v_ip.compressed
    return f"{str_scheme}://{str_out_host}:{n_port}"


def read_env_inputs(opt_env=None) -> tuple[Optional[str], Optional[str], str]:
    """从环境读会话与项目；非法值只报本地分类，不回显内容。"""

    map_env = os.environ if opt_env is None else opt_env
    str_session = (map_env.get(kEnvSession) or "").strip()
    str_project = (map_env.get(kEnvProject) or "").strip()
    if str_project and not kIdPattern.match(str_project):
        raise BenchmarkError("invalid_project", f"{kEnvProject} 必须是 32 位小写十六进制")
    if any(str_ch in str_session for str_ch in ("\n", "\r", "\x00")):
        raise BenchmarkError("invalid_session", f"{kEnvSession} 含控制字符")
    return (str_session or None), (str_project or None), str_endpoint_from_env(map_env)


def str_endpoint_from_env(map_env) -> str:
    """endpoint 默认取自环境（不进 argv 日志）。"""

    return (map_env.get(kEnvEndpoint) or "").strip()


# ---------------------------------------------------------------------------
# 摘要与记录身份
# ---------------------------------------------------------------------------


def digest_bytes(by_data: bytes) -> str:
    """64 位小写十六进制 SHA-256。"""

    return hashlib.sha256(by_data).hexdigest()


def canonical_json_bytes(js_value: Any) -> bytes:
    """规范化 JSON：键排序、紧凑分隔符、不转义非 ASCII。"""

    return json.dumps(js_value, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def digest_json(js_value: Any) -> str:
    """规范化 JSON 的 SHA-256。"""

    return digest_bytes(canonical_json_bytes(js_value))


def record_key(str_kind: str, js_record: Any) -> str:
    """记录身份：nodes/edges 用稳定 ID；gaps/impacts 无 ID，用规范化摘要。"""

    if isinstance(js_record, dict):
        if str_kind == "nodes" and isinstance(js_record.get("node_id"), str):
            return js_record["node_id"]
        if str_kind == "edges" and isinstance(js_record.get("relation_id"), str):
            return js_record["relation_id"]
    return "~" + digest_json(js_record)


# ---------------------------------------------------------------------------
# 页面校验
# ---------------------------------------------------------------------------


def page_view(js_page: Any, str_query_id: str, opt_project: Optional[str],
              opt_baseline: Optional["TraversalResult"], str_label: str) -> dict:
    """校验一页并把调用方要用的字段整理成一个普通 dict（不另立数据类）。

    水位以**报告自身**的 ``as_of_registration_seq`` 为准：不与实时 capability 比较，
    允许历史水位 < 当前登记水位；给出基线时本页必须与基线完全一致。
    """

    if not isinstance(js_page, dict):
        raise BenchmarkError("invalid_page", f"{str_label} 不是 JSON 对象")
    if js_page.get("query_id") != str_query_id:
        raise BenchmarkError("query_mismatch", f"{str_label} 的 query_id 与请求不一致")
    str_project = js_page.get("project_id")
    if not isinstance(str_project, str) or not kIdPattern.match(str_project):
        raise BenchmarkError("invalid_page", f"{str_label} 的 project_id 非法")
    if opt_project is not None and str_project != opt_project:
        raise BenchmarkError("identity_drift", f"{str_label} 的 project_id 与绑定项目不一致")
    str_direction = js_page.get("direction")
    if str_direction not in ("TRACE", "IMPACT"):
        raise BenchmarkError("invalid_page", f"{str_label} 的 direction 非法")
    if not isinstance(js_page.get("root"), dict) or not isinstance(js_page.get("purposes"), list):
        raise BenchmarkError("invalid_page", f"{str_label} 缺少 root/purposes")
    n_watermark = js_page.get("as_of_registration_seq")
    str_report_sha, n_revision = js_page.get("report_sha256"), js_page.get("revision")
    if not isinstance(n_watermark, int) or isinstance(n_watermark, bool) or n_watermark < 0:
        raise BenchmarkError("invalid_page", f"{str_label} 的 as_of_registration_seq 非法")
    if not isinstance(str_report_sha, str) or not kDigestPattern.match(str_report_sha):
        raise BenchmarkError("invalid_page", f"{str_label} 的 report_sha256 非法")
    if not isinstance(n_revision, int) or isinstance(n_revision, bool) or n_revision < 1:
        raise BenchmarkError("invalid_page", f"{str_label} 的 revision 非法")

    js_counts = js_page.get("counts")
    if not isinstance(js_counts, dict):
        raise BenchmarkError("counts_mismatch", f"{str_label} 缺少 counts")
    map_counts, map_records = {}, {}
    for str_kind in kCountKinds:
        n_count = js_counts.get(str_kind)
        v_arr = js_page.get(str_kind)
        if not isinstance(n_count, int) or isinstance(n_count, bool) or n_count < 0:
            raise BenchmarkError("counts_mismatch", f"{str_label} 的 counts.{str_kind} 非法")
        if not isinstance(v_arr, list):
            raise BenchmarkError("invalid_page", f"{str_label} 的 {str_kind} 不是数组")
        if len(v_arr) > n_count:
            raise BenchmarkError("counts_mismatch", f"{str_label} 的 {str_kind} 多于 counts")
        map_counts[str_kind], map_records[str_kind] = n_count, v_arr

    b_truncated, b_has_next = js_page.get("truncated"), js_page.get("has_next_page")
    if not isinstance(b_truncated, bool) or not isinstance(b_has_next, bool):
        raise BenchmarkError("invalid_page", f"{str_label} 缺少 truncated/has_next_page")
    opt_cursor = js_page.get("next_cursor")
    if opt_cursor is not None:
        if not isinstance(opt_cursor, str) or not opt_cursor or len(opt_cursor) > kMaxCursorLen:
            raise BenchmarkError("invalid_cursor", f"{str_label} 的 next_cursor 非法或超长")
    if b_has_next != (opt_cursor is not None):
        raise BenchmarkError("pagination_mismatch", f"{str_label} 的 has_next_page 与 next_cursor 不自洽")

    js_overlay = js_page.get("availability_overlay")
    if not isinstance(js_overlay, dict) or not isinstance(js_overlay.get("items"), list):
        raise BenchmarkError("invalid_page", f"{str_label} 缺少 availability_overlay")
    n_dynamic = 0
    for js_item in js_overlay["items"]:
        if not isinstance(js_item, dict) or not isinstance(js_item.get("state"), str):
            raise BenchmarkError("invalid_page", f"{str_label} 的 overlay item 非法")
        n_dynamic += js_item["state"] != "available"

    if opt_baseline is not None:
        if n_watermark != opt_baseline.n_watermark:
            raise BenchmarkError("watermark_mismatch", f"{str_label} 水位与同报告基线不一致")
        if str_report_sha != opt_baseline.str_report_sha256 or n_revision != opt_baseline.n_revision:
            raise BenchmarkError("digest_drift", f"{str_label} 的 report_sha256/revision 与基线不一致")
        if map_counts != opt_baseline.map_counts:
            raise BenchmarkError("counts_mismatch", f"{str_label} 的 counts 与基线不一致")
        if (str_direction != opt_baseline.str_direction
                or digest_json(js_page.get("root")) != opt_baseline.str_root_digest
                or digest_json(js_page.get("purposes")) != opt_baseline.str_purposes_digest):
            raise BenchmarkError("identity_drift", f"{str_label} 的身份/条件与基线不一致")

    return {
        "str_direction": str_direction, "n_watermark": n_watermark, "map_counts": map_counts,
        "str_report_sha256": str_report_sha, "n_revision": n_revision, "map_records": map_records,
        "b_has_next": b_has_next, "opt_next_cursor": opt_cursor, "b_truncated": b_truncated,
        "n_dynamic": n_dynamic, "str_project_id": str_project,
        "str_root_digest": digest_json(js_page.get("root")),
        "str_purposes_digest": digest_json(js_page.get("purposes")),
    }


@dataclass
class TraversalResult:
    """一次完整逐页遍历：只保留摘要、逐页耗时与规模，不保留正文。"""

    n_pages: int = 0
    n_records_read: int = 0
    str_query_id: str = ""
    str_project_id: str = ""
    str_direction: str = ""
    str_root_digest: str = ""
    str_purposes_digest: str = ""
    n_watermark: int = 0
    map_counts: dict = field(default_factory=dict)
    str_report_sha256: str = ""
    n_revision: int = 0
    b_truncated: bool = False
    v_record_keys: list = field(default_factory=list)
    n_dynamic_overlay_items: int = 0
    str_concat_digest: str = ""


def verify_page_positions(
    v_page_keys: list,
    opt_table: Optional[list],
    n_page_index: int,
    n_limit: int,
    str_kind: str,
    n_kind_base: int,
) -> int:
    """原序核对：本页记录必须落在原序的全局位置（``limit`` 为总记录数，§13.3）。

    第 k 页第 i 条（同类内）的全局序号 = ``k*limit + 本页该类之前的记录数 + i``。基线表给出
    某次完整遍历的到手顺序；首次遍历建立基线时没有独立表可比，位置检查退化为"序号连续"，
    由收尾断言与跨轮次整表摘要补足。

    Returns:
        实际比对到基线的记录数。
    """

    if n_limit < 1 or n_kind_base < 0:
        raise BenchmarkError("invalid_limit", "limit/页内起点非法")
    n_checked = 0
    for n_index, str_key in enumerate(v_page_keys):
        n_pos = n_page_index * n_limit + n_kind_base + n_index
        if opt_table is None:
            continue
        if n_pos >= len(opt_table):
            raise BenchmarkError("original_order_mismatch", f"page#{n_page_index + 1} 位置 {n_pos} 越界")
        str_was_kind, str_was_key = opt_table[n_pos]
        if str_was_kind != str_kind or str_was_key != str_key:
            raise BenchmarkError("original_order_mismatch", f"page#{n_page_index + 1} {str_kind} 位置 {n_pos} 错位")
        n_checked += 1
    return n_checked


def collect_traversal(
    fn_get_page: Callable[..., Any],
    str_query_id: str,
    n_limit: int,
    opt_project: Optional[str] = None,
    opt_baseline: Optional[TraversalResult] = None,
) -> TraversalResult:
    """按游标逐页拉取并校验一份固定报告。

    Args:
        fn_get_page: ``(query_id, limit, cursor) -> page``；时序由调用方在外面测。
        str_query_id: 目标报告。
        n_limit: 每页总记录数。
        opt_project: 显式绑定的项目 ID。
        opt_baseline: 同报告基线；给出时逐页对齐。

    Raises:
        BenchmarkError: 任一页不合格，或页数/游标超限。
    """

    v_result = TraversalResult(str_query_id=str_query_id)
    opt_cursor: Optional[str] = None
    map_seen: set = set()
    opt_table = opt_baseline.v_record_keys if opt_baseline is not None else None
    if opt_baseline is not None:
        # 有基线时 ``map_counts`` 不会在首页分支填写；直接继承已逐项核对过的基线计数，
        # 让收尾的 ``original_order_unproven`` 用同一份非空计数与 ``map_checked`` 比较。
        v_result.map_counts = dict(opt_baseline.map_counts)
    v_concat: list = []
    map_checked: dict = {str_kind: 0 for str_kind in kCountKinds}
    for n_page in range(kMaxPagesPerTraversal):
        js_page = fn_get_page(str_query_id, n_limit, opt_cursor)
        # 建立基线的首轮没有外部基线可对齐，但同一轮内后续页必须与首页一致：
        # 把首页事实当作"轮内基线"传入，复用水位/摘要/计数/身份检查（drift 即计数/摘要/身份不符）。
        opt_page_baseline = opt_baseline
        if opt_page_baseline is None and n_page > 0:
            opt_page_baseline = v_result
        v_facts = page_view(js_page, str_query_id, opt_project, opt_page_baseline, f"page#{n_page + 1}")
        if opt_baseline is None and n_page == 0:
            # 未显式绑定项目时，用首页的 project_id 作为本报告绑定，后续页必须一致。
            if opt_project is None:
                opt_project = js_page.get("project_id")
            v_result.str_project_id = str(opt_project or "")
            v_result.str_direction = v_facts["str_direction"]
            v_result.str_root_digest = str(v_facts["str_root_digest"])
            v_result.str_purposes_digest = str(v_facts["str_purposes_digest"])
            v_result.n_watermark = v_facts["n_watermark"]
            v_result.map_counts = dict(v_facts["map_counts"])
            v_result.str_report_sha256 = v_facts["str_report_sha256"]
            v_result.n_revision = v_facts["n_revision"]
            v_result.b_truncated = v_facts["b_truncated"]
            if sum(v_facts["map_counts"].values()) == 0:
                raise BenchmarkError("invalid_sample", "报告四类计数合计为 0，空报告没有可测样本")

        n_page_cursor = 0
        for str_kind in kCountKinds:
            v_arr = v_facts["map_records"][str_kind]
            v_keys = [record_key(str_kind, js_record) for js_record in v_arr]
            map_checked[str_kind] += verify_page_positions(
                v_keys, opt_table, n_page, n_limit, str_kind, n_page_cursor
            )
            n_page_cursor += len(v_keys)
            v_result.v_record_keys.extend((str_kind, str_key) for str_key in v_keys)
            v_concat.append((str_kind, v_arr))

        n_page_records = sum(len(v_facts["map_records"][str_kind]) for str_kind in kCountKinds)
        n_total = sum(v_facts["map_counts"].values())
        if n_page_records > n_limit:
            raise BenchmarkError("limit_exceeded", f"page#{n_page + 1} 共 {n_page_records} 条超过 limit")
        if v_facts["b_has_next"]:
            if n_page_records != n_limit:
                raise BenchmarkError("pagination_mismatch", f"page#{n_page + 1} 声明有下一页但未满页")
        elif n_page * n_limit + n_page_records != n_total:
            raise BenchmarkError("record_count_mismatch", f"page#{n_page + 1} 末页累计与 counts 不一致")

        v_result.n_dynamic_overlay_items += v_facts["n_dynamic"]
        v_result.n_pages += 1
        v_result.n_records_read += n_page_records
        if not v_facts["b_has_next"]:
            opt_cursor = None
            break
        opt_cursor = v_facts["opt_next_cursor"]
        if opt_cursor in map_seen:
            raise BenchmarkError("cursor_cycle", f"page#{n_page + 1} 游标重复")
        map_seen.add(opt_cursor)
    else:
        raise BenchmarkError("page_budget_exceeded", "页数超过上限，拒绝无界读取")

    if opt_cursor is not None:
        raise BenchmarkError("pagination_mismatch", "报告声明有下一页但没有游标")
    if opt_table is not None and sum(map_checked.values()) != sum(v_result.map_counts.values()):
        raise BenchmarkError("original_order_unproven", "记录未全部核到原序位置，不能证明顺序")
    v_result.str_concat_digest = digest_json([[str_kind, v_arr] for str_kind, v_arr in v_concat])
    if opt_baseline is not None and v_result.str_concat_digest != opt_baseline.str_concat_digest:
        raise BenchmarkError("original_order_mismatch", "按原序拼接的记录摘要与基线不一致")
    return v_result


# ---------------------------------------------------------------------------
# 导出核验（只读，只核摘要与信封）
# ---------------------------------------------------------------------------


@dataclass
class ExportFacts:
    """导出核验结果：只存摘要与计数，不存字节。"""

    str_format: str
    b_ok: bool
    str_status: str
    str_byte_sha256: str = ""
    str_normalized_sha256: str = ""
    n_bytes: int = 0
    n_rows: int = 0


def check_export(
    str_format: str,
    by_body: bytes,
    map_headers: dict,
    str_query_id: str,
    n_watermark: int,
    str_report_sha: str,
    map_counts: dict,
) -> ExportFacts:
    """核验一次导出：原字节摘要、下载头与（可选）规范化内容摘要。

    Note:
        CSV 只核字节摘要、列序、唯一 ``REPORT`` 行与去重后的 impact 行数；日志与报告只出现
        摘要与计数，不出现单元格内容。overlay 含非 available 项时只记状态、不做内容比对。
    """

    by_body = bytes(by_body)
    str_sha, n_bytes = digest_bytes(by_body), len(by_body)

    def fail(str_status: str, n_rows: int = 0) -> ExportFacts:
        return ExportFacts(str_format, False, str_status, str_sha, "", n_bytes, n_rows)

    if n_bytes > kMaxExportBytes:
        return fail("export_too_large")
    str_type = (map_headers.get("Content-Type") or "").lower()
    if by_body[:3] == b"\xef\xbb\xbf":
        return fail("export_bom")
    b_csv = str_format == "csv"
    if (b_csv and not str_type.startswith("text/csv")) or (not b_csv and "json" not in str_type):
        return fail("content_type_mismatch")

    if not b_csv:
        try:
            js_export = json.loads(by_body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            return fail("json_not_json")
        js_report = js_export.get("report") if isinstance(js_export, dict) else None
        if not isinstance(js_report, dict):
            return fail("json_missing_report")
        if js_export.get("report_sha256") != str_report_sha:
            return fail("json_report_sha_mismatch")
        if js_report.get("query_id") != str_query_id or js_report.get("as_of_registration_seq") != n_watermark:
            return fail("json_report_mismatch")
        if js_report.get("counts") != map_counts or set(js_report) != kReportKeys:
            return fail("json_report_shape")
        js_overlay = js_export.get("availability_overlay")
        b_clean = isinstance(js_overlay, dict) and all(
            isinstance(js_item, dict) and js_item.get("state") == "available"
            for js_item in js_overlay.get("items", [])
        )
        n_rows = sum(len(js_report.get(str_kind) or []) for str_kind in kCountKinds)
        if n_rows > kMaxExportRows:
            return fail("row_limit_exceeded", n_rows)
        return ExportFacts(str_format, True, "cross_checked" if b_clean else "overlay_dynamic",
                           str_sha, digest_json(js_report), n_bytes, n_rows)

    try:
        v_rows = list(csv.reader(io.StringIO(by_body.decode("utf-8"), newline="")))
    except UnicodeDecodeError:
        return fail("csv_not_utf8")
    if not v_rows or tuple(v_rows[0][: len(kCsvColumns)]) != kCsvColumns:
        return fail("csv_header_mismatch")
    if len(v_rows) - 1 > kMaxExportRows:
        return fail("row_limit_exceeded")
    n_report, v_entity = 0, set()
    for v_row in v_rows[1:]:
        if not v_row or v_row == [""]:
            continue
        dict_row = dict(zip(kCsvColumns, v_row + [""] * (len(kCsvColumns) - len(v_row))))
        if dict_row["row_type"] == "REPORT":
            n_report += 1
            continue
        if dict_row["row_type"] != "IMPACT" or dict_row["query_id"] != str_query_id:
            return fail("csv_row_invalid")
        try:
            json.loads(dict_row["entity_json"])
        except json.JSONDecodeError:
            return fail("csv_entity_not_json")
        v_entity.add(digest_json(dict_row["entity_json"]))
    if n_report != 1:
        return fail("csv_report_row_count")
    n_unique = len(v_entity)
    if n_unique != int(map_counts.get("impacts", 0)):
        return fail("csv_impact_count_mismatch", n_unique)
    return ExportFacts(str_format, True, "effect_only", str_sha, digest_json(sorted(v_entity)), n_bytes, n_unique)


# ---------------------------------------------------------------------------
# 统计：分位数与"成功实测速率"
# ---------------------------------------------------------------------------


def percentile(v_sorted: list, d_percent: float) -> float:
    """最近秩百分位；空样本抛 ValueError。"""

    if not v_sorted:
        raise ValueError("samples 为空")
    if d_percent <= 0:
        return float(v_sorted[0])
    if d_percent >= 100:
        return float(v_sorted[-1])
    n_rank = max(1, math.ceil(d_percent / 100.0 * len(v_sorted)))
    return float(v_sorted[min(n_rank, len(v_sorted)) - 1])


def compute_latency_summary(v_samples_s: list) -> dict:
    """P50/P95/P99（毫秒）与样本量；空样本返回 None 而不是 0。"""

    if not v_samples_s:
        return {"count": 0, "p50_ms": None, "p95_ms": None, "p99_ms": None,
                "min_ms": None, "max_ms": None}
    v_sorted = sorted(float(n) for n in v_samples_s)
    return {
        "count": len(v_sorted),
        "p50_ms": round(percentile(v_sorted, 50.0) * 1000.0, 3),
        "p95_ms": round(percentile(v_sorted, 95.0) * 1000.0, 3),
        "p99_ms": round(percentile(v_sorted, 99.0) * 1000.0, 3),
        "min_ms": round(v_sorted[0] * 1000.0, 3),
        "max_ms": round(v_sorted[-1] * 1000.0, 3),
    }


def success_rate(n_success_pages: int, n_interval_seconds: float, n_pages_attempted: int) -> dict:
    """成功实测速率 = 成功页数 ÷ **该测量区间的总单调墙钟**。

    Note:
        刻意不用 ``sum(单页耗时)`` 当分母：并发下各页耗时相互重叠，求和会高估吞吐。
        墙钟区间只覆盖正式计时段（基线建立与校验已完成），见 ``run_benchmark``。
    """

    if n_success_pages <= 0 or n_interval_seconds <= 0.0:
        return {
            "success_pages": n_success_pages, "attempted_pages": n_pages_attempted,
            "measure_interval_seconds": round(max(n_interval_seconds, 0.0), 6),
            "success_pages_per_s": None, "basis": "unavailable",
        }
    return {
        "success_pages": n_success_pages,
        "attempted_pages": n_pages_attempted,
        "measure_interval_seconds": round(n_interval_seconds, 6),
        "success_pages_per_s": round(n_success_pages / n_interval_seconds, 3),
        "basis": "successful_pages / monotonic wall clock of the timed interval only; "
                 "baseline building, verification and export checks are excluded",
    }


# ---------------------------------------------------------------------------
# 传输：每线程禁用环境代理、显式拒绝重定向
# ---------------------------------------------------------------------------


class LoopbackPageSource:
    """只读页面来源：直接走 requests，每线程一个 ``trust_env=False`` 会话。

    Note:
        不复用 SDK Transport 的会话工厂（它用默认 ``trust_env=True``，会读环境代理）；
        但仍按同一契约（Bearer + ``X-Project-ID``、``allow_redirects=False``、非 2xx 映射为
        带 HTTP 状态的本地错误）发请求。
    """

    def __init__(self, str_endpoint: str, opt_session: Optional[str], opt_project: Optional[str],
                 d_read_timeout: float) -> None:
        import requests

        self.m_endpoint = str_endpoint
        self.m_opt_token = opt_session
        self.m_opt_project = opt_project
        self.m_timeout = (10.0, d_read_timeout)
        self.m_requests = requests
        self.m_lock = threading.Lock()
        self.m_v_sessions: list = []

    def _session(self):
        """每线程独立会话；全部关闭 ``trust_env``（不读环境代理与 netrc）。"""

        from requests.adapters import HTTPAdapter

        session = getattr(threading.current_thread(), "_lb_session", None)
        if session is not None:
            return session
        session = self.m_requests.Session()
        # trust_env=False：不读 HTTP(S)_PROXY/ALL_PROXY、.netrc 与 REQUESTS_CA_BUNDLE，
        # 保证每一次请求都直连本机回环，不会因宿主设置被代理转发出去。
        session.trust_env = False
        adapter = HTTPAdapter(max_retries=0)
        session.mount("http://", adapter)
        session.mount("https://", adapter)
        setattr(threading.current_thread(), "_lb_session", session)
        with self.m_lock:
            self.m_v_sessions.append(session)
        return session

    def _get(self, str_path: str, map_params: Optional[dict] = None) -> tuple[bytes, dict]:
        """发一次 GET；返回 (原始字节, 响应头)。

        Raises:
            BenchmarkError: 传输失败或非 2xx；只带本地分类与 HTTP 状态，不带远端消息。
        """

        map_headers = {"Accept": "application/json, text/csv"}
        if self.m_opt_token:
            map_headers["Authorization"] = f"Bearer {self.m_opt_token}"
        if self.m_opt_project:
            map_headers["X-Project-ID"] = self.m_opt_project
        try:
            res = self._session().get(
                f"{self.m_endpoint}{str_path}", params=map_params, headers=map_headers,
                timeout=self.m_timeout, allow_redirects=False,
            )
        except self.m_requests.exceptions.Timeout as exc:
            raise BenchmarkError("request_timeout", "请求超时") from exc
        except self.m_requests.exceptions.RequestException as exc:
            # 异常文本可能包含 URL；这里只保留类型名。
            raise BenchmarkError("transport_failed", f"传输失败({type(exc).__name__})") from exc
        try:
            if 300 <= res.status_code < 400:
                raise BenchmarkError("redirect_rejected", f"拒绝重定向(HTTP {res.status_code})")
            if res.status_code >= 400:
                raise BenchmarkError("http_error", f"服务端错误(HTTP {res.status_code})")
            return bytes(res.content), dict(res.headers)
        finally:
            res.close()

    def get_page(self, str_query_id: str, n_limit: int, opt_cursor: Optional[str]) -> Any:
        map_params: dict = {"limit": int(n_limit)}
        if opt_cursor is not None:
            map_params["cursor"] = opt_cursor
        by_body, _ = self._get(f"/v1/lineage/queries/{str_query_id}", map_params)
        if len(by_body) > kMaxPageBytes:
            raise BenchmarkError("page_too_large", "单页响应超过字节上限")
        try:
            return json.loads(by_body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise BenchmarkError("invalid_page", "单页响应不是 UTF-8 JSON") from exc

    def capability_watermark(self) -> Optional[int]:
        """尽力读取 ``registration_seq``（只用于"未来水位"校验）；失败返回 None。"""

        try:
            by_body, _ = self._get("/v1/lineage/capability")
            js_cap = json.loads(by_body.decode("utf-8"))
        except BenchmarkError:
            return None
        except (UnicodeDecodeError, json.JSONDecodeError):
            return None
        n_seq = js_cap.get("registration_seq") if isinstance(js_cap, dict) else None
        return n_seq if isinstance(n_seq, int) and not isinstance(n_seq, bool) else None

    def export(self, str_query_id: str, str_format: str) -> tuple[bytes, dict]:
        return self._get(f"/v1/lineage/queries/{str_query_id}/export", {"format": str_format})

    def close(self) -> None:
        with self.m_lock:
            for session in self.m_v_sessions:
                try:
                    session.close()
                except Exception:  # noqa: BLE001 - 关闭失败不影响结论
                    pass
            self.m_v_sessions = []


# ---------------------------------------------------------------------------
# 基准主流程：先校验建基线，再单独计时
# ---------------------------------------------------------------------------


def _validate_once(fn_get_page: Callable, v_query_ids: list, n_limit: int,
                   opt_project: Optional[str]) -> dict:
    """**不做计时**的基线建立：每个 query 建一份同报告基线。

    首轮完整遍历即基线（不依赖任何先前状态）；本轮全部校验通过后才进入计时段，
    因此计时段里的样本都是"已核验可读"的页。
    """

    map_baselines: dict = {}
    for str_query_id in v_query_ids:
        map_baselines[str_query_id] = collect_traversal(fn_get_page, str_query_id, n_limit, opt_project)
    return map_baselines


def _check_future_watermark(map_baselines: dict, opt_capability_seq: Optional[int]) -> None:
    """只有真正读到了 ``capability.registration_seq`` 才校验未来水位。

    Note:
        历史报告水位 < 当前登记水位是正常情况，不做任何"必须相等"的校验。
    """

    if opt_capability_seq is None:
        return
    for str_query_id, v_base in map_baselines.items():
        if v_base.n_watermark > opt_capability_seq:
            raise BenchmarkError("watermark_mismatch", f"{str_query_id} 报告水位超过当前登记水位")


def run_benchmark(
    fn_get_page: Callable,
    fn_export: Optional[Callable],
    v_query_ids: list,
    n_concurrency: int,
    n_rounds: int,
    n_limit: int,
    str_export_mode: str,
    opt_project: Optional[str] = None,
    opt_capability_seq: Optional[int] = None,
) -> dict:
    """跑完整基准：基线校验与正式计时分离，返回报告字典（纯函数，测试可注入 mock）。

    Args:
        fn_get_page: ``(query_id, limit, cursor) -> page``。
        fn_export: ``(query_id, format) -> (bytes, headers)``；None 表示不导出。
        v_query_ids: 目标报告列表。
        n_concurrency: 并发（<= 目标数）。
        n_rounds: 计时轮次数。
        n_limit: 每页总记录数。
        str_export_mode: off/csv/json/both。
        opt_project: 显式绑定的项目 ID。
        opt_capability_seq: ``capability.registration_seq``（只做未来水位校验）。

    Raises:
        BenchmarkError: 仅当输入参数本身不可用（如 query 列表非法）；报告/传输层面的
        基线失败会折算成 ``ok=False`` 的报告返回，而不是抛出，便于统一记录错误分类。
    """

    # 1) 基线：不计时。基线失败折算成失败报告（含错误分类），不进入计时段，
    #    避免把不可信的读数计入样本，也让调用方拿到统一的报告结构。
    v_samples_s: list = []
    v_errors: list = []
    map_counters = {"success": 0, "failure": 0, "timeout": 0, "invalid_sample": 0,
                    "dynamic_overlay": 0}
    map_baselines: dict = {}
    try:
        map_baselines = _validate_once(fn_get_page, v_query_ids, n_limit, opt_project)
    except BenchmarkError as exc:
        str_status = (
            "invalid_sample" if exc.str_code in kInvalidSampleCodes
            else ("timeout" if exc.str_code == "request_timeout" else "failure")
        )
        map_counters[str_status] = map_counters.get(str_status, 0) + 1
        v_errors.append({"scope": "baseline", "status": str_status, "detail": exc.str_code})
        return _build_report(
            v_query_ids, n_concurrency, n_rounds, n_limit, str_export_mode,
            v_samples_s, v_errors, map_counters, [], {}, [], 0, 0.0, False,
        )
    # 未来水位是运行前的输入级校验，仍按异常拒绝（不是逐报告样本失败）。
    _check_future_watermark(map_baselines, opt_capability_seq)

    # 2) 正式计时：区间墙钟取单调钟，分母是成功页数。
    v_tasks: list = [(str_qid, n_round) for n_round in range(1, n_rounds + 1) for str_qid in v_query_ids]
    b_include_export = str_export_mode != "off" and fn_export is not None
    v_export_facts: list = []
    v_success_rounds: list = []
    n_attempted = 0
    n_task = 0
    lock = threading.Lock()
    b_abort = threading.Event()

    def fn_worker() -> None:
        nonlocal n_task, n_attempted
        while not b_abort.is_set():
            with lock:
                if n_task >= len(v_tasks):
                    return
                str_qid, n_round = v_tasks[n_task]
                n_task += 1
            try:
                # 每轮以基线与同报告对齐；逐页计时在 _timed 包装里累计。
                fn_timed, v_round_samples = _timed(fn_get_page)
                v_run = collect_traversal(
                    fn_timed, str_qid, n_limit, opt_project, map_baselines[str_qid],
                )
                with lock:
                    n_attempted += v_run.n_pages
                    if v_run.n_dynamic_overlay_items > 0:
                        map_counters["dynamic_overlay"] += 1
                        v_errors.append({"scope": "round", "query_id": str_qid, "round": n_round,
                                         "status": "dynamic_overlay",
                                         "detail": "availability_overlay_not_available"})
                        continue
                    map_counters["success"] += 1
                    # 只有校验通过的轮次才把逐页耗时并入样本。
                    v_samples_s.extend(v_round_samples)
                    v_success_rounds.append((str_qid, v_run))
            except BenchmarkError as exc:
                with lock:
                    n_attempted += 1
                    str_status = (
                        "invalid_sample" if exc.str_code in kInvalidSampleCodes
                        else ("timeout" if exc.str_code == "request_timeout" else "failure")
                    )
                    map_counters[str_status] = map_counters.get(str_status, 0) + 1
                    v_errors.append({"scope": "round", "query_id": str_qid, "round": n_round,
                                     "status": str_status, "detail": exc.str_code})
                b_abort.set()
                return
            except BaseException as exc:  # noqa: BLE001 - 不把异常文本写进报告
                with lock:
                    map_counters["failure"] += 1
                    v_errors.append({"scope": "round", "query_id": str_qid, "round": n_round,
                                     "status": "failure", "detail": type(exc).__name__})
                b_abort.set()
                return

    n_interval_started = time.monotonic()
    v_threads = [threading.Thread(target=fn_worker, daemon=True)
                 for _ in range(min(n_concurrency, len(v_tasks)))]
    for h_thread in v_threads:
        h_thread.start()
    for h_thread in v_threads:
        h_thread.join()
    n_interval_s = time.monotonic() - n_interval_started

    if b_include_export and not b_abort.is_set():
        for str_qid in v_query_ids:
            v_base = map_baselines[str_qid]
            for str_format in (("csv", "json") if str_export_mode == "both" else (str_export_mode,)):
                try:
                    by_body, map_headers = fn_export(str_qid, str_format)
                    v_export_facts.append(check_export(
                        str_format, by_body, map_headers, str_qid,
                        v_base.n_watermark, v_base.str_report_sha256, v_base.map_counts))
                except BenchmarkError as exc:
                    v_export_facts.append(ExportFacts(str_format, False, exc.str_code))

    return _build_report(
        v_query_ids, n_concurrency, n_rounds, n_limit, str_export_mode,
        v_samples_s, v_errors, map_counters, v_export_facts, map_baselines,
        v_success_rounds, n_attempted, n_interval_s, b_include_export,
        n_client_threads=min(n_concurrency, max(1, len(v_tasks))),
    )


def _build_report(
    v_query_ids: list,
    n_concurrency: int,
    n_rounds: int,
    n_limit: int,
    str_export_mode: str,
    v_samples_s: list,
    v_errors: list,
    map_counters: dict,
    v_export_facts: list,
    map_baselines: dict,
    v_success_rounds: list,
    n_attempted: int,
    n_interval_s: float,
    b_include_export: bool,
    n_client_threads: int = 1,
) -> dict:
    """把本轮采集与错误分类组装成报告；基线失败与正常结束共用同一结构。"""

    v_export_ok = all(js_fact.b_ok for js_fact in v_export_facts)
    b_ok = not v_errors and map_counters["success"] > 0 and v_export_ok
    str_top_status = "export_failed" if (v_export_facts and not v_export_ok) else (_failure_status(v_errors) or "ok")
    return {
        "schema": "lineage-benchmark-report/2",
        "script_version": kScriptVersion,
        "ok": b_ok,
        "status": str_top_status,
        "scope": {
            "mode": "prepared_report_read_capacity",
            "statement": "读取已准备合成固定报告（逐页读取 + 身份/水位/摘要/计数/原序核验）的容量；"
                         "不含查询创建、导入/写入、清理，不代表生产级容量或 SLO。",
            "excludes": ["trace/impact POST", "imports", "purge/backfills/conflicts", "写入"],
            "synthetic_data": "由调用方事先准备；本工具不生成、不修补图数据",
            "watermark_rule": "报告水位取自报告自身，允许历史水位 < 当前登记水位；"
                              "capability.registration_seq 只用于拒绝未来水位",
        },
        "input": {
            "query_count": len(v_query_ids),
            "concurrency": n_concurrency,
            "rounds": n_rounds,
            "limit": n_limit,
            "export_mode": str_export_mode if b_include_export else "off",
            "session_source_env": kEnvSession,
            "project_source_env": kEnvProject,
            "endpoint_loopback_numeric": True,
            "redirects": "rejected",
            "env_proxy": "disabled(trust_env=False)",
        },
        "counts": dict(map_counters),
        "samples": {"count": len(v_samples_s), "unit": "page_read"},
        "latency": compute_latency_summary(v_samples_s),
        "throughput": success_rate(len(v_samples_s), n_interval_s, n_attempted),
        "verified_scale": _reduce_verified_scale(v_success_rounds, map_baselines),
        "exports": [
            {"format": js_fact.str_format, "ok": js_fact.b_ok, "status": js_fact.str_status,
             "byte_sha256": js_fact.str_byte_sha256, "normalized_sha256": js_fact.str_normalized_sha256,
             "bytes": js_fact.n_bytes, "rows": js_fact.n_rows}
            for js_fact in v_export_facts
        ],
        "errors": v_errors[:50],
        "errors_truncated": len(v_errors) > 50,
        "resources": {
            "server_cpu_mem": "unknown", "client_cpu_mem": "unknown",
            "client_threads": n_client_threads,
            "client_connections": "unknown",
            "note": "不采集 CPU/内存/连接数；未知即 unknown，不猜测。",
        },
        "disclaimer": "仅覆盖读取已准备报告的容量；不声称写入、遍历构建耗时或生产级验证。",
    }


def _timed(fn_get_page: Callable) -> tuple:
    """包装取页函数：把每页单调耗时记进**本轮自己的**列表，不直接进全局样本。

    Returns:
        ``(fn_get, v_local_samples)``；只有整轮校验通过后，调用方才把本轮样本并入全局，
        失败或动态 overlay 的轮次不会污染延迟统计。
    """

    v_local: list = []

    def fn_get(str_qid: str, n_limit: int, opt_cursor: Optional[str]) -> Any:
        n_started = time.monotonic()
        try:
            return fn_get_page(str_qid, n_limit, opt_cursor)
        finally:
            v_local.append(time.monotonic() - n_started)

    return fn_get, v_local


def _failure_status(v_errors: list) -> str:
    """失败顶层状态：样本不合格 > 动态 overlay > 其它失败。"""

    v_status = {js_err.get("status") for js_err in v_errors}
    for str_candidate in ("invalid_sample", "dynamic_overlay", "timeout"):
        if str_candidate in v_status:
            return str_candidate
    return "failed" if v_status else ""


def _reduce_verified_scale(v_success_rounds: list, map_baselines: dict) -> dict:
    """已验证范围：去重报告数、最大记录/页数与四类计数上限。"""

    if not map_baselines:
        return {"reports": 0, "query_ids": [], "max_records": None, "max_pages": None, "counts_max": None}
    v_query_ids = list(map_baselines)
    map_counts_max = {
        str_kind: max(v_base.map_counts.get(str_kind, 0) for v_base in map_baselines.values())
        for str_kind in kCountKinds
    }
    return {
        "reports": len(v_query_ids),
        "query_ids": v_query_ids,
        "max_records": max(sum(v_base.map_counts.values()) for v_base in map_baselines.values()),
        "max_pages": max(v_run.n_pages for _q, v_run in v_success_rounds) if v_success_rounds else None,
        "counts_max": map_counts_max,
    }


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def build_arg_parser() -> argparse.ArgumentParser:
    """参数面全部有界；会话与项目只从环境读，endpoint 也可从环境读。"""

    parser = argparse.ArgumentParser(
        description="血缘固定报告（已准备合成数据）只读容量基准；不写业务、不启动集群。",
        epilog=f"endpoint 也可用 {kEnvEndpoint}；会话/项目分别取 {kEnvSession}/{kEnvProject}。",
    )
    parser.add_argument("--endpoint", default=None, help=f"数字回环 http(s) 入口（默认取 {kEnvEndpoint}）")
    parser.add_argument("--query-ids", required=True, help="逗号分隔的 32 位小写十六进制 query_id")
    parser.add_argument("--concurrency", type=int, default=4, help=f"并发（1..{kMaxConcurrency}）")
    parser.add_argument("--rounds", type=int, default=1, help=f"计时轮次（1..{kMaxRounds}）")
    parser.add_argument("--limit", type=int, default=50, help=f"每页总记录数（{kPageLimitMin}..{kPageLimitMax}）")
    parser.add_argument("--export", choices=("off", "csv", "json", "both"), default="off",
                        help="可选导出核验（默认 off）")
    parser.add_argument("--output", default="-", help="JSON 报告输出路径（默认 stdout）")
    parser.add_argument("--read-timeout", type=float, default=kDefaultReadTimeout, help="读超时秒")
    return parser


def main(argv: Optional[list] = None) -> int:
    """CLI：0 成功；1 校验/传输/导出失败；2 输入或入口被拒。

    Note:
        报告只含摘要与计数；会话值不进 argv、不进 stdout。
    """

    args = build_arg_parser().parse_args(argv)
    try:
        opt_session, opt_project, str_env_endpoint = read_env_inputs()
        str_endpoint = validate_endpoint(args.endpoint or str_env_endpoint)
        v_query_ids = parse_query_ids(args.query_ids)
        n_concurrency = parse_bounded_int("concurrency", "invalid_concurrency",
                                          args.concurrency, 1, kMaxConcurrency)
        n_rounds = parse_bounded_int("rounds", "invalid_rounds", args.rounds, 1, kMaxRounds)
        n_limit = parse_bounded_int("limit", "invalid_limit", args.limit, kPageLimitMin, kPageLimitMax)
        d_timeout = float(args.read_timeout)
        if not (0.0 < d_timeout <= kMaxReadTimeout):
            raise BenchmarkError("invalid_timeout", f"read-timeout 必须在 (0, {kMaxReadTimeout:g}]")
        if not opt_session and not opt_project:
            raise BenchmarkError("missing_session", f"需要 {kEnvSession} 或 {kEnvProject}")
    except BenchmarkError as exc:
        sys.stderr.write(f"{kScriptVersion}: {exc.str_code}: {exc.str_message}\n")
        return 2

    source = LoopbackPageSource(str_endpoint, opt_session, opt_project, d_timeout)
    try:
        opt_seq = source.capability_watermark()
        js_report = run_benchmark(
            source.get_page, source.export if args.export != "off" else None,
            v_query_ids, n_concurrency, n_rounds, n_limit, args.export,
            opt_project=opt_project, opt_capability_seq=opt_seq,
        )
    except BenchmarkError as exc:
        sys.stderr.write(f"{kScriptVersion}: {exc.str_code}: {exc.str_message}\n")
        return 1
    finally:
        source.close()

    # 基线阶段失败在 run_benchmark 里折算成失败报告；CLI 保持既有语义：只报本地分类、
    # 不把失败样本写成容量报告，退出码 1。
    v_baseline_errors = [js_err for js_err in js_report.get("errors", [])
                         if js_err.get("scope") == "baseline"]
    if v_baseline_errors:
        js_first = v_baseline_errors[0]
        sys.stderr.write(f"{kScriptVersion}: {js_first.get('detail', 'baseline_failure')}: "
                         f"基线校验失败，未产生容量样本\n")
        return 1

    by_text = json.dumps(js_report, ensure_ascii=False, indent=2, sort_keys=True).encode("utf-8")
    if args.output == "-":
        sys.stdout.write(by_text.decode("utf-8") + "\n")
    else:
        Path(args.output).write_bytes(by_text)
    return 0 if js_report.get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main())
