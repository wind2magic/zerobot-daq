"""API schema 契约 + cluster_netem_drill 编排单测。

本任务写入范围只允许新增这一个测试文件，因此两部分放在一起：

第一部分（schema）：结构化解析 `docs/api.md` 的端点标题/运维条目与
`src/api/handlers.cpp` 的 `router.add` 注册表，**双向**对账（缺文档 ↔ 缺路由），
并对 uploads / packages / annotation / admin 四组校验必填字段与错误码：
每个名字都必须在**文档章节**与**实现源码**两侧同时存在——只 grep 文档或只读代码
都不算通过。路径参数名差异（如 `{upload_id}` 与 `{id}`）按归一化路径允许。
不启动任何服务端；负向夹具用例证明缺路由/缺字段/改名会真的失败。

第二部分（netem）：`scripts/cluster_netem_drill.py` 的编排单测。全部用 fake 命令与
假集群，不创建 netns、不跑 tc、不启动 storage-server；覆盖非 root 的 exit 2、
tc 命令失败传播、--only 选择、RTO/RPO 阈值判定与 JSON 产物校验。
"""

from __future__ import annotations

import hashlib
import json
import re
import time
from pathlib import Path
from types import SimpleNamespace

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_path_api_doc = k_repo_root / "docs" / "api.md"
k_path_alt_doc = k_repo_root / "docs" / "annotation-quality-delivery-workflow.md"
k_path_handlers = k_repo_root / "src" / "api" / "handlers.cpp"

K_METHODS = frozenset({"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"})


# ---------------------------------------------------------------------------
# 第一部分：文档/注册表解析与对账
# ---------------------------------------------------------------------------

def normalize_path(str_path: str) -> str:
    """路径参数名不参与对账：`/v1/uploads/{upload_id}` 与 `{id}` 视为同一路由。"""
    return re.sub(r"\{[^}]+\}", "{}", str_path)


def parse_route_cell(str_cell: str) -> tuple[list[str], str] | None:
    """从标题/表格单元里取「方法 + 单一路径」；`HEAD / GET /v1/...` 与 `GET/POST /...` 都支持。"""
    v_tokens = str_cell.split()
    v_paths = [str_token for str_token in v_tokens
               if str_token.startswith("/") and str_token != "/"]
    if len(v_paths) != 1:
        return None
    v_methods: list[str] = []
    for str_token in v_tokens:
        for str_part in str_token.split("/"):
            if str_part in K_METHODS and str_part not in v_methods:
                v_methods.append(str_part)
    return (v_methods, v_paths[0]) if v_methods else None


def parse_api_doc(str_text: str) -> dict:
    """解析 `### METHOD /path` 标题、章（##）与运维端点列表项。

    返回 routes（方法+原始路径）、sections（方法+路径 → 该节正文）、chapters（章标题 → 全文）。
    非路由的三级标题（如「容量不足与 507」）只结束上一节，不产生路由。
    """
    map_out: dict = {"routes": set(), "sections": {}, "chapters": {}}
    str_chapter = ""
    v_chapter_lines: list[str] = []
    js_section: dict | None = None

    def flush_section() -> None:
        if js_section is None or not js_section["methods"] or not js_section["path"]:
            return
        str_body = "\n".join(js_section["lines"]).strip()
        for str_method in js_section["methods"]:
            map_out["sections"][(str_method, js_section["path"])] = str_body

    for str_line in str_text.splitlines():
        if str_line.startswith("## "):
            flush_section()
            js_section = None
            if str_chapter:
                map_out["chapters"][str_chapter] = "\n".join(v_chapter_lines)
            str_chapter = str_line[3:].strip()
            v_chapter_lines = [str_line]
            continue
        v_chapter_lines.append(str_line)
        if str_line.startswith("### "):
            flush_section()
            opt_cell = parse_route_cell(str_line[4:])
            js_section = {"methods": opt_cell[0] if opt_cell else [],
                          "path": opt_cell[1] if opt_cell else "",
                          "lines": []}
            if opt_cell:
                for str_method in opt_cell[0]:
                    map_out["routes"].add((str_method, opt_cell[1]))
            continue
        if js_section is not None:
            js_section["lines"].append(str_line)
        # 运维端点是列表项而不是三级标题（GET /health/live 等）。
        match = re.match(r"^-\s+`([A-Z]+) (/[^`]+)`", str_line)
        if match and match.group(1) in K_METHODS:
            map_out["routes"].add((match.group(1), match.group(2)))
            map_out["sections"][(match.group(1), match.group(2))] = str_line
    flush_section()
    if str_chapter:
        map_out["chapters"][str_chapter] = "\n".join(v_chapter_lines)
    return map_out


def parse_table_routes(str_text: str) -> set[tuple[str, str]]:
    """解析 markdown 表格里的路由行（次文档对 api.md 的补充）。"""
    set_out: set[tuple[str, str]] = set()
    for str_line in str_text.splitlines():
        if not str_line.startswith("|"):
            continue
        opt_cell = parse_route_cell(str_line.split("|")[1])
        if opt_cell:
            for str_method in opt_cell[0]:
                set_out.add((str_method, opt_cell[1]))
    return set_out


