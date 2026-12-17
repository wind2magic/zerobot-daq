"""路由→初判权限声明的文本契约（方案 B）。

网关的写会话初判权限来自路由表声明（handlers.cpp 注册处的 m_strRequiredPermission
末位参数），不再按路径子串猜测。本测试解析注册块，校验每条 /v1/ 写路由都带显式
权限且与家族规则一致：删掉任一声明（回落缺省 data.manage）或配错家族即打红。
只读源码文本，不需要服务端二进制。
"""
from __future__ import annotations

import re
from pathlib import Path

K_FAMILIES = {
    "admin": "管理员族（/v1/admin/* 写路由）",
    "engine": "引擎逐操作判定（/v1/quality/*、/v1/training/*）",
    "data.convert": "转换族（/v1/conversions*）",
    "annotation.edit": "标注写",
    "annotation.lease": "租约续期/释放",
    "quality.review": "审核写",
    "data.manage": "未细分写路由的缺省",
    "data.read": "只读（血缘 GET 与 trace/impact）",
}
K_TABLE = {
    "PUT /v1/annotation-labels": "annotation.edit",
    "POST /v1/packages/{id}/versions/{version}/annotation/prepare": "annotation.edit",
    "POST /v1/packages/{id}/annotation/episodes/{episode}/claim": "annotation.edit",
    "POST /v1/packages/{id}/annotation/episodes/{episode}/claim/renew": "annotation.lease",
    "DELETE /v1/packages/{id}/annotation/episodes/{episode}/claim": "annotation.lease",
    "PUT /v1/packages/{id}/annotation/episodes/{episode}/draft": "annotation.edit",
    "POST /v1/packages/{id}/annotation/episodes/{episode}/submit": "annotation.edit",
    "POST /v1/packages/{id}/annotation/episodes/{episode}/reviews": "quality.review",
}

# 新增只读族显式声明 data.read（主动学习、采集任务）。血缘读路由见 K_LINEAGE。
# 这些 GET 不能按「非血缘 GET 缺省 data.manage」处理，否则声明与实际不一致；
# 其余旧读路由未声明时仍回落引擎缺省 data.manage。
K_DATA_READ = frozenset({
    "GET /v1/active-learning/capability",
    "GET /v1/active-learning/feedback/inspect",
    "GET /v1/active-learning/feedback",
    "GET /v1/active-learning/inventories",
    "GET /v1/active-learning/plans",
    "GET /v1/active-learning/plans/{plan_id}/export",
    "GET /v1/active-learning/plans/{plan_id}",
    "GET /v1/collection-tasks/capability",
    "GET /v1/collection-tasks",
    "GET /v1/collection-tasks/{id}",
    "GET /v1/collection-tasks/{id}/revisions",
    "GET /v1/collection-tasks/{id}/closures/{closure_id}/export",
    "GET /v1/collection-tasks/{id}/observation/export",
    "GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template",
    "GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback",
    "GET /v1/collection-tasks/{id}/assignment-differences",
    "GET /v1/collection-tasks/{id}/orders/{order_id}/revisions",
    "GET /v1/collection-tasks/{id}/handovers",
    "GET /v1/collection-tasks/{id}/returns",
    "GET /v1/collection-tasks/{id}/handovers/{transfer_id}",
    "GET /v1/collection-tasks/{id}/returns/{transfer_id}",
})

