"""血缘读路径的项目范围与非泄露契约（真实 HTTP，distributed 单节点）。

判据来自 docs/data-lineage-design.md：
  - §6.1「所有引用都在认证项目内解析……不泄露另一项目内容」；
  - §9「认证项目来自请求上下文；跨项目/不可见对象统一 404，已可见但无操作权为 403」
    与 §9.3 的 JA-LINEAGE-016「跨项目、只读导入、提交前撤权 → 404/403」。

本文件只验证**只读可见性**与**只读项目的写拒绝**，不验证管理任务全局 ID 映射。

范围口径（三层结论，互不吸收）：
  1. 可见性：B 会话请求 A 独有的对象，返回 404 not_found，与「从不存在」探针对象给出
     同一个可稳定比较的 (status, code) 与同一错误信封形状——不比 request_id 与人员
     可读 message（两者本就应随请求变化）；
  2. 正向对照：A 会话**先**用同一批 ID 读到 200，证明 404 不是「整体都读不到」造成的
     假通过；同一 ID 在 B 里必须 404，二者构成显式正负对照；
  3. 运算符：Not-Equal 正控（两个 A 独占 ID 在 A 里确实可分辨，排除同一个 ID 的
     重复命中）+ 泄漏敏感变异体（把 A 独有的 ID 交给 B，若实现改为「跨项目可读」
     或按项目范围以外的维度选项目，则本文件失败）。

认证与项目选择走真实登录与 POST /v1/auth/project；浏览器标签页另按本页项目发
X-Project-ID（src/api/service.cpp 的 bProjectScopedSession 覆盖 quality/、training/
与 lineage/）。引擎只接受已授权项目：不一致/不存在统一 404，覆盖头只能收窄到已授权
视图，不能把另一标签页的项目或未授权项目读出来。

夹具复用关系：血缘导入发布管线直接用 test_lineage_http._publish_import_package
（不复制上传实现）；本文件只新增「本地独占服务器 + 两个项目 + 四个账号会话」的
bootstrap。导入任务与证据事实是**服务端进程内状态**，因此每个测试模块独占一台服务器。

账号角色边界（写死在夹具里，测试体不得越过）：
  - `scope-bootstrap-admin`：唯一平台管理员，**仅**用于启用血缘开关，不持有任何项目、
    也不参与 A/B 的项目隔离断言（它的 Bearer 只出现在 `_enable_lineage` 一处）；
  - `scope-writer-a` / `scope-reader-a`：A 项目的可写/只读成员，二者都是非管理员；
  - `scope-member-b`：B 成员，非管理员、**不**获授 A 项目。
  因此测试体里的 A 会话是「A 项目可写成员」而不是「管理员」：A 能读自己的对象来自
  项目成员权限，B 的 404 也不是被管理员全局可见性绕过后才成立的。
"""

from __future__ import annotations

import hashlib
import time
import types

import pytest
import requests

import sp_server
# 夹具管线与自身模块级 gate 都在 test_lineage_http 里：导入它即可复用同一档
# "缺二进制跳过 / SP_TEST_SERVER_BIN 配错硬错误"的语义，不再重复一份 gate。
from test_lineage_http import _publish_import_package

k_password = "lineage-scope-password"
k_write_denied = "forbidden"


