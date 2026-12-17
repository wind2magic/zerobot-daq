"""数据血缘（lineage v1）HTTP 客户端。

- 只做协议翻译：请求/响应字段与 docs/contracts/lineage-v1.schema.json 的同名 $defs 一致，
  不复制服务端会做的业务校验（摘要格式、状态机、权限、limit 范围、枚举取值都由服务端裁决）。
  响应原样返回解析后的 JSON 对象，本层不建 parallel 的模型或异常层次。
- 所有写请求（POST）固定项目与幂等键：
  - ``Idempotency-Key`` 是血缘写操作与 trace/impact POST 的硬要求；同键同内容重放服务端
    首结果，同键异内容 409。调用方重试/重发时**必须复用**同一个键，本层缺省时只生成一次。
  - ``X-Project-ID`` 把本次写入钉在调用方项目上：浏览器式项目头只影响本次请求，不会因为
    并发切换会话项目把写入落到别的项目。管理路由忽略它，发送不改变管理动作语义。
  - 读请求不带这两个头：GET 是刷新/续页，沿用会话当前项目即可，不额外固定项目。
- 不额外重试：409/410 是终态，本层只发一次；网络错误与 429/502/503/504 的有界重试留在
  Transport/RetryPolicy，本层既不包重试循环，也不覆盖 ``b_retry``。
- 导出返回原始字节与下载头（Content-Type/Content-Disposition），不解码、不以响应字节摘要
  替代 report_sha256；JSON 导出的 report 是持久报告，CSV 是影响行。
"""

from __future__ import annotations

import uuid
from dataclasses import dataclass
from typing import Optional

from .client import k_max_idempotency_key_len
from .transport import Transport

k_available_history_scope = "AVAILABLE_HISTORY"


@dataclass(frozen=True)
class QueryExportResult:
    """查询报告导出结果：原始字节与下载头。

    Note:
        导出可能达 16MiB 上限，这里传原始字节而不是文本：CSV 为 UTF-8 无 BOM，JSON 的
        report_sha256 属于调用方要核对的业务值，本层不做编码转换或摘要校验。
        Content-Disposition 的文件名由服务端按 ``lineage-{query_id}-{seq}.{json|csv}``
        生成，只含 32hex ID、十进制水位和固定扩展名。
    """

    by_body: bytes
    opt_content_type: Optional[str] = None
    opt_content_disposition: Optional[str] = None


def _make_idempotency_key(opt_idempotency_key: Optional[str]) -> str:
    """返回可发送的幂等键；只有 ``None`` 才生成随机键。

    Raises:
        ValueError: 键不是 1–128 个可打印 ASCII 字符（0x21–0x7E；含 ``""``、
            含空格的键）。

    Note:
        这是协议级头部校验（服务端对非法键返回 400），不是业务校验。提前失败避免把
        无效键发出去；重试由 Transport 重放同一请求，键因此保持不变。

        调用方显式传入的 ``""`` **不能**被悄悄替换成随机键：那会让"我传了一个空键"
        变成"一次全新写入"，并且在响应丢失后重试时换键、服务端无法按原意图重放。
        ``None`` 表示"这一层替我生成"，与服务端约束（1–128 可打印 ASCII）一致。
    """

    if opt_idempotency_key is None:
        return uuid.uuid4().hex
    str_key = opt_idempotency_key
    if not isinstance(str_key, str):
        raise ValueError(f"Idempotency-Key 必须是字符串，收到 {type(str_key).__name__}")
    # 与服务端同一口径：src/common/pathcheck.cpp 的 isPrintableAscii 是 0x21..0x7E，
    # 空格（0x20）**不算**可打印。不做 strip/trim：键是调用方给出的不透明标识，悄悄
    # 改它等于换成另一个意图；含空格的键在这里明确失败。
    b_valid = (
        1 <= len(str_key) <= k_max_idempotency_key_len
        and all(0x21 <= ord(str_char) <= 0x7E for str_char in str_key)
    )
    if not b_valid:
        raise ValueError(f"Idempotency-Key 必须是 1–{k_max_idempotency_key_len} 个可打印 ASCII 字符")
    return str_key