# The gateway enforces session type and dynamically resolves whether a task
# requires annotation.edit, quality.review, or a task-scoped Worker credential.
# Admin-only GETs have no extra permission string on top of kAdminSession.
K_AI_ROUTES = {
    "GET /v1/admin/ai/openai-config": None,
    "PUT /v1/admin/ai/openai-config": "admin",
    "POST /v1/admin/ai/openai-models": "admin",
    "GET /v1/admin/features/ai": None,
    "POST /v1/admin/features/ai": "admin",
    "GET /v1/admin/ai-workers": None,
    "POST /v1/admin/ai-workers": "admin",
    "GET /v1/admin/ai-workers/{id}": None,
    "PUT /v1/admin/ai-workers/{id}": "admin",
    "GET /v1/admin/projects/{id}/ai-activation": None,
    "GET /v1/admin/projects/{id}/annotation-labels": None,
    "PUT /v1/admin/projects/{id}/ai-activation": "admin",
    "POST /v1/admin/projects/{id}/ai-activation/disable": "admin",
    "GET /v1/admin/projects/{id}/ai-qc-activation": None,
    "PUT /v1/admin/projects/{id}/ai-qc-activation": "admin",
    "GET /v1/admin/projects/{id}/qc-worker-readiness": None,
    "PUT /v1/admin/projects/{id}/qc-worker-readiness": "admin",
    "POST /v1/quality/worker-heartbeat": "engine",
    "POST /v1/admin/projects/{id}/ai-qc-activation/disable": "admin",
    "POST /v1/admin/projects/{id}/annotation-preview-rebind": "admin",
    "POST /v1/admin/ai-workers/{id}/credential": "admin",
    "POST /v1/admin/ai-workers/{id}/credential/revoke": "admin",
    "GET /v1/ai/capability": "data.read",
    "POST /v1/ai-tasks/{id}/claim": "engine",
    "POST /v1/ai-tasks/{id}/windows/{window}/begin-call": "engine",
    "POST /v1/ai-tasks/{id}/windows/{window}/result": "engine",
    "GET /v1/ai-tasks/next-qc": "engine",
    "GET /v1/ai-tasks/{id}": "data.read",
    "GET /v1/ai-tasks/{id}/result": "data.read",
    "POST /v1/ai-tasks": "engine",
    "POST /v1/packages/{id}/annotation/episodes/{episode}/ai-import": "annotation.edit",
}

# 血缘路由权限逐条固定：读 14、管 6、admin 5（含 CV47 两个 gate），共 25 条。不能按前缀泛化，
# 因为同一 /v1/lineage/* 前缀混有 data.read、data.manage 与 admin。
K_LINEAGE = {
    "GET /v1/lineage/capability": "data.read",
    "GET /v1/lineage/parsers": "data.read",
    "GET /v1/lineage/collection-trace": "data.read",
    "GET /v1/lineage/imports": "data.read",
    "GET /v1/lineage/imports/{id}": "data.read",
    "GET /v1/lineage/imports/{id}/items": "data.read",
    "POST /v1/lineage/trace": "data.read",
    "POST /v1/lineage/impact": "data.read",
    "GET /v1/lineage/queries/{id}/export": "data.read",
    "GET /v1/lineage/queries/{id}": "data.read",
    "GET /v1/lineage/evidence/{id}": "data.read",
    "GET /v1/lineage/conflicts": "data.read",
    "GET /v1/lineage/conflicts/{id}": "data.read",
    "GET /v1/lineage/backfills/{id}": "data.read",
    "POST /v1/lineage/imports": "data.manage",
    "POST /v1/lineage/imports/{id}/cancel": "data.manage",
    "POST /v1/lineage/imports/{id}/retry": "data.manage",
    "POST /v1/lineage/queries/{id}/purge": "data.manage",
    "POST /v1/lineage/conflicts/{id}/resolve": "data.manage",
    "POST /v1/lineage/backfills": "data.manage",
    "POST /v1/admin/features/lineage": "admin",
    "POST /v1/admin/lineage/rebuilds": "admin",
    "GET /v1/admin/lineage/rebuilds/{id}": "admin",
    "POST /v1/admin/lineage/report-blob-gate/enable": "admin",
    "POST /v1/admin/lineage/report-blob-retire-gate/enable": "admin",
}


def _is_lineage(str_name: str) -> bool:
    str_path = str_name.split(" ", 1)[1]
    return (str_path.startswith("/v1/lineage/")
            or str_path.startswith("/v1/admin/lineage/")
            or str_path == "/v1/admin/features/lineage")


def _expected(str_name: str) -> str:
    if str_name in K_LINEAGE:
        return K_LINEAGE[str_name]
    str_method, _, str_path = str_name.partition(" ")
    if str_method in ("GET", "HEAD"):
        if str_name in K_DATA_READ:
            return "data.read"  # 新只读族显式声明
        return "data.manage"  # 非血缘旧读路由沿用原契约：未显式声明按缺省
    if str_path.startswith("/v1/admin/"):
        return "admin"
    if str_path.startswith(("/v1/quality/", "/v1/training/")):
        return "engine"
    if str_path.startswith("/v1/conversions"):
        return "data.convert"
    if str_name in K_TABLE:
        return K_TABLE[str_name]
    return "data.manage"