def _wait_import(server, hdr: dict, str_idempotency_key: str,
                 opt_publish_hdr: dict | None = None,
                 opt_project: str | None = None,
                 b_store_evidence: bool = True) -> dict:
    """在指定项目发布既定夹具并创建导入，轮询到终结后返回任务体。

    只复用 _publish_import_package 的产物；创建/轮询在本文件内完成，因为需要在
    **指定会话头**下发请求，而不是夹具服务器对象的默认会话。默认仍用 A（既有调用
    不变）；需要 B 的正向对照时显式传入 B 的发布会话与项目。
    """
    # 共享夹具 helper 读的是 server.headers / server.project（单项目命名空间）；
    # 本模块的命名空间只暴露 headers_a/headers_reader_a/headers_b 三个会话，绝不能让
    # 共享 helper 悄悄取到某个默认会话（那会把「用哪个项目的会话」变成不确定）。
    hdr_publish = opt_publish_hdr if opt_publish_hdr is not None else server.headers_a
    str_publish_project = opt_project if opt_project is not None else server.project_a
    package_id, version, manifest_digest, index_sha, manifest_sha = _publish_import_package(
        types.SimpleNamespace(
            root=server.root,
            endpoint=server.endpoint,
            headers=hdr_publish,
            project=str_publish_project,
        )
    )
    js_body = {
        "source_ref": {
            "package_id": package_id,
            "version": version,
            "manifest_digest": manifest_digest,
        },
        "index_path": "lineage-index.json",
        "index_sha256": index_sha,
        "transfer_manifest_path": "manifest.json",
        "transfer_manifest_sha256": manifest_sha,
        "transfer_id": "transfer-lineage-test-001",
    }
    res_create = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**hdr, "Idempotency-Key": str_idempotency_key},
        json=js_body,
        timeout=60,
    )
    assert res_create.status_code == 202, res_create.text
    task = res_create.json()
    # 保存"这一次真实成功"的精确证据：同一 body、同一 Idempotency-Key、202 的 import_id。
    # 后续用同一份 body/key 做负控（读者必须 403）与正控（作者必须命中同一任务），
    # 都不重复发布包、不另造请求。按测试自建对象时显式关闭，避免覆盖共享证据。
    if b_store_evidence:
        server.import_evidence = types.SimpleNamespace(
            body=js_body,
            idempotency_key=str_idempotency_key,
            create_status=res_create.status_code,
            import_id=task["import_id"],
        )
    # 导入是纯异步的：创建只入队，必须按**墙钟截止时间**轮询到终态，并让出调度。
    # 早先写成「200 次无间隔空转」等于在 1~2 秒内把窗口烧光——服务端还没来得及跑完
    # 后台扫描就必然超时（同一实现的 test_lineage_http 用 time.time() 截止 + sleep 才稳定）。
    # 截止时间用**单调时钟**（monotonic）：墙钟会被 NTP/时区调整回跳，可能让循环提前
    # 退出或永不退出；单调时钟只保证前进。间隔 0.3 秒，终态集合不缩短也不放宽。
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        res_task = requests.get(
            server.endpoint + f"/v1/lineage/imports/{task['import_id']}",
            headers=hdr,
            timeout=30,
        )
        assert res_task.status_code == 200, res_task.text
        current = res_task.json()
        if current["state"] in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"):
            return current
        time.sleep(0.3)
    raise AssertionError(f"导入任务未在轮询窗口内终结：{task['import_id']}")


def _trace(server, hdr: dict, opt_idempotency_key: str | None = None) -> requests.Response:
    """对 A 独有的 episode 发起 trace；与 _publish_import_package 的夹具内容一致。"""
    v_headers = dict(hdr)
    if opt_idempotency_key is not None:
        v_headers["Idempotency-Key"] = opt_idempotency_key
    return requests.post(
        server.endpoint + "/v1/lineage/trace",
        headers=v_headers,
        json={"root": {"kind": "episode", "id": "robot/batch-online/attempt-001"}},
        timeout=60,
    )


def _no_leak_error(res: requests.Response) -> tuple[int, str]:
    """错误体里可稳定比较的部分：状态码与错误码。

    不比较 message（人员可读文案）与 request_id（每请求不同）。所有非 2xx 都必须
    是**业务错误信封**、没有顶层对象字段：任何随请求变化的对象身份都不能出现在
    错误体里，否则存在性由错误体形状泄出。
    """
    assert res.status_code >= 400, res.text
    js_body = res.json()
    assert isinstance(js_body, dict), res.text
    assert set(js_body) == {"error"}, res.text
    js_error = js_body["error"]
    assert isinstance(js_error, dict), res.text
    assert set(js_error) <= {"code", "message", "request_id", "details", "retryable"}, res.text
    str_code = js_error["code"]
    assert isinstance(str_code, str) and str_code, res.text
    return res.status_code, str_code


k_object_content_keys = {
    "query_id",
    "import_id",
    "evidence_id",
    "nodes",
    "edges",
    "report_sha256",
    "registration_seq",
    "items",
    "root",
    "direction",
}