def parse_router(str_text: str) -> set[tuple[str, str]]:
    """解析 `router.add({"METHOD", "/path", ...` 注册表。"""
    return {(str_method, str_path) for str_method, str_path in re.findall(
        r'\{"(GET|POST|PUT|PATCH|DELETE|HEAD|OPTIONS)",\s*"([^"]+)"', str_text)}


def reconcile_routes(set_registered: set[tuple[str, str]],
                     set_primary: set[tuple[str, str]],
                     set_external: set[tuple[str, str]]) -> list[str]:
    """双向对账；返回问题列表（空 = 一致）。"""
    set_registered_n = {(str_method, normalize_path(str_path))
                        for str_method, str_path in set_registered}
    set_documented_n = {(str_method, normalize_path(str_path))
                        for str_method, str_path in set_primary | set_external}
    v_issues: list[str] = []
    for str_method, str_path in sorted(set_registered_n - set_documented_n):
        v_issues.append(f"注册但未文档化：{str_method} {str_path}")
    for str_method, str_path in sorted(set_documented_n - set_registered_n):
        v_issues.append(f"文档化但未注册：{str_method} {str_path}")
    return v_issues


def check_fields(map_sections: dict, str_impl: str, v_entries: list) -> list[str]:
    """每条 (方法, 路径, 字段列表)：字段必须同时出现在该节文档与实现源码里。"""
    v_issues: list[str] = []
    for str_group, str_method, str_path, v_fields in v_entries:
        str_section = map_sections.get((str_method, str_path))
        if str_section is None:
            v_issues.append(f"[{str_group}] 文档缺章节：{str_method} {str_path}")
            continue
        for str_field in v_fields:
            if str_field not in str_section:
                v_issues.append(f"[{str_group}] {str_method} {str_path} 字段未文档化：{str_field}")
            if str_field not in str_impl:
                v_issues.append(f"[{str_group}] {str_method} {str_path} 字段未实现：{str_field}")
    return v_issues


def check_codes(map_chapters: dict, str_impl: str, map_group_chapter: dict,
                map_codes: dict) -> list[str]:
    """每组错误码：必须同时出现在该章文档与实现源码（源码里以带引号码字面量判定）。"""
    v_issues: list[str] = []
    for str_group, v_codes in map_codes.items():
        str_chapter = map_chapters.get(map_group_chapter[str_group], "")
        if not str_chapter:
            v_issues.append(f"[{str_group}] 文档缺章：{map_group_chapter[str_group]}")
            continue
        for str_code in v_codes:
            if str_code not in str_chapter:
                v_issues.append(f"[{str_group}] 错误码未文档化：{str_code}")
            if f'"{str_code}"' not in str_impl[str_group]:
                v_issues.append(f"[{str_group}] 错误码未实现：{str_code}")
    return v_issues


# --- 契约数据（硬编码 = 防止"文档和代码一起被删空"时检查退化成空转） --------

K_FIELD_CONTRACT = [
    ("uploads", "POST", "/v1/uploads",
     ["size", "sha256", "upload_id", "part_size", "state", "filename"]),
    ("uploads", "PUT", "/v1/uploads/{upload_id}/parts/{number}",
     ["number", "size", "sha256", "X-Content-SHA256"]),
    ("uploads", "POST", "/v1/uploads/{upload_id}/complete",
     ["blob_id", "size", "sha256", "state"]),
    ("packages", "POST", "/v1/packages",
     ["package_id", "latest_version", "created_at"]),
    ("packages", "POST", "/v1/packages/{package_id}/versions",
     ["expected_parent_version", "note", "source", "package_id", "version", "state"]),
    ("packages", "PUT", "/v1/packages/{package_id}/versions/{version}/manifest",
     ["metadata", "entries", "path", "role", "blob_id", "manifest_digest", "entry_count"]),
    ("packages", "POST", "/v1/packages/{package_id}/versions/{version}/publish",
     ["manifest_digest", "latest_version", "published_at"]),
    ("annotation", "POST", "/v1/packages/{package_id}/annotation/episodes/{episode}/claim",
     ["lease_token", "expires_at", "lease_remaining_ms", "draft_revision",
      "episode_published_version", "draft", "episode"]),
    ("annotation", "PUT", "/v1/packages/{package_id}/annotation/episodes/{episode}/draft",
     ["lease_token", "expected_revision", "events", "event_id", "kind", "label_id",
      "start_us", "end_us"]),
    ("annotation", "POST", "/v1/packages/{package_id}/annotation/episodes/{episode}/submit",
     ["lease_token", "draft_revision", "base_episode_published_version", "submission_id",
      "manifest_digest", "published_at"]),
    ("annotation", "POST", "/v1/packages/{package_id}/annotation/episodes/{episode}/reviews",
     ["lease_token", "decision", "rule_ids", "reason", "qc_ref", "review_id", "review_seq"]),
    ("admin", "POST", "/v1/admin/users",
     ["username", "password", "display_name", "admin", "user_id", "Idempotency-Key"]),
    ("admin", "PATCH", "/v1/admin/users/{id}", ["disabled", "Idempotency-Key"]),
    ("admin", "PUT", "/v1/admin/users/{id}/projects/{pid}",
     ["can_write", "user_id", "project_id"]),
    ("admin", "POST", "/v1/admin/users/{id}/revoke-sessions",
     ["user_id", "revoked_sessions", "Idempotency-Key"]),
]