def _registrations():
    str_source = (Path(__file__).resolve().parents[2] / "src" / "api" / "handlers.cpp").read_text(encoding="utf-8")
    v_blocks = re.findall(r"router\.add\(\{.*?\}\);", str_source, re.DOTALL)
    assert len(v_blocks) > 60, f"注册块解析异常：仅 {len(v_blocks)} 条"
    v_routes = []
    for str_block in v_blocks:
        v_names = re.findall(r'"([A-Z]+) (/v1/[^"]+)"', str_block)
        if not v_names:
            continue  # /health/* 等非业务路由不参与权限契约
        assert len(v_names) == 1, f"路由名识别异常：{str_block[:120]}"
        m_perm = re.search(r', "([a-z.]+)"(?:, true)?\}\);$', str_block.strip(), re.DOTALL)
        v_routes.append((v_names[0][0] + " " + v_names[0][1], m_perm.group(1) if m_perm else None))
    assert len(v_routes) >= 60, f"/v1/ 路由解析异常：仅 {len(v_routes)} 条"
    return v_routes


def test_every_write_route_declares_expected_permission():
    v_routes = _registrations()
    v_writes = [item for item in v_routes if item[0].split(" ", 1)[0] not in ("GET", "HEAD")]
    assert len(v_writes) >= 40, f"写路由数量异常：{len(v_writes)}"
    v_missing, v_wrong = [], []
    for str_name, str_perm in v_routes:
        if str_name in K_AI_ROUTES:
            continue  # exact permission and auth mode verified separately
        str_expected = _expected(str_name)
        if str_perm is None:
            if str_expected != "data.manage":
                v_missing.append(f"{str_name} 期望 {str_expected}，未声明（回落缺省）")
        elif str_perm != str_expected:
            v_wrong.append(f"{str_name} 期望 {str_expected}，实际 {str_perm}")
    assert not v_missing, "写路由漏配权限声明：\n" + "\n".join(v_missing)
    assert not v_wrong, "写路由权限声明与家族规则不符：\n" + "\n".join(v_wrong)
    v_declared = sum(1 for _, str_perm in v_routes if str_perm is not None)
    assert v_declared >= 34, f"显式声明数异常：{v_declared}"


def test_ai_route_permissions_and_auth_modes_are_exact():
    str_source = (Path(__file__).resolve().parents[2] / "src/api/handlers.cpp").read_text(encoding="utf-8")
    v_blocks = re.findall(r"router\.add\(\{.*?\}\);", str_source, re.DOTALL)
    map_routes = dict(_registrations())
    for str_name, opt_permission in K_AI_ROUTES.items():
        assert str_name in map_routes
        assert map_routes[str_name] == opt_permission, str_name
        v_matches = [str_block for str_block in v_blocks if f'"{str_name}"' in str_block]
        assert len(v_matches) == 1, str_name
        str_mode = ("kAdminSession" if "/v1/admin/" in str_name else
                    "kLegacyOrSession" if str_name.endswith("/ai-import") else "kSession")
        assert f"AuthMode::{str_mode}" in v_matches[0], str_name


def test_lineage_route_permissions_are_exact():
    """25 条血缘路由逐条固定读/管/admin 权限；缺一条或多一条都失败。"""
    v_routes = _registrations()
    map_lineage = {str_name: str_perm for str_name, str_perm in v_routes
                   if _is_lineage(str_name)}
    assert len(K_LINEAGE) == 25
    assert set(map_lineage) == set(K_LINEAGE), (
        sorted(set(map_lineage) ^ set(K_LINEAGE)))
    for str_name, str_expected in K_LINEAGE.items():
        assert map_lineage[str_name] == str_expected, (
            f"{str_name} 期望 {str_expected}，实际 {map_lineage[str_name]}")


def test_qc_worker_heartbeat_route_has_bounded_body():
    """cv48 heartbeat declares a tiny route-specific buffered body bound and pre-auth read."""
    str_source = (Path(__file__).resolve().parents[2] / "src" / "api" / "handlers.cpp").read_text(encoding="utf-8")
    v_blocks = re.findall(r"router\.add\(\{.*?\}\);", str_source, re.DOTALL)
    v_matches = [str_block for str_block in v_blocks
                 if '"POST /v1/quality/worker-heartbeat"' in str_block]
    assert len(v_matches) == 1, v_matches
    assert "BodyMode::kBuffered" in v_matches[0], v_matches[0]
    assert "kQcWorkerHeartbeatMaxBodyBytes" in v_matches[0], v_matches[0]
    assert re.search(r', "engine", true\}\);$', v_matches[0].strip()), v_matches[0]


def test_declared_permissions_are_known_values():
    for str_name, str_perm in _registrations():
        if str_perm is not None:
            assert str_perm in K_FAMILIES, f"{str_name} 声明了未知权限：{str_perm}"