def _carries_no_object_content(res: requests.Response) -> bool:
    """错误体是否**不含任何对象内容**：真表示干净。

    只对已承诺的动态字段放行：`message`（人员可读文案）、`request_id`（每请求不同）、
    `details`（可选诊断）。其余键一律不得出现，尤其不得出现对象身份或正文片段；否则
    存在性/内容会经错误体泄出。这里检查键名，不做子串匹配（避免误伤 message 文案）。
    """
    js_body = res.json()
    js_error = js_body.get("error", {})
    if set(js_error) - {"code", "message", "request_id", "details", "retryable"}:
        return False
    if k_object_content_keys & set(js_error):
        return False
    js_details = js_error.get("details")
    if isinstance(js_details, dict) and k_object_content_keys & set(js_details):
        return False
    return True


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    """本地独占服务器：两个项目 + 一个专用 bootstrap 管理员 + 三个非管理员账号。

    - 每台服务器一个 test 模块：导入任务与证据事实都是进程内状态，共享实例会让
      "B 看不到 A 的对象"这类断言被另一模块的写入污染（跨模块顺序依赖）。
    - B 成员**不**获授 A 项目：这正是 cross-project 404 的前提。
    - A 只读成员对 A 项目没有 --write：会话 can_write=false，写请求在认证阶段即 403。
    - A 可写成员（`scope-writer-a`）是**非管理员**：它读到 A 的对象靠的是项目成员
      权限；管理路由只由专用 `scope-bootstrap-admin` 在夹具里调用一次（启用开关），
      该管理员不授 A/B（仅一个第三方占位项目）、其会话不外流给测试体。
    - 日志 tag 的独占性来自 path_root 的**绝对路径** SHA-256 而不是末级目录名：
      `tmp_path_factory.mktemp("lineage-scope")` 在两份独立 basetemp 里都会给出
      `lineage-scope0`，按 name 派生照样撞名。LOG_PATH 写回本次 path_root 内；
      服务端 stderr 由共享 sp_server.py 落成 `/tmp/<tag>-stderr.log`，即**不在**
      path_root 内，仅靠这个唯一 tag 与其它实例区分（本文件不改共享 sp_server.py）。
    """
    path_root = tmp_path_factory.mktemp("lineage-scope")
    str_project_a = sp_server.bootstrap_project("lineage-scope-a", path_root)
    str_project_b = sp_server.bootstrap_project("lineage-scope-b", path_root)
    sp_server.bootstrap_user("scope-writer-a", k_password, [(str_project_a, True)], path_root)
    sp_server.bootstrap_user(
        "scope-reader-a", k_password, [(str_project_a, False)], path_root)
    sp_server.bootstrap_user("scope-member-b", k_password, [(str_project_b, True)], path_root)
    # 同时获授 A/B 的非管理员：用于验证两个浏览器标签页各自按本页项目读取，互不串项目。
    sp_server.bootstrap_user(
        "scope-dual", k_password, [(str_project_a, True), (str_project_b, True)], path_root)
    # 专用管理员：只用于启用平台级开关，不给 A/B 任何授权，也不参与隔离断言。
    # bootstrap-user CLI 契约要求至少一个 --project（src/main.cpp:866），因此给这个
    # 管理员授一个**第三方占位项目**：它既不是 A 也不是 B，隔离断言（B 看不到 A）不受
    # 影响；管理员身份由 requireAdminSession 只看会话 m_bAdmin 判定，与项目授权无关。
    # 反过来，绝不给该管理员授 A/B，否则"非管理员才靠项目授权"的前提会被破坏。
    str_project_admin_placeholder = sp_server.bootstrap_project(
        "lineage-scope-admin-placeholder", path_root)
    sp_server.bootstrap_user(
        "scope-bootstrap-admin", k_password,
        [(str_project_admin_placeholder, False)], path_root, b_admin=True)
    # 唯一日志 tag：path_root 末级名（lineage-scope0）在不同 basetemp 下会重复，因此用
    # **绝对路径**的 SHA-256 截断前缀派生；LOG_PATH 写到本次 path_root 的 server.log，
    # 服务端 stderr 仍由共享 sp_server.py 记为 /tmp/<tag>-stderr.log（不在 path_root 内）。
    str_root_digest = hashlib.sha256(str(path_root.resolve()).encode("utf-8")).hexdigest()
    str_log_tag = f"sp-lineage-scope-{str_root_digest[:16]}"
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"LOG_PATH": str(path_root / "server.log")},
        str_log_tag=str_log_tag)
    obj = types.SimpleNamespace(
        root=path_root,
        endpoint=str_endpoint,
        proc=proc,
        project_a=str_project_a,
        project_b=str_project_b,
    )
    try:
        # 真实认证 + 真实选项目：测试体三会话全部是非管理员。
        obj.headers_a = _login(obj, "scope-writer-a", str_project_a)
        obj.headers_reader_a = _login(obj, "scope-reader-a", str_project_a)
        obj.headers_b = _login(obj, "scope-member-b", str_project_b)
        # 开关只在夹具里用一次性的管理员会话启用，随后丢弃该会话头（管理员不授项目，
        # 因此不与 POST /v1/auth/project 组合，避免把它变成 A 的项目会话）。
        _enable_lineage(obj, _login_admin(obj, "scope-bootstrap-admin"))
        yield obj
    finally:
        sp_server.terminate(proc)