def _query_body(
    js_root: dict,
    v_purposes: Optional[list] = None,
    opt_max_depth: Optional[int] = None,
    opt_max_nodes: Optional[int] = None,
    opt_max_edges: Optional[int] = None,
    opt_limit: Optional[int] = None,
    opt_as_of_registration_seq: Optional[int] = None,
) -> dict:
    """构造 query_create 请求体：只发送调用方给出的字段，其余由服务端取默认值。

    Note:
        省略项不能补 0：as_of_registration_seq=0 表示空图，与"未指定"不是同一语义。
        purposes 为列表，按调用方顺序原样发送。
    """

    js_body: dict = {"root": js_root}
    if v_purposes is not None:
        js_body["purposes"] = list(v_purposes)
    if opt_max_depth is not None:
        js_body["max_depth"] = int(opt_max_depth)
    if opt_max_nodes is not None:
        js_body["max_nodes"] = int(opt_max_nodes)
    if opt_max_edges is not None:
        js_body["max_edges"] = int(opt_max_edges)
    if opt_limit is not None:
        js_body["limit"] = int(opt_limit)
    if opt_as_of_registration_seq is not None:
        js_body["as_of_registration_seq"] = int(opt_as_of_registration_seq)
    return js_body


class LineageClient:
    """血缘 v1 客户端：围绕已认证 Transport 的薄封装。

    - 与 StorageClient 共用同一个 Transport，因此复用认证、超时、重定向策略、错误映射
      与有界重试；本类不持有会话，也不负责关闭 Transport。
    - 典型用法::

        with StorageClient("https://storage.example") as client:
            lineage = LineageClient(client.transport, client.project)
            page = lineage.trace({"kind": "episode", "id": "robot/batch/attempt-1"})

    Note:
        项目 ID 只用于写请求的 ``X-Project-ID``。为空时省略该头，读写都沿会话当前项目，
        与既有 SDK 的项目语义一致。
    """

    def __init__(self, transport: Transport, str_project_id: str = "") -> None:
        self.m_transport = transport
        self.m_str_project_id = str_project_id

    @property
    def transport(self) -> Transport:
        return self.m_transport

    @property
    def project_id(self) -> str:
        return self.m_str_project_id

    def __repr__(self) -> str:  # 不输出令牌：repr 会进日志与异常链
        return f"LineageClient(project={self.m_str_project_id!r})"

    # ------------------------------------------------------------------
    # 能力与注册表（只读）
    # ------------------------------------------------------------------

    def capability(self) -> dict:
        """GET /v1/lineage/capability：开关、限制、登记水位与补登记状态。

        Note:
            响应原样返回。旧服务端可能不含可选字段 ``atomic_outbox``；新服务端在全局
            lineage feature 上返回该标记，调用方不得把它当作每个项目的独立开关。
        """

        return self.m_transport.request_json("GET", "/v1/lineage/capability")

    def parsers(self) -> dict:
        """GET /v1/lineage/parsers：解析器注册表全表（有界，不分页）。"""

        return self.m_transport.request_json("GET", "/v1/lineage/parsers")

    # ------------------------------------------------------------------
    # 导入任务
    # ------------------------------------------------------------------

    def create_import(
        self,
        js_source_ref: dict,
        str_index_path: str,
        str_index_sha256: str,
        str_transfer_manifest_path: str,
        str_transfer_manifest_sha256: str,
        str_transfer_id: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/imports（202）：创建异步解析登记任务。

        Args:
            js_source_ref: 固定 source_ref（package_id/version/manifest_digest），原样发送。
            str_index_path: 交接目录内的索引相对路径。
            str_index_sha256: 索引文件字节摘要。
            str_transfer_manifest_path: 交接清单相对路径。
            str_transfer_manifest_sha256: 交接清单字节摘要。
            str_transfer_id: 外部业务转移身份。

        Note:
            202 只表示任务已被接受，不表示全部证据已成功接收；逐项结果另读
            ``list_import_items``。根清单/索引损坏由服务端同步报错，不在这里预检。
        """

        js_body = {
            "source_ref": js_source_ref,
            "index_path": str_index_path,
            "index_sha256": str_index_sha256,
            "transfer_manifest_path": str_transfer_manifest_path,
            "transfer_manifest_sha256": str_transfer_manifest_sha256,
            "transfer_id": str_transfer_id,
        }
        return self.m_transport.request_json(
            "POST",
            "/v1/lineage/imports",
            opt_json=js_body,
            map_headers=self._write_headers(opt_idempotency_key),
        )

    def list_imports(
        self,
        *,
        opt_state: Optional[str] = None,
        opt_limit: Optional[int] = None,
        opt_cursor: Optional[str] = None,
    ) -> dict:
        """GET /v1/lineage/imports：按任务状态列导入，游标分页。

        Note:
            未提供的过滤/分页参数不下发，由服务端默认值（limit=50）决定；游标绑定项目、
            过滤条件与创建水位，原样回传即可。
        """

        map_params: dict = {}
        if opt_state is not None:
            map_params["state"] = opt_state
        if opt_limit is not None:
            map_params["limit"] = int(opt_limit)
        if opt_cursor is not None:
            map_params["cursor"] = opt_cursor
        return self.m_transport.request_json("GET", "/v1/lineage/imports", opt_params=map_params)

    def get_import(self, str_import_id: str) -> dict:
        """GET /v1/lineage/imports/{id}：任务当前状态与计数（不含逐项明细）。"""

        return self.m_transport.request_json("GET", f"/v1/lineage/imports/{str_import_id}")

    def list_import_items(
        self,
        str_import_id: str,
        *,
        opt_status: Optional[str] = None,
        opt_limit: Optional[int] = None,
        opt_cursor: Optional[str] = None,
    ) -> dict:
        """GET /v1/lineage/imports/{id}/items：逐项首轮/当前状态，按 index_ordinal 升序。"""

        map_params: dict = {}
        if opt_status is not None:
            map_params["status"] = opt_status
        if opt_limit is not None:
            map_params["limit"] = int(opt_limit)
        if opt_cursor is not None:
            map_params["cursor"] = opt_cursor
        return self.m_transport.request_json(
            "GET", f"/v1/lineage/imports/{str_import_id}/items", opt_params=map_params
        )

    def cancel_import(
        self,
        str_import_id: str,
        n_expected_revision: int,
        str_reason: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/imports/{id}/cancel：以 CAS revision 请求取消。

        Note:
            cancel 与 retry 是两个固定路由，不接受客户端自选 action/op。已提交事实保留；
            RUNNING 任务先记 cancel_requested，由维护轮收束。
        """

        return self._task_action(
            f"/v1/lineage/imports/{str_import_id}/cancel",
            n_expected_revision,
            str_reason,
            opt_idempotency_key,
        )

    def retry_import(
        self,
        str_import_id: str,
        n_expected_revision: int,
        str_reason: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/imports/{id}/retry：仅服务端判定可重试的 FAILED 任务生效。

        Note:
            invalid/unsupported/conflict 项不会被重试；服务端按 revision 与尝试次数裁决，
            非法状态返回 409 lineage_invalid_state。
        """

        return self._task_action(
            f"/v1/lineage/imports/{str_import_id}/retry",
            n_expected_revision,
            str_reason,
            opt_idempotency_key,
        )

    # ------------------------------------------------------------------
    # 历史查询与报告
    # ------------------------------------------------------------------

    def trace(
        self,
        js_root: dict,
        *,
        v_purposes: Optional[list] = None,
        opt_max_depth: Optional[int] = None,
        opt_max_nodes: Optional[int] = None,
        opt_max_edges: Optional[int] = None,
        opt_limit: Optional[int] = None,
        opt_as_of_registration_seq: Optional[int] = None,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/trace：反向来源查询首页；方向由路由固定。

        Args:
            js_root: 严格实体引用（entity_ref），原样发送；首版拒绝 feedback/plan 等 kind。
            v_purposes: 用途过滤；省略即全部。
            opt_as_of_registration_seq: 固定登记水位；省略取已提交最新值。
            opt_limit: 首页总记录数限制；续页用 ``get_query``。

        Note:
            查询本身只要求读权限，但按契约仍必须带幂等键。返回 query_id 与 next_cursor；
            后续续页读固定报告，不重查图、也不随新导入漂移。
        """

        return self._post_query(
            "/v1/lineage/trace",
            js_root,
            v_purposes,
            opt_max_depth,
            opt_max_nodes,
            opt_max_edges,
            opt_limit,
            opt_as_of_registration_seq,
            opt_idempotency_key,
        )

    def impact(
        self,
        js_root: dict,
        *,
        v_purposes: Optional[list] = None,
        opt_max_depth: Optional[int] = None,
        opt_max_nodes: Optional[int] = None,
        opt_max_edges: Optional[int] = None,
        opt_limit: Optional[int] = None,
        opt_as_of_registration_seq: Optional[int] = None,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/impact：正向影响查询首页；方向由路由固定。

        Note:
            与 trace 共用 query_create，但 impacts 列出每个可达非根实体的传播状态；
            truncated=true 只表示遍历触顶，不能解读成"没有影响"。
        """

        return self._post_query(
            "/v1/lineage/impact",
            js_root,
            v_purposes,
            opt_max_depth,
            opt_max_nodes,
            opt_max_edges,
            opt_limit,
            opt_as_of_registration_seq,
            opt_idempotency_key,
        )

    def get_query(
        self,
        str_query_id: str,
        *,
        opt_limit: Optional[int] = None,
        opt_cursor: Optional[str] = None,
    ) -> dict:
        """GET /v1/lineage/queries/{id}：读取持久报告的一页。

        Note:
            分页把固定报告按 nodes/edges/gaps/impacts 顺序展平，limit 为总记录数；
            游标绑定项目、query_id、报告摘要与偏移，不能换条件续查。已清理报告 410。
        """

        map_params: dict = {}
        if opt_limit is not None:
            map_params["limit"] = int(opt_limit)
        if opt_cursor is not None:
            map_params["cursor"] = opt_cursor
        return self.m_transport.request_json(
            "GET", f"/v1/lineage/queries/{str_query_id}", opt_params=map_params
        )

    def export_query(self, str_query_id: str, str_format: str = "json") -> QueryExportResult:
        """GET /v1/lineage/queries/{id}/export?format=json|csv：固定报告与当前可读性覆层。

        Args:
            str_query_id: 平台生成的不透明 query_id。
            str_format: 契约取值为 json 或 csv；本层原样转发，不做枚举校验。

        Returns:
            原始响应字节与 Content-Type/Content-Disposition 下载头。

        Note:
            导出沿用保存时的登记水位与条件，不自动补采或重跑成最新结果；每次读取重新核验
            项目权限并附 availability_overlay，但 report 与 report_sha256 不变。

            导出是"读取当前项目里的这一份报告"，所以和写请求一样显式带本客户端的
            ``X-Project-ID``（构造时给了项目时）：只靠会话 Cookie 的当前项目会让并发切换
            项目后的导出落到另一个项目。幂等键不带——GET 不是写操作。

            410 lineage_query_purged / 404 / 401 / 403 由 Transport 与既有错误映射抛出，
            本层不把错误体当正文返回（返回体只在 2xx 时取出）。
        """

        map_headers = {}
        if self.m_str_project_id:
            map_headers["X-Project-ID"] = self.m_str_project_id
        res = self.m_transport.request(
            "GET",
            f"/v1/lineage/queries/{str_query_id}/export",
            opt_params={"format": str_format},
            map_headers=map_headers,
        )
        try:
            return QueryExportResult(
                by_body=res.content,
                opt_content_type=res.headers.get("Content-Type"),
                opt_content_disposition=res.headers.get("Content-Disposition"),
            )
        finally:
            res.close()

    def purge_query(
        self,
        str_query_id: str,
        n_expected_revision: int,
        str_reason: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/queries/{id}/purge：清理报告并留轻量墓碑。

        Note:
            清理只释放报告自己的 Blob 引用，不删除规范事实；墓碑返回后 GET/导出为 410。
        """

        return self._task_action(
            f"/v1/lineage/queries/{str_query_id}/purge",
            n_expected_revision,
            str_reason,
            opt_idempotency_key,
        )

    # ------------------------------------------------------------------
    # 证据与矛盾
    # ------------------------------------------------------------------

    def get_evidence(self, str_evidence_id: str) -> dict:
        """GET /v1/lineage/evidence/{id}：来源引用、校验/修订历史与资料可用性。"""

        return self.m_transport.request_json("GET", f"/v1/lineage/evidence/{str_evidence_id}")

    def list_conflicts(
        self,
        *,
        opt_state: Optional[str] = None,
        opt_limit: Optional[int] = None,
        opt_cursor: Optional[str] = None,
    ) -> dict:
        """GET /v1/lineage/conflicts：按 (created_at,id) 升序列矛盾组。"""

        map_params: dict = {}
        if opt_state is not None:
            map_params["state"] = opt_state
        if opt_limit is not None:
            map_params["limit"] = int(opt_limit)
        if opt_cursor is not None:
            map_params["cursor"] = opt_cursor
        return self.m_transport.request_json("GET", "/v1/lineage/conflicts", opt_params=map_params)

    def get_conflict(self, str_conflict_id: str) -> dict:
        """GET /v1/lineage/conflicts/{id}：矛盾组的变体与人工决定历史。"""

        return self.m_transport.request_json("GET", f"/v1/lineage/conflicts/{str_conflict_id}")

    def resolve_conflict(
        self,
        str_conflict_id: str,
        n_expected_revision: int,
        str_decision: str,
        str_reason: str,
        *,
        opt_selected_record_sha256: Optional[str] = None,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/lineage/conflicts/{id}/resolve：人工选择声明或拒绝整组。

        Args:
            str_decision: SELECT_DECLARATION 或 REJECT_ALL；枚举由服务端校验。
            opt_selected_record_sha256: SELECT_DECLARATION 时必填的已登记声明摘要；
                REJECT_ALL 按契约发送 null。

        Note:
            selected_record_sha256 键始终发送（值为 null 时同样发送），与 conflict_resolution
            的必需字段一致；人工确认只表示当前采用该来源声明，不把文件校验提升为真实认证。
        """

        js_body = {
            "expected_revision": int(n_expected_revision),
            "decision": str_decision,
            "selected_record_sha256": opt_selected_record_sha256,
            "reason": str_reason,
        }
        return self.m_transport.request_json(
            "POST",
            f"/v1/lineage/conflicts/{str_conflict_id}/resolve",
            opt_json=js_body,
            map_headers=self._write_headers(opt_idempotency_key),
        )

    # ------------------------------------------------------------------
    # 补登记、开关与索引重建
    # ------------------------------------------------------------------

    def create_backfill(self, *, opt_idempotency_key: Optional[str] = None) -> dict:
        """POST /v1/lineage/backfills（202）：对可用历史补登记。

        Note:
            首版 backfill_create 只有常量 scope=AVAILABLE_HISTORY，故请求体固定为它；
            不开放其它取值，也不由客户端决定扫描范围。返回 maintenance_task。
        """

        return self.m_transport.request_json(
            "POST",
            "/v1/lineage/backfills",
            opt_json={"scope": k_available_history_scope},
            map_headers=self._write_headers(opt_idempotency_key),
        )

    def get_backfill(self, str_maintenance_id: str) -> dict:
        """GET /v1/lineage/backfills/{id}：补登记任务的扫描/覆盖水位与状态。"""

        return self.m_transport.request_json("GET", f"/v1/lineage/backfills/{str_maintenance_id}")

    def set_feature(
        self,
        n_expected_revision: int,
        b_enabled: bool,
        *,
        opt_idempotency_key: Optional[str] = None,
        opt_atomic_outbox: Optional[bool] = None,
    ) -> dict:
        """POST /v1/admin/features/lineage：以 CAS revision 开关血缘能力（管理员）。

        Note:
            关闭阻止新导入/查询/决定，但保留历史读取、取消与报告清理；重复开关由服务端按
            expected_revision 裁决，过期返回 409 lineage_revision_conflict。
            ``opt_atomic_outbox`` 是全局 feature 上的可选原子 outbox 激活标记：缺省时
            **不发送**该字段（兼容旧服务端），显式布尔值才进入请求体。标记只升不降；
            旧服务端响应可能不含该字段，客户端按可选处理。
        """

        js_body = {"expected_revision": int(n_expected_revision), "enabled": bool(b_enabled)}
        if opt_atomic_outbox is not None:
            js_body["atomic_outbox"] = bool(opt_atomic_outbox)
        return self.m_transport.request_json(
            "POST",
            "/v1/admin/features/lineage",
            opt_json=js_body,
            map_headers=self._write_headers(opt_idempotency_key),
        )

    def create_rebuild(
        self,
        str_project_id: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> dict:
        """POST /v1/admin/lineage/rebuilds（202）：从已提交规范记录重建项目索引。

        Args:
            str_project_id: rebuild_create 的 project_id；管理路由不依赖会话当前项目，
                因此目标项目在请求体里显式指定。
        """

        return self.m_transport.request_json(
            "POST",
            "/v1/admin/lineage/rebuilds",
            opt_json={"project_id": str_project_id},
            map_headers=self._write_headers(opt_idempotency_key),
        )

    def get_rebuild(self, str_maintenance_id: str) -> dict:
        """GET /v1/admin/lineage/rebuilds/{id}：重建任务的覆盖水位与状态。"""

        return self.m_transport.request_json(
            "GET", f"/v1/admin/lineage/rebuilds/{str_maintenance_id}"
        )

    # ------------------------------------------------------------------
    # 内部实现
    # ------------------------------------------------------------------

    def _write_headers(self, opt_idempotency_key: Optional[str]) -> dict:
        """构造写请求头：幂等键 + 本次请求固定的项目。

        Note:
            服务端只在接受项目头的路由上读取 ``X-Project-ID``（管理路由忽略），因此项目为
            空时省略；同一个键随 Transport 的重放保持不变，不会每次尝试换新键。
        """

        map_headers = {"Idempotency-Key": _make_idempotency_key(opt_idempotency_key)}
        if self.m_str_project_id:
            map_headers["X-Project-ID"] = self.m_str_project_id
        return map_headers

    def _post_query(
        self,
        str_path: str,
        js_root: dict,
        v_purposes: Optional[list],
        opt_max_depth: Optional[int],
        opt_max_nodes: Optional[int],
        opt_max_edges: Optional[int],
        opt_limit: Optional[int],
        opt_as_of_registration_seq: Optional[int],
        opt_idempotency_key: Optional[str],
    ) -> dict:
        """发送 query_create；trace 与 impact 只差路径（方向由路由固定）。"""

        js_body = _query_body(
            js_root,
            v_purposes=v_purposes,
            opt_max_depth=opt_max_depth,
            opt_max_nodes=opt_max_nodes,
            opt_max_edges=opt_max_edges,
            opt_limit=opt_limit,
            opt_as_of_registration_seq=opt_as_of_registration_seq,
        )
        return self.m_transport.request_json(
            "POST",
            str_path,
            opt_json=js_body,
            map_headers=self._write_headers(opt_idempotency_key),
        )

    def _task_action(
        self,
        str_path: str,
        n_expected_revision: int,
        str_reason: str,
        opt_idempotency_key: Optional[str],
    ) -> dict:
        """发送 task_action 请求体（cancel/retry/purge 共用）。"""

        js_body = {"expected_revision": int(n_expected_revision), "reason": str_reason}
        return self.m_transport.request_json(
            "POST",
            str_path,
            opt_json=js_body,
            map_headers=self._write_headers(opt_idempotency_key),
        )