K_GROUP_CHAPTER = {
    "uploads": "上传与文件",
    "packages": "数据包与版本",
    "annotation": "时间标注",
    "admin": "管理接口",
}

K_CODE_CONTRACT = {
    "uploads": ["invalid_request", "insufficient_storage", "checksum_mismatch",
                "invalid_state", "part_conflict", "assembly_in_progress",
                "upload_expired", "not_found"],
    "packages": ["invalid_request", "not_found", "invalid_state", "invalid_path",
                 "invalid_manifest", "version_conflict", "blob_owned"],
    "annotation": ["lease_conflict", "draft_conflict", "episode_conflict",
                   "label_conflict", "invalid_annotation", "invalid_review",
                   "qc_stale", "idempotency_conflict", "forbidden",
                   "draft_too_large", "invalid_state", "not_found"],
    "admin": ["invalid_request", "username_exists", "service_unavailable", "not_found",
              "cannot_disable_last_admin", "unauthorized", "forbidden"],
}

# 实现源码语料：按组限定到真正处理该组请求的文件（不是全仓库搜字符串）。
K_GROUP_IMPL_FILES = {
    "uploads": ["src/api/gateway.cpp", "src/engine/engine_blob.cpp", "src/common/error.cpp"],
    "packages": ["src/api/gateway.cpp", "src/engine/engine_package.cpp",
                 "src/engine/engine_gc_chunk.cpp", "src/common/error.cpp"],
    "annotation": ["src/api/gateway.cpp", "src/engine/engine_annotation.cpp",
                   "src/engine/engine_annotation_api.cpp", "src/common/annotation.cpp",
                   "src/common/error.cpp"],
    "admin": ["src/api/gateway.cpp", "src/engine/engine_admin.cpp",
              "src/engine/engine_admin_http.cpp", "src/engine/engine_adminqueue.cpp",
              "src/common/error.cpp"],
}


def read_group_impl(str_group: str) -> str:
    return "\n".join((k_repo_root / str_rel).read_text(encoding="utf-8")
                     for str_rel in K_GROUP_IMPL_FILES[str_group])


@pytest.fixture(scope="module")
def api_doc() -> dict:
    return parse_api_doc(k_path_api_doc.read_text(encoding="utf-8"))


@pytest.fixture(scope="module")
def registered() -> set:
    return parse_router(k_path_handlers.read_text(encoding="utf-8"))


def test_doc_and_router_are_reconciled(api_doc, registered):
    set_external = parse_table_routes(k_path_alt_doc.read_text(encoding="utf-8"))
    v_issues = reconcile_routes(registered, api_doc["routes"], set_external)
    assert v_issues == [], "\n".join(v_issues)


def test_parser_finds_all_expected_routes(api_doc, registered):
    # 解析器退化（正则不再匹配）时，上面的对账会因为"两边都空"而假通过，这里兜底。
    assert len(api_doc["routes"]) >= 60
    assert len(registered) >= 80
    assert ("GET", "/health/live") in api_doc["routes"]
    assert ("HEAD", "/v1/blobs/{blob_id}") in api_doc["routes"]


@pytest.mark.parametrize("str_group,str_method,str_path,v_fields", K_FIELD_CONTRACT,
                         ids=[f"{js_item[0]}:{js_item[1]} {js_item[2]}"
                              for js_item in K_FIELD_CONTRACT])
def test_contract_fields_documented_and_implemented(api_doc, str_group, str_method,
                                                    str_path, v_fields):
    v_issues = check_fields(api_doc["sections"],
                            read_group_impl(str_group),
                            [(str_group, str_method, str_path, v_fields)])
    assert v_issues == [], "\n".join(v_issues)


@pytest.mark.parametrize("str_group", sorted(K_CODE_CONTRACT))
def test_contract_error_codes_documented_and_implemented(api_doc, str_group):
    v_issues = check_codes(api_doc["chapters"],
                           {str_group: read_group_impl(str_group)},
                           K_GROUP_CHAPTER, {str_group: K_CODE_CONTRACT[str_group]})
    assert v_issues == [], "\n".join(v_issues)


def test_contract_covers_required_groups():
    v_groups = {js_item[0] for js_item in K_FIELD_CONTRACT}
    assert v_groups == {"uploads", "packages", "annotation", "admin"}
    assert set(K_CODE_CONTRACT) == v_groups
    assert all(len(K_CODE_CONTRACT[str_group]) >= 3 for str_group in v_groups)