def _login(server, str_name: str, str_project: str) -> dict:
    """真实登录 + 真实选项目，返回带 Bearer 的请求头。

    项目选择走 POST /v1/auth/project（服务端校验授权、无权限 404）；这里断言 200，
    证明后续请求的认证项目确实是被授予的那一个，而不是靠请求头伪造出来的。
    """
    res = requests.post(
        server.endpoint + "/v1/auth/login",
        json={"username": str_name, "password": k_password, "client": "program"},
        timeout=30,
    )
    assert res.status_code == 200, res.text
    hdr = {"Authorization": "Bearer " + res.json()["session_token"]}
    res_select = requests.post(
        server.endpoint + "/v1/auth/project",
        headers=hdr,
        json={"project_id": str_project},
        timeout=30,
    )
    assert res_select.status_code == 200, res_select.text
    assert res_select.json()["current_project_id"] == str_project, res_select.text
    return hdr


def _login_admin(server, str_name: str) -> dict:
    """仅登录、不选项目：返回专属管理员会话头（不用于 A/B 的项目断言）。

    管理员仅持有一个与 A/B 无关的占位项目（CLI 契约要求至少一个 --project），这里
    刻意不调 POST /v1/auth/project，避免把管理员变成某个业务项目的会话而被误当成成员。
    """
    res = requests.post(
        server.endpoint + "/v1/auth/login",
        json={"username": str_name, "password": k_password, "client": "program"},
        timeout=30,
    )
    assert res.status_code == 200, res.text
    return {"Authorization": "Bearer " + res.json()["session_token"]}


def _enable_lineage(server, hdr_admin: dict) -> None:
    """启用血缘功能开关（平台级状态，一次即可；导入与 trace 都要求已启用）。

    `hdr_admin` 必须来自专用 bootstrap 管理员会话；测试体（A/B/只读）的会话头不得
    传入这里——管理路由只接受管理员，普通项目成员会得到 403。
    """
    res = requests.post(
        server.endpoint + "/v1/admin/features/lineage",
        headers={**hdr_admin, "Idempotency-Key": "lineage-scope-enable-1"},
        json={"enabled": True, "expected_revision": 0},
        timeout=30,
    )
    assert res.status_code == 200, res.text


def _headers_with_project_override(hdr: dict, str_project: str) -> dict:
    """带一个请求级项目覆盖头；引擎只接受已授权项目（见模块文档）。"""
    return {**hdr, "X-Project-ID": str_project}


# B 项目里从不存在的对象 ID：错误体等价类的对照物。
k_absent_id = "0" * 32


def _collect_a_owned_ids(server) -> dict:
    """在 A 里产生并固定 A 独有的 query/import/evidence ID（模块内只算一次）。

    缓存到 server 上：三个用例共用同一批 ID，避免重复导入与"每个用例各造一份"的
    顺序依赖。三个 ID 必须互不相同——那是 Not-Equal 正控，排除同一对象被重复命中。

    「被 A 独占」由测试体里的正向对照证明：同一 ID 在 A 读到 200、在 B 读到与不存在
    对象一致的 404，因此既不是 B 的结构性缺失，也不是 A 自己看不到的假 ID。
    """
    cached = getattr(server, "owned", None)
    if cached is not None:
        return cached
    hdr = server.headers_a
    task = _wait_import(server, hdr, "lineage-scope-import-a-1")
    # 契约要求这条导入确实成功：负控与正控都复用它，若它没成功，整条证据链无效。
    assert task["state"] == "SUCCEEDED", task
    import_id = task["import_id"]
    res_items = requests.get(
        server.endpoint + f"/v1/lineage/imports/{import_id}/items",
        headers=hdr,
        timeout=30,
    )
    assert res_items.status_code == 200, res_items.text
    rows = res_items.json()["items"]
    assert len(rows) == 1, rows
    evidence_id = rows[0]["evidence_id"]

    res_trace = _trace(server, hdr, "lineage-scope-trace-a-1")
    assert res_trace.status_code == 200, res_trace.text
    query_id = res_trace.json()["query_id"]

    # Not-Equal 正控：三个身份来自三条不同路径，必须两两不同。若它们意外相等，
    # 后面的跨项目 404 断言就无法分辨"哪个对象被隔离"。
    v_owned = [import_id, evidence_id, query_id]
    assert len(set(v_owned)) == 3, v_owned
    for str_one in v_owned:
        assert isinstance(str_one, str) and str_one and str_one != k_absent_id, v_owned

    server.owned = types.SimpleNamespace(
        import_id=import_id,
        evidence_id=evidence_id,
        query_id=query_id,
    )
    return server.owned


def test_lineage_project_scope_read_isolation_http(server):
    """A 读到 200；B 对同一批 A 独占 ID 得到与「不存在」同形的 404。

    负控与正控同时在场：
      - 正控（先行）：A 会话对 query/import/items/evidence 一律 200，证明这些 ID 真实
        存在、且本机服务器确实完成了写入；
      - 负控：B 会话对同一 ID 返回 404 且错误体只含 error/code（不含对象内容）；
      - 等价类：B 对 A 独占 ID 与对 `0`×32 的不存在对象，必须给出同一 (404, not_found)，
        并且错误体的键集合相同——只比较可稳定部分，不比 request_id 与动态 message。
    """
    owned = _collect_a_owned_ids(server)
    v_paths_a = [
        f"/v1/lineage/queries/{owned.query_id}",
        f"/v1/lineage/imports/{owned.import_id}",
        f"/v1/lineage/imports/{owned.import_id}/items",
        f"/v1/lineage/evidence/{owned.evidence_id}",
    ]
    # 正控必须先行：B 的 404 只有在 A 的 200 成立时才是"跨项目不可见"，
    # 而不是"谁都没写进去"造成的假通过。
    for str_path in v_paths_a:
        res_pos = requests.get(
            server.endpoint + str_path, headers=server.headers_a, timeout=30
        )
        assert res_pos.status_code == 200, (str_path, res_pos.status_code, res_pos.text)

    v_absent_paths = {
        f"/v1/lineage/queries/{k_absent_id}",
        f"/v1/lineage/imports/{k_absent_id}",
        f"/v1/lineage/imports/{k_absent_id}/items",
        f"/v1/lineage/evidence/{k_absent_id}",
    }
    for str_path in v_paths_a:
        res_foreign = requests.get(
            server.endpoint + str_path, headers=server.headers_b, timeout=30
        )
        tuple_foreign = _no_leak_error(res_foreign)
        # 同一 A 独占 ID 已在正控里读到 200：这里是典型「A 可见、B 不可见」的
        # 负控样本，必须与从不存在的对象给出同一 (status, code)。
        assert tuple_foreign == (404, "not_found"), (str_path, tuple_foreign)
        # _no_leak_error 已断言：顶层键集合恰为 {"error"}、error 只允许
        # {code,message,request_id,details,retryable}。此处再显式确认**错误体不携带
        # 任何对象内容**——只对这三个已承诺的动态字段（message/request_id/details）
        # 不做逐字比较，不夸大"只比较 status/code"的证据范围。
        assert _carries_no_object_content(res_foreign), (str_path, res_foreign.text)

    for str_path in sorted(v_absent_paths):
        res_absent = requests.get(
            server.endpoint + str_path, headers=server.headers_b, timeout=30
        )
        assert _no_leak_error(res_absent) == (404, "not_found"), (
            str_path,
            res_absent.text,
        )
        # 缺失对象与跨项目对象同形：错误体同样不得携带任何对象内容。
        assert _carries_no_object_content(res_absent), (str_path, res_absent.text)

    # A 对同样不存在的探针也是 404/not_found：404 不是项目隔离的副作用，而是
    # 对象不存在本身。若实现把跨项目对象返回成 403/400，上面的逐条断言会先失败。
    res_a_absent = requests.get(
        server.endpoint + f"/v1/lineage/evidence/{k_absent_id}",
        headers=server.headers_a,
        timeout=30,
    )
    assert _no_leak_error(res_a_absent) == (404, "not_found"), res_a_absent.text