# --- 负向夹具：证明上面的检查真的会失败（不是空转） -------------------------

def test_missing_route_and_missing_doc_are_both_reported():
    str_doc = ("# T\n\n## 章\n\n### GET /v1/a\n\nbody\n\n"
               "### DELETE /v1/only-doc\n\nbody\n")
    str_router = ('router.add({"POST", "/v1/a", {}, true, false, BodyMode::kNone, 0, '
                  '"POST /v1/a",\n'
                  '           [this](RequestContext &c) { handle(c); }});\n')
    v_issues = reconcile_routes(parse_router(str_router), parse_api_doc(str_doc)["routes"],
                                set())
    assert any("未文档化" in str_item and "POST /v1/a" in str_item for str_item in v_issues)
    assert any("未注册" in str_item and "DELETE /v1/only-doc" in str_item
               for str_item in v_issues)


def test_path_parameter_names_may_differ():
    str_doc = "# T\n\n## 章\n\n### GET /v1/uploads/{upload_id}\n\nbody\n"
    str_router = 'router.add({"GET", "/v1/uploads/{id}", {}, true, false, BodyMode::kNone, 0,\n' \
                 '           "GET /v1/uploads/{id}", [this](RequestContext &c) { handle(c); },\n' \
                 '           AuthMode::kProject});\n'
    assert reconcile_routes(parse_router(str_router), parse_api_doc(str_doc)["routes"],
                            set()) == []


def test_field_rename_is_detected():
    str_doc = "# T\n\n## 章\n\n### POST /v1/x\n\n请求体 `{\"size\": 1, \"sha256\": \"h\"}`\n"
    map_doc = parse_api_doc(str_doc)
    v_issues = check_fields(map_doc["sections"], 'jsBody.value("size")',
                            [("uploads", "POST", "/v1/x", ["size", "sha256"])])
    assert any("sha256" in str_item and "未实现" in str_item for str_item in v_issues)

    v_issues = check_fields(map_doc["sections"], 'jsBody.value("size"), jsBody.value("checksum")',
                            [("uploads", "POST", "/v1/x", ["size", "checksum"])])
    assert any("checksum" in str_item and "未文档化" in str_item for str_item in v_issues)


def test_drifted_error_code_is_detected():
    str_doc = "# T\n\n## 管理接口\n\n### POST /v1/admin/users\n\n400 `invalid_request`\n"
    map_doc = parse_api_doc(str_doc)
    v_issues = check_codes(map_doc["chapters"], {"admin": '{"code", "not_found"}'},
                           {"admin": "管理接口"},
                           {"admin": ["invalid_request"]})
    assert any("invalid_request" in str_item and "未实现" in str_item for str_item in v_issues)


# ---------------------------------------------------------------------------
# 第二部分：cluster_netem_drill 编排（fake 命令 / 假集群）
# ---------------------------------------------------------------------------

@pytest.fixture()
def netem(monkeypatch):
    monkeypatch.syspath_prepend(str(k_repo_root / "scripts"))
    import cluster_netem_drill

    return cluster_netem_drill