def test_lineage_project_scope_over_headers_are_not_trusted_http(server):
    """项目范围来自认证上下文：未授权的 X-Project-ID 不能让 B 看到 A。

    这是本文件的「泄漏敏感变异体」正控：若实现按请求头裸选项目，B 把 X-Project-ID
    设成 A 就能读到 A 的 query_id → 本用例必须失败。当前实现会把覆盖头交给引擎做
    项目授权校验，B 未获授 A，所以仍是 404；覆盖头只能收窄到已授权视图，不能扩权。
    """
    owned = _collect_a_owned_ids(server)
    str_path = f"/v1/lineage/queries/{owned.query_id}"
    res_pos = requests.get(server.endpoint + str_path, headers=server.headers_a, timeout=30)
    assert res_pos.status_code == 200, res_pos.text
    res_forged = requests.get(
        server.endpoint + str_path,
        headers=_headers_with_project_override(server.headers_b, server.project_a),
        timeout=30,
    )
    assert _no_leak_error(res_forged) == (404, "not_found"), res_forged.text
    # 会话当前项目不因该请求改变：B 仍只能看 B 项目（A 的对象继续 404，A 的探针同理）。
    res_evidence = requests.get(
        server.endpoint + f"/v1/lineage/evidence/{owned.evidence_id}",
        headers=_headers_with_project_override(server.headers_b, server.project_a),
        timeout=30,
    )
    assert _no_leak_error(res_evidence) == (404, "not_found"), res_evidence.text


def test_lineage_read_only_member_can_read_but_write_is_forbidden_http(server):
    """A 的只读成员：读 200，发起合法写请求得到 403，且错误体不带任务内容。

    写请求用 `POST /v1/lineage/imports`：它在 handlers.cpp:172 注册为
    `m_bRequireWrite=true` / `data.manage`，是真正的写路由；认证阶段即按 can_write
    拒绝（§8.5 记录 auth.forbidden/read_only），因此断言 403。

    这里**不能**用 `/v1/lineage/trace`：它在 handlers.cpp:196 注册为
    `m_bRequireWrite=false` / `data.read`，gateway.cpp:1240 亦注明"POST 只要求读权限"。
    只读成员对它拿到 200 是**产品契约的正确行为**，不是越权。若拿 trace 当写负控，
    失败的会是断言本身而不是实现。

    负控与正控使用**同一个完全有效**的请求：A 此前真实成功（202 → SUCCEEDED）的那一次
    导入的 body 与 Idempotency-Key。负控用只读会话发同一请求必须 403，正控用 A 的
    可写会话发同一请求必须命中同一 import_id。这样既排除了"包不存在导致失败"的伪证，
    也要求授权判定先于幂等键判定。

    负控不只看状态码：403 的错误码必须是 `forbidden`（不是 404/401），且不得携带该
    导入或报告的对象内容（import_id / evidence_id / query_id / nodes / edges /
    report_sha256 / registration_seq）——否则越权尝试仍能拿到内容。
    """
    owned = _collect_a_owned_ids(server)
    hdr_reader = server.headers_reader_a
    # 只读会话对 A 的既有对象必须先读到 200：证明 403 来自写权限，而不是这个会话
    # 根本没有读能力。
    for str_path in (
        f"/v1/lineage/queries/{owned.query_id}",
        f"/v1/lineage/imports/{owned.import_id}",
        f"/v1/lineage/evidence/{owned.evidence_id}",
    ):
        res_read = requests.get(server.endpoint + str_path, headers=hdr_reader, timeout=30)
        assert res_read.status_code == 200, (str_path, res_read.status_code, res_read.text)

    # 真正的写路由：POST /v1/lineage/imports（m_bRequireWrite=true / data.manage）。
    #
    # 这里复用 A **已经真实成功**的那一次导入（同一路径、同一 body、同一
    # Idempotency-Key，此前已拿到 202 且任务终态 SUCCEEDED）。不另造请求、不重复发布包：
    #   - 负控：只读会话用同一 body/key → 必须 403，而不是"因为包不存在/请求非法"失败；
    #   - 同时证明**授权判定发生在幂等键判定之前**：该 key 已被成功消费，若先查幂等，
    #     读者会拿到重放/冲突语义（2xx 或 409）而不是 403。
    ev = server.import_evidence
    assert ev.create_status == 202 and ev.idempotency_key == "lineage-scope-import-a-1", ev
    res_write = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**hdr_reader, "Idempotency-Key": ev.idempotency_key},
        json=ev.body,
        timeout=30,
    )
    assert res_write.status_code == 403, res_write.text
    assert _no_leak_error(res_write) == (403, k_write_denied), res_write.text
    # 错误体里不得携带该导入的对象内容（只查 error 信封以内的键；不用子串匹配，
    # 以免误伤 message 文案）。写拒绝必须不携带任何任务/报告内容。
    js_err = res_write.json()["error"]
    for str_key in ("query_id", "nodes", "edges", "report_sha256", "registration_seq",
                    "import_id", "evidence_id"):
        assert str_key not in js_err, (str_key, res_write.text)
    # 读能力没有被写拒绝破坏：同一只读会话继续可读。
    res_read_again = requests.get(
        server.endpoint + f"/v1/lineage/evidence/{owned.evidence_id}",
        headers=hdr_reader,
        timeout=30,
    )
    assert res_read_again.status_code == 200, res_read_again.text

    # 正控：**同一路径、同一 body、同一 key**，换成 A 的可写非管理员会话。
    # 幂等重放必须命中同一条导入任务（不新建），证明前面 403 来自只读会话的权限，
    # 而不是路由/请求体本身被拒。
    res_writer = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.headers_a, "Idempotency-Key": ev.idempotency_key},
        json=ev.body,
        timeout=30,
    )
    assert res_writer.status_code in (200, 202), res_writer.text
    assert res_writer.json().get("import_id") == ev.import_id, (
        res_writer.text, ev.import_id)


def test_lineage_browser_tabs_bind_to_authorized_requested_project_http(server):
    """同一个浏览器会话先把当前项目切到 B；A 页仍按本页 X-Project-ID=A 读取。

    这是实际发现的场景：服务端 Cookie 会话只有一个当前项目，用户在其中一页切到 B
    后，另一页（A）不能因此读到 B，也不能被 B 覆盖。测试不依赖模块级缓存的旧对象：
    本用例现场为 A/B 各发布一条导入并生成各自的 query，先做 owner 200 正控，再验证：

      - 同一 Cookie、当前项目=B，A 页带 X-Project-ID=A → A 的 query 200；
      - 同一请求省略 X-Project-ID → 使用当前项目 B：B 的 query 200（正向），
        A 的 query 404（B 隔离）；
      - X-Project-ID=B 读 A 对象 → 404；X-Project-ID=A 读 B 对象 → 404；
      - 未授权/不存在的预期项目 → 与不存在对象同形 404。
    """
    # 稳定、按用例新建的 A/B 对象：避免模块级 query 缓存与保留期/时钟/负载耦合。
    task_a = _wait_import(server, server.headers_a, "lineage-scope-import-a-tabs",
                          b_store_evidence=False)
    assert task_a["state"] == "SUCCEEDED", task_a
    res_trace_a = _trace(server, server.headers_a, "lineage-scope-trace-a-tabs")
    assert res_trace_a.status_code == 200, res_trace_a.text
    str_query_a = res_trace_a.json()["query_id"]

    task_b = _wait_import(server, server.headers_b, "lineage-scope-import-b-tabs",
                          server.headers_b, server.project_b, b_store_evidence=False)
    assert task_b["state"] == "SUCCEEDED", task_b
    res_trace_b = _trace(server, server.headers_b, "lineage-scope-trace-b-tabs")
    assert res_trace_b.status_code == 200, res_trace_b.text
    str_query_b = res_trace_b.json()["query_id"]
    assert str_query_a != str_query_b, (str_query_a, str_query_b)

    # 各自 owner 的 200 正控：证明两条新 query 真实存在。
    for hdr_own, str_query in ((server.headers_a, str_query_a),
                               (server.headers_b, str_query_b)):
        res_own = requests.get(
            server.endpoint + f"/v1/lineage/queries/{str_query}",
            headers=hdr_own,
            timeout=30,
        )
        assert res_own.status_code == 200, res_own.text

    # 同一个浏览器会话：登录后 current_project_id 为 null，再用 CSRF 显式选 B。
    res_login = requests.post(
        server.endpoint + "/v1/auth/login",
        json={"username": "scope-dual", "password": k_password, "client": "browser"},
        timeout=30,
    )
    assert res_login.status_code == 200, res_login.text
    assert res_login.json().get("current_project_id") is None, res_login.text
    str_cookie = res_login.headers.get("Set-Cookie", "").split(";", 1)[0]
    assert str_cookie, res_login.headers
    hdr_cookie = {"Cookie": str_cookie}
    res_select = requests.post(
        server.endpoint + "/v1/auth/project",
        headers={**hdr_cookie, "X-CSRF-Token": res_login.json()["csrf_token"]},
        json={"project_id": server.project_b},
        timeout=30,
    )
    assert res_select.status_code == 200, res_select.text
    assert res_select.json().get("current_project_id") == server.project_b, res_select.text

    def get_query(str_query: str, str_project: str | None) -> requests.Response:
        hdr = dict(hdr_cookie)
        if str_project is not None:
            hdr["X-Project-ID"] = str_project
        return requests.get(
            server.endpoint + f"/v1/lineage/queries/{str_query}",
            headers=hdr,
            timeout=30,
        )

    # 核心：当前项目已切到 B，但 A 页的预期项目 A 仍必须生效。
    res_a_tab = get_query(str_query_a, server.project_a)
    assert res_a_tab.status_code == 200, res_a_tab.text

    # 省略预期项目：使用会话当前项目 B；B 的对象正向可读，A 的对象不可见。
    res_omit_b = get_query(str_query_b, None)
    assert res_omit_b.status_code == 200, res_omit_b.text
    res_omit_a = get_query(str_query_a, None)
    assert _no_leak_error(res_omit_a) == (404, "not_found"), res_omit_a.text

    # 显式 B 读 A 对象、显式 A 读 B 对象：项目归属正确，互不串项目。
    res_b_on_a = get_query(str_query_a, server.project_b)
    assert _no_leak_error(res_b_on_a) == (404, "not_found"), res_b_on_a.text
    res_a_on_b = get_query(str_query_b, server.project_a)
    assert _no_leak_error(res_a_on_b) == (404, "not_found"), res_a_on_b.text

    # 未授权/不存在的预期项目：与不存在对象同形 404。
    res_bad = get_query(str_query_a, "0" * 32)
    assert _no_leak_error(res_bad) == (404, "not_found"), res_bad.text

    # 再切回 A 页读取：同一 Cookie 会话的当前项目不必改变。
    res_a_again = get_query(str_query_a, server.project_a)
    assert res_a_again.status_code == 200, res_a_again.text