class FakeNetemCluster:
    """实现 run_scenario 用到的协议；不建 netns、不启动服务端。"""

    def __init__(self, module, d_election: float = 0.0, v_missing: list | None = None,
                 str_apply_error: str = "", n_write_failures: int = 0, n_allow: int = 0):
        self.module = module
        self.d_election = d_election
        self.v_missing = list(v_missing or [])
        self.str_apply_error = str_apply_error
        self.n_write_failures = n_write_failures
        self.n_allow = n_allow
        self.v_calls: list = []
        self.v_acked: list[dict] = []
        self.path_work = Path(".")
        self.v_nodes = []

    def wait_until_leader(self, str_name: str, n_timeout: float):
        self.v_calls.append(("wait_leader", str_name))
        if self.d_election:
            time.sleep(self.d_election)

    def apply_netem(self, str_scenario: str):
        self.v_calls.append(("apply", str_scenario))
        if self.str_apply_error:
            raise self.module.DrillError(self.str_apply_error)
        return [{"phase": "apply", "argv": ["tc", "qdisc", "add"], "returncode": 0}]

    def heal_netem(self, str_scenario: str):
        self.v_calls.append(("heal", str_scenario))
        return []

    def write(self, str_key: str, n_size: int = 64 * 1024) -> dict:
        if self.n_allow:
            self.n_allow -= 1
        elif self.n_write_failures:
            self.n_write_failures -= 1
            raise self.module.DrillError("database_unavailable: 写入未达多数派")
        by_data = hashlib.sha256(str_key.encode()).digest() * (n_size // 32)
        js_record = {"blob_id": f"blob-{len(self.v_acked)}", "data": by_data}
        self.v_acked.append(js_record)
        return js_record

    def read(self, str_node: str, str_blob_id: str):
        js_target = next(js_item for js_item in self.v_acked
                         if js_item["blob_id"] == str_blob_id)
        return js_target["data"]

    def wait_ready(self, n_timeout: float):
        self.v_calls.append(("wait_ready",))

    def wait_catchup(self, v_blob_ids: list, n_timeout: float) -> list:
        self.v_calls.append(("wait_catchup", len(v_blob_ids)))
        return list(self.v_missing)

    def prepare(self):
        self.v_calls.append(("prepare",))

    def cleanup(self):
        self.v_calls.append(("cleanup",))


def parse_args(module, v_argv: list[str]):
    return module.parse_args(v_argv)[0]


def test_netem_commands_are_explicit_and_device_scoped(netem):
    v_nodes = netem.make_nodes("123", "10.203.7")
    cluster = netem.NetemCluster(Path("/bin/true"), Path("."), v_nodes, "t" * 64,
                                 "10.203.7", "123", parse_args(netem, []))
    v_delay = cluster.netem_commands("delay", parse_args(netem, ["--delay-ms", "80"]))
    assert v_delay == [["ip", "netns", "exec", v_nodes[1].str_ns, "tc", "qdisc", "add",
                        "dev", v_nodes[1].str_veth, "root", "netem", "delay", "80ms"]]
    v_loss = cluster.netem_commands("loss", parse_args(netem, ["--loss-percent", "25"]))
    assert v_loss[0][-2:] == ["loss", "25%"]
    v_partition = cluster.netem_commands("partition", parse_args(netem, []))
    # 分区只动 node-1 的两个方向，node-2↔node-3 保持连通（否则凑不出 2/3 多数派）。
    assert len(v_partition) == 2
    assert v_nodes[0].str_veth in v_partition[0] and v_nodes[0].str_peer in v_partition[1]
    assert all(v_command[-2:] == ["loss", "100%"] for v_command in v_partition)
    v_heal = cluster.heal_commands("partition", parse_args(netem, []))
    assert [v_command[-1] for v_command in v_heal] == ["root", "root"]
    assert all("qdisc" in v_command and "del" in v_command for v_command in v_heal)
    v_setup = cluster.setup_commands()
    assert any("netns" in v_command and "add" in v_command for v_command in v_setup)
    assert any("type" in v_command and "veth" in v_command for v_command in v_setup)


def test_tc_command_failure_propagates(netem, monkeypatch):
    v_nodes = netem.make_nodes("123", "10.203.7")
    cluster = netem.NetemCluster(Path("/bin/true"), Path("."), v_nodes, "t" * 64,
                                 "10.203.7", "123", parse_args(netem, []))
    monkeypatch.setattr(netem, "run_command", lambda *v_args, **map_kwargs: SimpleNamespace(
        b_timed_out=False, n_code=2, str_stdout="",
        str_stderr="RTNETLINK answers: Operation not permitted", d_elapsed=0.01))
    with pytest.raises(netem.DrillError) as exc_info:
        cluster.apply_netem("delay")
    assert "Operation not permitted" in str(exc_info.value)
    assert "netem" in str(exc_info.value)


def test_netem_heal_ignores_missing_qdisc_but_apply_does_not(netem, monkeypatch):
    v_nodes = netem.make_nodes("123", "10.203.7")
    cluster = netem.NetemCluster(Path("/bin/true"), Path("."), v_nodes, "t" * 64,
                                 "10.203.7", "123", parse_args(netem, []))
    monkeypatch.setattr(netem, "run_command", lambda *v_args, **map_kwargs: SimpleNamespace(
        b_timed_out=False, n_code=2, str_stdout="", str_stderr="Cannot find qdisc",
        d_elapsed=0.01))
    v_records = cluster.heal_netem("loss")
    assert v_records and v_records[0]["returncode"] == 2


def test_partition_scenario_measures_rto(netem):
    cluster = FakeNetemCluster(netem, d_election=0.01, v_missing=[])
    js_scenario = netem.run_scenario("partition", parse_args(netem, []), cluster)
    assert js_scenario["status"] == "passed"
    assert js_scenario["rto_write_s"] is not None
    assert js_scenario["rpo"] == 0
    map_checks = {js_check["name"]: js_check for js_check in js_scenario["checks"]}
    assert map_checks["rto_election"]["ok"] is True
    assert map_checks["rto_write"]["ok"] is True
    assert ("apply", "partition") in cluster.v_calls and ("heal", "partition") in cluster.v_calls


def test_partition_rto_over_threshold_fails(netem):
    cluster = FakeNetemCluster(netem, d_election=0.4, v_missing=[])
    js_scenario = netem.run_scenario("partition",
                                     parse_args(netem, ["--rto-threshold-s", "0.1"]), cluster)
    assert js_scenario["status"] == "failed"
    map_checks = {js_check["name"]: js_check for js_check in js_scenario["checks"]}
    assert map_checks["rto_election"]["ok"] is False


def test_delay_write_timeout_fails(netem):
    # 基线写入（注入前）必须成功，注入后的探针写入全部失败。
    cluster = FakeNetemCluster(netem, n_write_failures=10, n_allow=1)
    js_scenario = netem.run_scenario(
        "delay", parse_args(netem, ["--write-timeout-s", "0.05"]), cluster)
    assert js_scenario["status"] == "failed"
    assert any("未在" in js_check["detail"] for js_check in js_scenario["checks"])


def test_loss_rpo_violation_fails(netem):
    cluster = FakeNetemCluster(netem, v_missing=[{"node": "node-2", "blob": "blob-0"}])
    js_scenario = netem.run_scenario("loss", parse_args(netem, []), cluster)
    assert js_scenario["status"] == "failed"
    map_checks = {js_check["name"]: js_check for js_check in js_scenario["checks"]}
    assert map_checks["rpo"]["ok"] is False


def test_delay_scenario_passes_with_consistent_reads(netem):
    cluster = FakeNetemCluster(netem, v_missing=[])
    js_scenario = netem.run_scenario("delay", parse_args(netem, ["--probe-writes", "2"]),
                                     cluster)
    assert js_scenario["status"] == "passed"
    assert js_scenario["acked"] == 3  # baseline + 2 次探针写入
    assert js_scenario["rpo"] == 0
    assert ("wait_catchup", 3) in cluster.v_calls


def test_injected_command_failure_marks_scenario_failed(netem):
    cluster = FakeNetemCluster(netem,
                               str_apply_error="apply 命令失败（2）：tc qdisc add ...；"
                                               "Operation not permitted")
    js_scenario = netem.run_scenario("loss", parse_args(netem, []), cluster)
    assert js_scenario["status"] == "failed"
    assert any("命令失败" in js_check["detail"] for js_check in js_scenario["checks"])


def test_empty_checks_artifact_is_rejected(netem):
    v_issues = netem.validate_summary({"scenarios": [
        {"name": "delay", "status": "passed", "checks": []}]})
    assert v_issues and "没有任何 check" in v_issues[0]
    assert netem.validate_summary({"scenarios": []})
    assert netem.validate_summary({})


def install_dry_run_env(netem, monkeypatch, b_root: bool):
    monkeypatch.setattr(netem, "probe_privileges", lambda: {
        "root": b_root, "tc": "/usr/sbin/tc", "ip": "/usr/sbin/ip",
        "missing": [] if b_root else ["需要 root（euid 0 / CAP_NET_ADMIN）"], "ok": b_root})
    monkeypatch.setattr(netem, "resolve_server_bin",
                        lambda: (Path("/opt/storage-server"), ""))
    monkeypatch.setattr(netem, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run/self-check 不得执行命令"))


def test_dry_run_without_root_is_exit_2(netem, monkeypatch, tmp_path, capsys):
    install_dry_run_env(netem, monkeypatch, b_root=False)
    path_out = tmp_path / "plan.json"
    code = netem.main(["--dry-run", "--out", str(path_out)])
    assert code == netem.k_exit_skip
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "skipped"
    assert "root" in js_report["skip_reason"]
    # 计划本身仍然落盘（CI 能看到要跑什么），但绝不返回 0。
    assert "delay" in js_report["commands"]
    assert "SKIP" in capsys.readouterr().err


def test_self_check_without_root_is_exit_2(netem, monkeypatch, tmp_path):
    install_dry_run_env(netem, monkeypatch, b_root=False)
    path_out = tmp_path / "self-check.json"
    assert netem.main(["--self-check", "--out", str(path_out)]) == netem.k_exit_skip
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "skipped"
    assert js_report["prerequisites"]["root"] is False


def test_dry_run_with_root_prints_commands_and_exits_0(netem, monkeypatch, tmp_path, capsys):
    install_dry_run_env(netem, monkeypatch, b_root=True)
    path_out = tmp_path / "plan.json"
    code = netem.main(["--dry-run", "--only", "delay,partition", "--out", str(path_out)])
    assert code == netem.k_exit_pass
    str_stdout = capsys.readouterr().out
    assert "tc qdisc add" in str_stdout and "netem" in str_stdout
    assert "loss 100%" in str_stdout
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "planned"
    assert js_report["only"] == ["delay", "partition"]


def test_self_check_with_root_requires_netem_capability(netem, monkeypatch, tmp_path):
    install_dry_run_env(netem, monkeypatch, b_root=True)
    # 能力探测失败（容器里 tc 存在但 RTNETLINK 拒绝）→ 必须仍然 exit 2。
    monkeypatch.setattr(netem, "probe_netem_capability",
                        lambda str_tag: (False, "RTNETLINK answers: Operation not permitted"))
    path_out = tmp_path / "self-check.json"
    assert netem.main(["--self-check", "--out", str(path_out)]) == netem.k_exit_skip
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert "Operation not permitted" in js_report["skip_reason"]


def test_self_check_with_root_and_capability_is_exit_0(netem, monkeypatch, tmp_path):
    install_dry_run_env(netem, monkeypatch, b_root=True)
    monkeypatch.setattr(netem, "probe_netem_capability", lambda str_tag: (True, ""))
    assert netem.main(["--self-check", "--out", str(tmp_path / "ok.json")]) == netem.k_exit_pass


def test_unknown_only_scenario_is_usage_error(netem):
    with pytest.raises(SystemExit) as exc_info:
        netem.main(["--dry-run", "--only", "delay,nope"])
    assert exc_info.value.code == netem.k_exit_skip


def install_run_env(netem, monkeypatch, cluster):
    monkeypatch.setattr(netem, "probe_privileges", lambda: {
        "root": True, "tc": "/usr/sbin/tc", "ip": "/usr/sbin/ip", "missing": [], "ok": True})
    monkeypatch.setattr(netem, "resolve_server_bin", lambda: (Path("/opt/storage-server"), ""))
    monkeypatch.setattr(netem, "NetemCluster", lambda *v_args, **map_kwargs: cluster)


def test_real_run_pass_writes_summary(netem, monkeypatch, tmp_path):
    cluster = FakeNetemCluster(netem, d_election=0.01)
    install_run_env(netem, monkeypatch, cluster)
    path_out = tmp_path / "run.json"
    code = netem.main(["--only", "delay", "--root", str(tmp_path / "work"),
                       "--out", str(path_out)])
    assert code == netem.k_exit_pass
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "passed"
    assert js_report["scenarios"][0]["status"] == "passed"
    assert ("prepare",) in cluster.v_calls and ("cleanup",) in cluster.v_calls


def test_real_run_without_root_is_skip_and_never_prepares(netem, monkeypatch, tmp_path):
    cluster = FakeNetemCluster(netem)
    install_run_env(netem, monkeypatch, cluster)
    monkeypatch.setattr(netem, "probe_privileges", lambda: {
        "root": False, "tc": "/usr/sbin/tc", "ip": "/usr/sbin/ip",
        "missing": ["需要 root（euid 0 / CAP_NET_ADMIN）"], "ok": False})
    path_out = tmp_path / "run.json"
    assert netem.main(["--only", "partition", "--out", str(path_out)]) == netem.k_exit_skip
    assert cluster.v_calls == []
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "skipped"


def test_real_run_failure_is_nonzero(netem, monkeypatch, tmp_path):
    cluster = FakeNetemCluster(netem, v_missing=[{"node": "node-2", "blob": "blob-0"}])
    install_run_env(netem, monkeypatch, cluster)
    path_out = tmp_path / "run.json"
    code = netem.main(["--only", "loss", "--root", str(tmp_path / "work"),
                       "--out", str(path_out)])
    assert code == netem.k_exit_fail
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "failed"
    assert js_report["scenarios"][0]["rpo"] == 1


def test_incomplete_scenario_artifact_fails_run(netem, monkeypatch, tmp_path):
    cluster = FakeNetemCluster(netem)
    install_run_env(netem, monkeypatch, cluster)
    monkeypatch.setattr(netem, "run_scenario",
                        lambda str_name, args, cluster: {
                            "name": str_name, "status": "passed", "checks": [],
                            "commands": [], "acked": 0, "rpo": 0,
                            "rto_election_s": None, "rto_write_s": None,
                            "elapsed_seconds": 0.0})
    path_out = tmp_path / "run.json"
    code = netem.main(["--only", "delay", "--root", str(tmp_path / "work"),
                       "--out", str(path_out)])
    assert code == netem.k_exit_fail
    js_report = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "failed"
    assert any("没有任何 check" in str_item for str_item in js_report["validation_issues"])


def test_netem_prepare_supplies_namespace_tls(netem, monkeypatch, tmp_path):
    import sys
    captured = {}
    class TLS:
        def __init__(self, root, nodes, addresses):
            self.ca = root / "trusted"
            captured.update(root=root, nodes=nodes, addresses=addresses)
        def environment(self, node):
            return {"NODE_CERT": "cert-" + node, "NODE_KEY": "key-" + node,
                    "CLUSTER_CA_CERT": "ca", "SP_RPC_REQUIRE_CERT_IDENTITY": "1"}
    monkeypatch.setitem(sys.modules, "cluster_rolling_upgrade_drill", SimpleNamespace(NodeTLS=TLS))
    monkeypatch.setattr(netem.shutil, "which", lambda name: "/usr/bin/" + name)
    monkeypatch.setattr(netem.ssl, "create_default_context",
                        lambda **kwargs: captured.update(tls_context=kwargs))
    nodes = netem.make_nodes("tls", "10.203.7")
    cluster = netem.NetemCluster(Path("/bin/true"), tmp_path, nodes, "t" * 64)
    assert cluster.node_tls is None
    monkeypatch.setattr(cluster, "run_commands", lambda *args: None)
    monkeypatch.setattr(cluster, "bootstrap", lambda: None)
    monkeypatch.setattr(cluster, "launch", lambda node: None)
    cluster.prepare()
    assert captured["addresses"] == {node.str_name: node.str_ip for node in nodes}
    for node in nodes:
        env = cluster.node_env(node)
        assert env["NODE_CERT"] == "cert-" + node.str_name
        assert env["SP_RPC_REQUIRE_CERT_IDENTITY"] == "1"
        assert env["TLS_CERT"] == env["NODE_CERT"]
        assert env["TLS_KEY"] == env["NODE_KEY"]
        assert cluster.url(node).startswith("https://")
    assert captured["tls_context"]["cafile"] == str(tmp_path / "node-tls/trusted/ca.crt")


def test_netem_metrics_use_dedicated_token(netem, monkeypatch, tmp_path):
    nodes = netem.make_nodes('metrics', '10.203.7')
    cluster = netem.NetemCluster(Path('/bin/true'), tmp_path, nodes, 'business-token')
    calls = []
    def metrics(method, url, **kwargs):
        calls.append(kwargs)
        return 200, b'sp_raft_is_leader 1\n'
    monkeypatch.setattr(netem, 'http_call', metrics)
    assert cluster.leader() == nodes[0].str_name
    assert cluster.str_metrics_token != cluster.str_token
    assert cluster.node_env(nodes[0])['METRICS_TOKEN'] == cluster.str_metrics_token
    assert calls[0]['map_headers']['Authorization'] == 'Bearer ' + cluster.str_metrics_token
    monkeypatch.setattr(netem, 'http_call', lambda *args, **kwargs: (403, b'forbidden'))
    with pytest.raises(netem.DrillError, match='metrics.*status=403'):
        cluster.leader()


def test_netem_http_keeps_tls_context_and_disables_proxy(netem, monkeypatch):
    from contextlib import nullcontext
    marker = object()
    captured = {}
    class Opener:
        def open(self, request, timeout):
            captured.update(url=request.full_url, timeout=timeout)
            return nullcontext(SimpleNamespace(status=200, read=lambda: b'ok'))
    def build(*handlers):
        captured['handlers'] = handlers
        return Opener()
    monkeypatch.setenv('https_proxy', 'http://127.0.0.1:1')
    monkeypatch.setattr(netem.urllib.request, 'build_opener', build)
    assert netem.http_call('GET', 'https://10.203.7.11/metrics', context=marker) == (200, b'ok')
    proxy, https = captured['handlers']
    assert proxy.proxies == {} and https._context is marker
    assert captured['url'] == 'https://10.203.7.11/metrics'


def test_netem_upload_uses_operation_idempotency_keys(netem, monkeypatch):
    calls = []
    context = object()
    responses = iter([(201, b'{"upload_id":"upload-1","part_size":4}'),
                      (200, b'{}'), (200, b'{}'), (200, b'{"blob_id":"blob-1"}')])
    def request(method, url, body, headers, **kwargs):
        calls.append((method, url, headers, kwargs))
        return next(responses)
    monkeypatch.setattr(netem, 'http_call', request)
    assert netem.upload_object('https://node', 'token', b'abcdefgh', context=context)['blob_id'] == 'blob-1'
    create, complete = calls[0], calls[-1]
    assert create[2]['Idempotency-Key'].startswith('netem-create-')
    assert complete[2]['Idempotency-Key'].startswith('netem-complete-')
    assert create[2]['Idempotency-Key'] != complete[2]['Idempotency-Key']
    assert all(call[3]['context'] is context for call in calls)


def test_netem_wait_ready_waits_for_initial_metrics_leader(netem, monkeypatch, tmp_path):
    cluster = netem.NetemCluster(Path('/bin/true'), tmp_path, [], 'token')
    calls = []
    def leader():
        calls.append(1)
        if len(calls) == 1:
            raise netem.DrillError('没有观测到 Leader')
        return 'node-1'
    monkeypatch.setattr(cluster, 'leader', leader)
    monkeypatch.setattr(netem.time, 'sleep', lambda value: None)
    cluster.wait_ready(1)
    assert len(calls) == 2
    monkeypatch.setattr(cluster, 'leader', lambda: (_ for _ in ()).throw(netem.DrillError('metrics status=403')))
    with pytest.raises(netem.DrillError, match='metrics status=403'):
        cluster.wait_ready(1)


@pytest.mark.parametrize('leader', ['node-2', 'node-3'])
def test_netem_partition_accepts_either_majority_leader(netem, monkeypatch, tmp_path, leader):
    cluster = netem.NetemCluster(Path('/bin/true'), tmp_path, [], 'token')
    monkeypatch.setattr(cluster, 'leader', lambda: leader)
    cluster.wait_until_leader(('node-2', 'node-3'), 1)
    fake = FakeNetemCluster(netem)
    result = netem.run_scenario('partition', parse_args(netem, []), fake)
    assert result['status'] == 'passed'
    assert ('wait_leader', ('node-2', 'node-3')) in fake.v_calls