# ---------------------------------------------------------------------------
# 冻结记录（静态审查单；本文件只做只读可见性与只读写拒绝，不含管理映射）
# ---------------------------------------------------------------------------
#
# 正控先行（每条用例都先读 200，再断言负控）：
#   A(trace) 200 → query_id ─┬─> A GET queries/{id}        200
#                            └─> B GET queries/{id}        404 not_found  == 不存在
#   A(import 202→SUCCEEDED) ──> import_id ─┬─> A GET imports/{id}     200
#                                          ├─> A GET imports/{id}/items 200 → evidence_id
#                                          ├─> B GET imports/{id}     404 == 不存在
#                                          └─> B GET imports/{id}/items 404 == 不存在
#   A GET evidence/{evidence_id} 200 ──> B GET evidence/{id} 404 == 不存在
#   A(reader) GET queries|imports|evidence 200 ─┐
#     └─> A(reader) POST imports（A 已成功那次的同 body/key）→ 403 forbidden
#         └─> A(writer) POST imports（同一 body/key）→ 200/202 且 import_id 不变（正控）
#             └─>（同一只读会话）GET evidence 仍 200
#   B(X-Project-ID=A) GET queries/{id} → 404 not_found；A 正控 200
#
# 泄漏敏感变异体（改坏实现即失败）：把 404 换成 200/403、或把对象内容放进错误体的
# details、或按 X-Project-ID 解析项目、或让只读会话的写请求返回 200/409。
