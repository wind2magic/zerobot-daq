"""Worker 主循环：领取、下载、转换、上传、发布、回报（§3.3）。

- 处理开始时解析一次输入 manifest，全程使用该快照（§4.3、§7）。
- 冻结新版质检模式的任务走两阶段输入：先下载 phase-A（元数据/标注/转换报告），在无网络
  子进程内规划目标集的 data 与视频段，父进程校验路径、摘要与预算后再下载计划条目。
- 发布前确认任务仍在本 Worker 手中：`state=RUNNING`、`worker_id` 匹配、租约剩余足够。
- 心跳线程按租约的 1/3 周期续租并上报进度。服务端返回 `cancel_requested`、连续失败
  超过上限或本地租约截止即中止当前任务；沙箱能力失效则停止整个 Worker（进程非零退出）。
- complete 网络失败先查询任务状态确认，禁止盲目 fail 或重建输出版本。
- 临时目录在 finally 中清理；租约与心跳的上下文由 `m_mtx_heartbeat` 保护。
"""

from __future__ import annotations

import hashlib
import logging
import math
import shutil
import tempfile
import threading
import time
import uuid
from pathlib import Path
from typing import Any, Dict, List, Optional

from sp_client.client import StorageClient
from sp_client.errors import SpConflictError, SpError

from . import __version__, input_plan
from .api import TaskApiError, TaskClient
from .capabilities import build_capabilities
from .session import SessionManager
from .converters import (Converter, ConverterError, _find_carry_source,
                         _single_target_episode, get_converter,
                         k_online_feedback_marker_key,
                         k_online_feedback_marker_schema_version,
                         k_online_feedback_source_schema_tag,
                         k_online_feedback_source_schema_tag_value)
from .sandbox import (WorkerSandboxError, converter_spec, ensure_isolation_ready,
                      harden_parent_process, k_default_timeout_seconds,
                      k_preview_converter_name,
                      run_converter_in_subprocess, run_planner_in_subprocess)

logger = logging.getLogger("sp_worker")

# 新版质检任务在顶层冻结的字段：模式、配置引用与运行身份。
#
# 冻结位置见 docs/ai-annotation-qc-p1-p2-implementation-plan.md §4.2/§5.1。转换器与
# QC 管线只从这组键取值：环境变量或帧内容都不能决定报告格式，否则同一任务在不同
# Worker 上会产出不同 schema 的产物。旧任务没有这些键。`raw_digest` 与
# `annotation_version` 是提交时的输入事实，任务带下发就直接采信；缺省由转换上下文补。
k_quality_task_fields = (
    "quality_mode",
    "quality_config_id",
    "quality_config_digest",
    "quality_report_schema_version",
    "quality_generation",
    "quality_attempt",
    "raw_digest",
    "annotation_version",
)

# 进度区间划分（百分比）：下载 0–40、转换 40–50、上传 50–95、发布 95–100。
k_download_share = 40
# 两阶段输入：phase-A 占下载区间的前半，计划条目下载占后半，合计仍在 0–40。
k_plan_phase_a_share = k_download_share // 2
k_convert_share = 10
k_upload_share = 45
k_publish_share = 5

# 程序会话默认绝对寿命（秒）：与 sp_client 的 1 小时会话一致。
k_session_seconds_default = 3600.0
# 会话续期余量：转换超时之外再留出的登录与传输缓冲。
k_session_refresh_margin_seconds = 120.0
# 空闲轮询时主动续期的上限：不能要求会话覆盖整段转换超时（默认会话本身只有 1 小时，
# 而转换超时可达 1 小时）；否则每次空轮询都会登录一次。长任务中途由 401 续期路径兜底。
k_session_proactive_max_seconds = 600.0
# 租约余量上限：心跳超过（剩余租约 − 余量）未成功、或发布前剩余租约不足即中止。
k_lease_abort_margin_seconds = 30.0
k_publish_lease_margin_ms = 30_000.0
# 心跳连续失败上限：单次网络抖动或 5xx 不代表租约 hold 不住，连续失败或租约临期才中止。
k_heartbeat_max_consecutive_failures = 3
# 停止心跳时等待心跳线程退出的上限（秒）。心跳请求可能卡在网络上超过该上限，此时
# join 超时是正常路径而非异常：迟到的响应由任务代际判定丢弃。
k_heartbeat_stop_join_seconds = 5.0
# QC Worker 就绪心跳：默认 31s，且不得比 30s 更频繁。独立于任务租约心跳；服务端
# 持久化登记以 30s 含界节奏裁决，客户端只按不更快的周期发送。
k_qc_readiness_heartbeat_seconds = 31.0
k_qc_readiness_heartbeat_min_seconds = 30.0
# 就绪心跳的独立请求超时：停止 Worker 时不能因该请求阻塞主循环或关闭。
k_qc_readiness_request_timeout_seconds = 5.0


def is_qc_readiness_heartbeat_enabled(str_env_value: str,
                                      b_has_program_login: bool) -> bool:
    """就绪心跳是否启用。

    Args:
        str_env_value: `SP_QC_READINESS_HEARTBEAT` 原值。
        b_has_program_login: 是否具备用户名/密码程序登录与续期回调。

    Returns:
        仅当显式 `1` 且具备程序登录时为 True。旧项目 Token、专用 AI 凭据或静态令牌
        不满足该前提，不能启用就绪心跳。
    """
    return str_env_value == "1" and bool(b_has_program_login)


def _validated_converter_output(path_local: Path, path_output_root: Path) -> Path:
    """把转换器返回的产物路径校验成 output 工作目录内的普通文件。

    Args:
        path_local: 转换器返回的 `local_path`。
        path_output_root: 本次转换的 output 工作目录。

    Returns:
        解析后的真实路径。

    Raises:
        ConverterError: 路径是符号链接、解析后越出工作目录、不是普通文件或不可读。

    Note:
        `local_path` 由不可信子进程返回，不能当可信路径用：否则被攻破的插件可以让父
        Worker 把 `/etc/passwd` 或其它同 UID 文件上传到平台。校验用 realpath 而非字符串
        前缀，避免 `..` 与符号链接绕过。
    """
    path_root = path_output_root.resolve()
    path_candidate = Path(path_local)
    if path_candidate.is_symlink():
        raise ConverterError("转换产物不能是符号链接")
    try:
        path_real = path_candidate.resolve(strict=True)
        path_real.relative_to(path_root)
    except (FileNotFoundError, ValueError, OSError) as exc:
        raise ConverterError("转换产物路径越出 output 工作目录或文件不可读") from exc
    if not path_real.is_file() or path_real.is_symlink():
        raise ConverterError("转换产物必须是 output 工作目录内的普通文件")
    return path_real


def _frozen_quality_config(js_task: Dict[str, Any]) -> Any:
    """取任务冻结的质量配置正文：任务顶层优先，其次 `parameters`。

    Args:
        js_task: 领取到的任务对象。

    Returns:
        配置正文对象；两处都没有时返回 None。

    Note:
        正文原样透传，不在 Worker 侧补字段：缺失的正文要能被 QC 管线识别为旧契约
        0，补一份空对象会让它看起来像已冻结的配置。
    """
    v_top = js_task.get("quality_config")
    if v_top is not None:
        return v_top
    js_params = js_task.get("parameters")
    if isinstance(js_params, dict):
        v_nested = js_params.get("quality_config")
        if v_nested is not None:
            return v_nested
    return None


def _config_contract_version(js_task: Dict[str, Any], js_config: Any) -> str:
    """取配置契约版本：任务冻结值优先，其次正文声明，都没有按旧契约 0。"""
    str_task = str(js_task.get("config_contract_version") or "").strip()
    if str_task:
        return str_task
    try:
        from qc.config_contract import contract_version
    except ImportError:
        return "0"
    return contract_version(js_config)


def quality_task_parameters(js_task: Dict[str, Any]) -> Dict[str, Any]:
    """把新版质检任务顶层的冻结字段投影成转换参数。

    Args:
        js_task: 领取到的任务对象。

    Returns:
        待并入转换参数的键值；旧任务（没有 `quality_mode`）返回空字典。

    Note:
        - 模式、配置引用与运行身份在任务顶层冻结，转换器与 QC 管线只从这组键取值，
          不读环境变量，也不按帧内容推断模式。
        - 冻结配置正文（`quality_config`）从任务顶层或 `parameters` 原样透传；正文
          自带契约版本时由它派生 `config_contract_version`，不补默认字段。
        - 任务顶层带 `raw_digest` / `annotation_version` 时原样透传；报告输入摘要用
          它们，不另算一份。
        - 返回的 `worker_version` 是本进程版本，报告 `execution.worker_version` 用它；
          旧任务不注入，参数形状与旧路径逐键一致。
    """
    if not str(js_task.get("quality_mode") or ""):
        return {}
    js_out: Dict[str, Any] = {}
    for str_field in k_quality_task_fields:
        if str_field in js_task:
            js_out[str_field] = js_task[str_field]
    v_config = _frozen_quality_config(js_task)
    if v_config is not None:
        js_out["quality_config"] = v_config
    js_out["config_contract_version"] = _config_contract_version(js_task, v_config)
    js_out["project_id"] = str(js_task.get("project_id") or "")
    js_out["task_id"] = str(js_task.get("task_id") or "")
    js_out["worker_version"] = __version__
    return js_out


def supports_input_planning(converter) -> bool:
    """转换器是否实现了逐集输入规划。

    Args:
        converter: 转换器实例。

    Returns:
        True 表示 `plan_inputs` 是子类实现；基类默认实现（抛 NotImplementedError）返回
        False，任务因此退回一次下载的旧路径。

    Note:
        不能只看 `hasattr`：基类已定义该方法，方法身份必须与基类不同才算实现。
    """
    fn_plan = getattr(converter, "plan_inputs", None)
    if not callable(fn_plan):
        return False
    return getattr(type(converter), "plan_inputs", None) is not Converter.plan_inputs


def initial_download_entries(converter, v_entries: List[Dict[str, Any]],
                             js_parameters: Dict[str, Any]) -> List[Dict[str, Any]]:
    """第一阶段要下载的 Manifest 条目。

    Args:
        converter: 转换器实例。
        v_entries: 输入版本 Manifest 条目。
        js_parameters: 转换参数（含唯一目标 episode）。

    Returns:
        待下载条目，保持 Manifest 顺序。

    Note:
        `initial_input_paths` 返回 None 时回落到 `required_input_paths`；转换器两者都
        没有时下载全部条目（与旧行为一致）。返回空列表表示确实不需要下载任何输入。
    """
    v_paths = None
    fn_initial = getattr(converter, "initial_input_paths", None)
    if callable(fn_initial):
        v_paths = fn_initial(v_entries, js_parameters)
    if v_paths is None:
        if hasattr(converter, "required_input_paths"):
            v_paths = converter.required_input_paths(v_entries, js_parameters)
        else:
            return list(v_entries)
    set_paths = {str(str_path) for str_path in v_paths}
    return [js_entry for js_entry in v_entries
            if str(js_entry.get("path") or "") in set_paths]


def legacy_download_entries(converter, v_entries: List[Dict[str, Any]],
                            js_parameters: Dict[str, Any]) -> List[Dict[str, Any]]:
    """旧任务的一次性下载选择：`required_input_paths`，未实现时下载全部。

    Args:
        converter: 转换器实例。
        v_entries: 输入版本 Manifest 条目。
        js_parameters: 任务参数。

    Returns:
        待下载条目，保持 Manifest 顺序。

    Note:
        旧任务（没有冻结新版质检模式）不得走 phase-A：它们没有规划器补下 data/videos，
        只下元数据会让 QC 读不到帧。
    """
    if hasattr(converter, "required_input_paths"):
        set_required = {str(str_path) for str_path in
                        converter.required_input_paths(v_entries, js_parameters)}
        return [js_entry for js_entry in v_entries
                if str(js_entry.get("path") or "") in set_required]
    return list(v_entries)


def online_feedback_source_marker(info) -> Optional[Dict[str, Any]]:
    """从已发布源版本的 Manifest 标签生成线上反馈格式标记。

    Args:
        info: 固定输入版本信息。

    Returns:
        标记对象；源包没有 `kind=online_feedback_raw` 标签时返回 None。

    Note:
        只读服务端返回的 Manifest metadata，任务参数不能伪造该标记。标签声称是线上
        反馈原始包但字段不完整时仍返回标记（值为 None），交给转换器 fail closed。
    """
    js_manifest = getattr(info, "opt_manifest", None)
    if not isinstance(js_manifest, dict):
        return None
    js_metadata = js_manifest.get("metadata")
    js_tags = js_metadata.get("tags") if isinstance(js_metadata, dict) else None
    if not isinstance(js_tags, dict) or \
            js_tags.get("kind") != "online_feedback_raw" or \
            js_tags.get(k_online_feedback_source_schema_tag) != \
            k_online_feedback_source_schema_tag_value:
        return None
    return {
        "schema_version": k_online_feedback_marker_schema_version,
        "kind": "online_feedback_raw",
        "episode_id": js_tags.get("online_feedback_episode_id"),
        "raw_sha256": js_tags.get("online_feedback_raw_sha256"),
    }


def internal_source_parameters(js_parameters: Dict[str, Any],
                               info) -> Dict[str, Any]:
    """构造只供内部转换使用的来源参数。

    Args:
        js_parameters: 服务端任务下发的参数（可能含伪造的内部键）。
        info: 已固定的源版本信息。

    Returns:
        副本；先删除请求里的内部标记，再仅在源 Manifest 标签确认时重新写入。

    Note:
        `online_feedback_source` 不是公开任务参数；合法值只能由 runner 从已发布
        Manifest 生成，避免用户上传普通包时用保留路径冒充线上反馈原始包。
    """
    js_params = dict(js_parameters or {})
    js_params.pop(k_online_feedback_marker_key, None)
    js_marker = online_feedback_source_marker(info)
    if js_marker is not None:
        js_params[k_online_feedback_marker_key] = js_marker
    return js_params


def planner_parameters(js_params: Dict[str, Any]) -> Dict[str, Any]:
    """规划子进程需要的参数：去掉只给执行阶段用的审核快照等大字段。

    Args:
        js_params: 已并入来源绑定与冻结字段的转换参数。

    Returns:
        新字典；去除 `review_snapshots` / `review_snapshot_errors` /
        `annotator_by_episode` 三个父进程才用的大字段。

    Note:
        规划只读 `episodes` 与 `quality_config`；把整包审核快照写进参数文件既浪费磁盘，
        也把无关的审核数据带进第三方转换器子进程。
    """
    v_drop = ("review_snapshots", "review_snapshot_errors", "annotator_by_episode")
    return {str_key: v_value for str_key, v_value in js_params.items()
            if str_key not in v_drop}


def missing_planner_plan(n_target_episode: int) -> Dict[str, Any]:
    """构造“转换器未实现规划器”的空计划。

    Args:
        n_target_episode: 任务唯一目标 episode。

    Returns:
        `{episode_index, items, insufficient}`；insufficient 用 `input_plan_missing`
        标记逐集相机流不可用，执行阶段据此写覆盖与训练阻断。

    Note:
        只为“新模式但转换器不会规划”的任务保留失败可见性：不静默改回全量下载，
        也不把整包视频当作已下载。
    """
    return {
        "episode_index": int(n_target_episode),
        "items": [],
        "insufficient": [{
            "stream": "cameras",
            "code": "input_plan_missing",
            "reason": "转换器未实现两阶段输入规划，逐集相机视频未下载",
        }],
    }


class WorkerAborted(RuntimeError):
    """收到停止请求或租约丢失：放弃当前任务，服务端终态以其记录为准。"""


class WorkerRunner:
    """单进程 Worker：领取任务并跑完整条转换链路。

    一个实例同时只处理一个任务；心跳线程与任务上下文都是实例状态，不要并发调用
    `run_forever` 或 `_process`。
    """

    def __init__(self, str_endpoint: str, str_token: str, str_project: str,
                 str_worker_id: str = "", n_poll_seconds: float = 3.0,
                 n_lease_seconds_hint: int = 600,
                 n_convert_timeout_seconds: float = k_default_timeout_seconds,
                 n_preview_timeout_seconds: float = 0.0,
                 fn_refresh_session=None,
                 n_session_seconds: float = k_session_seconds_default,
                 b_qc_readiness_heartbeat: bool = False,
                 n_qc_readiness_heartbeat_seconds: float =
                 k_qc_readiness_heartbeat_seconds) -> None:
        """初始化端点、会话与心跳状态。

        Args:
            str_endpoint: 服务端地址，尾部 `/` 会被去掉。
            str_token: 初始令牌；后续由会话对象替换。
            str_project: 项目名，数据面按它取版本。
            str_worker_id: Worker 标识；空串时生成带随机后缀的默认值。
            n_poll_seconds: 空队列时的轮询间隔，下限 0.5 秒。
            n_lease_seconds_hint: 租约长度提示（秒），只用于推算初始心跳周期；
                真正处理任务时按服务端返回的 `lease_expires_ms` 重算。
            n_convert_timeout_seconds: 转换硬超时（秒），下限 1 秒。
            n_preview_timeout_seconds: 预览转换的专用超时（秒）；<=0 时回落通用超时。
            fn_refresh_session: 401 时的重新登录回调，返回新令牌；None 表示不支持续期。
            n_session_seconds: 程序会话绝对寿命（秒），下限 60 秒。
            b_qc_readiness_heartbeat: 是否启用独立 QC 就绪心跳；只有显式 opt-in 且
                具备程序登录续期回调时生效。
            n_qc_readiness_heartbeat_seconds: 就绪心跳周期；下限 30 秒，默认 31 秒。
        """
        self.m_str_endpoint = str_endpoint.rstrip("/")
        self.m_str_token = str_token
        self.m_str_project = str_project
        self.m_str_worker_id = str_worker_id or f"worker-{uuid.uuid4().hex[:12]}"
        self.m_n_poll_seconds = max(0.5, n_poll_seconds)
        # 转换硬超时（§4.3：只有"退出码成功且未超时"才允许自动发布）。
        self.m_n_convert_timeout_seconds = max(1.0, float(n_convert_timeout_seconds))
        # §3.2：预览转换可用专用超时（>0 时对 lerobot-v3-preview 生效，否则回落通用超时）。
        self.m_n_preview_timeout_seconds = max(0.0, float(n_preview_timeout_seconds))
        # 初始心跳周期取租约提示的 1/3（§4.1）。真正处理任务时会用服务端返回的
        # lease_expires_ms 重算（见 _heartbeat_seconds_for_task）：Worker 不能假定服务端
        # CONVERSION_LEASE_SECONDS 的默认值。
        self.m_n_lease_seconds_hint = max(1, int(n_lease_seconds_hint))
        self.m_n_heartbeat_seconds = max(1.0, self.m_n_lease_seconds_hint / 3.0)
        # 会话续期回调：程序会话默认 1 小时过期，长期运行的 Worker 必须在 401 时重新登录
        # 并重选项目，否则会永久停在“领取失败”循环。回调返回新令牌；不可用时保持原令牌。
        self.m_fn_refresh_session = fn_refresh_session
        # 任务面与数据面共用一个有锁的会话对象：同一旧令牌的并发 401 只登录一次，其余请求
        # 等待后复用新令牌；令牌按请求现取，不在客户端里缓存副本。会话寿命与签发时刻也
        # 由它维护，claim 前的主动续期据此判断。
        self.m_n_session_seconds = max(60.0, float(n_session_seconds))
        self.m_session = SessionManager(
            str_endpoint, str_token, str_project, fn_login=self._login_session,
            n_session_seconds=self.m_n_session_seconds)
        self.m_str_token = self.m_session.token()
        # TaskClient 注入令牌 provider/refresher：任意接口收到 401 时续期并重放一次，
        # 避免任务进行中会话过期后心跳/complete/fail 全部 401。
        self.m_tasks = TaskClient(str_endpoint, str_token,
                                  fn_token_provider=self.m_session.token,
                                  fn_token_refresher=self.m_session.refresh)
        self.m_b_stop = threading.Event()
        # 独立 QC 就绪心跳：仅显式 opt-in 且存在程序会话续期回调时启用。使用独立
        # TaskClient，避免与任务面并发刷新时共用同一个本地令牌副本；SessionManager
        # 仍是唯一令牌来源。停止时只发信号，不等待网络请求。
        self.m_b_qc_readiness_heartbeat = bool(
            b_qc_readiness_heartbeat and self.m_fn_refresh_session is not None)
        self.m_n_qc_readiness_heartbeat_seconds = max(
            k_qc_readiness_heartbeat_min_seconds,
            float(n_qc_readiness_heartbeat_seconds))
        self.m_ev_qc_readiness_stop = threading.Event()
        self.m_b_qc_readiness_unsupported = False
        self.m_str_qc_readiness_last_reason = ""
        self.m_thread_qc_readiness = threading.Thread(target=lambda: None, daemon=True)
        self.m_qc_readiness_tasks: Optional[TaskClient] = None
        if self.m_b_qc_readiness_heartbeat:
            self.m_qc_readiness_tasks = TaskClient(
                str_endpoint, str_token,
                n_timeout=k_qc_readiness_request_timeout_seconds,
                fn_token_provider=self.m_session.token,
                fn_token_refresher=self.m_session.refresh)
        # 当前任务的心跳状态（_start_heartbeat/_stop_heartbeat 维护）。
        self.m_str_current_task = ""
        self.m_n_last_progress = 0
        self.m_b_abort = threading.Event()
        self.m_b_stop_heartbeat = threading.Event()
        # 进度变化唤醒：租约 600s 时心跳周期是 200s，若只在周期到点才上报，
        # 60s 的转换任务全程显示 0%。进度变化时立即唤醒心跳线程发一次。
        self.m_ev_progress = None  # type: ignore[assignment]
        # 上次成功续租的本机单调时刻（租约丢失的本地判据）。
        self.m_tp_last_ok = 0.0
        # 最近一次由服务端确认的租约剩余长度（秒），用于 _check_abort 与发布前判据。
        self.m_n_lease_remaining_seconds = 0.0
        # 该值是否来自服务端租约字段（claim/心跳）。旧服务端不给字段时为 False：
        # 发布 guard 不得把本地提示的默认租约当成服务端确认结果。
        self.m_b_lease_known = False
        # 最近一次 claim 请求的发出时刻（单调钟）：领取响应里的剩余按请求发出时刻
        # 初始化，网络与处理耗时只会让确认截止更保守。
        self.m_tp_claim_sent = 0.0
        # 任务代际：每次 _start_heartbeat / _stop_heartbeat 递增。心跳线程在每次网络返回
        # 后与每个异常分支里都要复查它：请求可能阻塞超过 join 上限，迟到响应只能作用于
        # 发请求时的任务，不能改写下一个任务的 abort / 租约 / 进度状态。
        self.m_n_task_generation = 0
        # 心跳上下文的唯一互斥量：任务代际、当前任务、abort/stop 事件、进度与租约基准
        # （m_tp_last_ok / m_n_lease_remaining_seconds）都由它保护。核对代际与写入租约
        # 必须在同一个临界区，否则检查通过后被调度出去、下一个任务已初始化，旧线程仍会
        # 把新任务的租约写成旧值。join 不得持此锁。
        self.m_mtx_heartbeat = threading.Lock()
        self.m_thread_heartbeat = threading.Thread(target=lambda: None, daemon=True)

    def stop(self) -> None:
        """收到 SIGTERM/SIGINT：停止领新任务，并取消在飞转换。

        Note:
            只置 `m_b_stop` 不够：转换子进程只看 `m_b_abort`（`_cancelled` 与
            `_check_abort` 的判据），否则停止请求要等硬超时才生效，停机期间还继续占用
            租约与 CPU。置 abort 后转换进程组被 killpg，转换以取消结束，服务端按停止
            语义记 CANCELED。
        """
        self.m_b_stop.set()
        # 就绪心跳只发停止信号，不做网络 join：关闭时不能等待独立心跳请求。
        self.m_ev_qc_readiness_stop.set()
        # 与心跳上下文切换、租约写入同一把锁：stop() 不能与“核对代际 + 写租约”交错。
        with self.m_mtx_heartbeat:
            self.m_b_abort.set()

    @property
    def m_tp_session_issued(self) -> float:
        """会话签发时刻（单调钟）。

        Note:
            读写都落在会话对象上，便于测试与诊断；会话是否过期以它为准，不看本地墙钟。
        """
        return self.m_session.m_tp_issued

    @m_tp_session_issued.setter
    def m_tp_session_issued(self, n_value: float) -> None:
        """覆盖签发时刻（单调钟秒），供测试构造临期会话。"""
        self.m_session.m_tp_issued = float(n_value)

    def _login_session(self) -> str:
        """登录并绑定项目；由会话对象在锁外调用，未配置回调时返回空串。"""
        if self.m_fn_refresh_session is None:
            return ""
        return self.m_fn_refresh_session() or ""

    def _refresh_session(self) -> bool:
        """重新登录并重选项目。

        Returns:
            续期成功为 True；会话对象未拿到新令牌为 False（沿用旧令牌）。
        """
        str_token = self.m_session.refresh()
        if not str_token:
            return False
        self.m_str_token = self.m_session.token()
        logger.info("会话已续期（Worker %s）", self.m_str_worker_id)
        return True

    def _refresh_token_for_client(self) -> str:
        """旧 provider 语义的兼容入口：续期成功返回新令牌，否则空串。"""
        if not self._refresh_session():
            return ""
        return self.m_str_token

    def _session_remaining_seconds(self) -> float:
        """程序会话剩余寿命（秒）；会话从签发起绝对过期，按签发时刻推算。"""
        return self.m_session.session_remaining_seconds()

    def _session_refresh_need_seconds(self) -> float:
        """空闲轮询时主动续期所需的会话剩余阈值（秒）。

        Returns:
            转换超时与传输余量之和，但不高于 `k_session_proactive_max_seconds`，也不
            高于会话估算寿命的一半。上限保证默认 1 小时会话在长任务配置下不会每次空
            轮询都立即续期；长任务中途仍由 401 续期路径处理。

        Note:
            只用于 claim 前的空闲轮询。领取到任务后不再按整段转换超时要求会话，避免
            把“任务需要多久”与“会话还能活多久”混为一谈。
        """
        n_needed = self.m_n_convert_timeout_seconds + k_session_refresh_margin_seconds
        n_cap = min(k_session_proactive_max_seconds,
                    max(1.0, self.m_n_session_seconds / 2.0))
        return min(n_needed, n_cap)

    def _refresh_session_if_needed(self, n_needed_seconds: float) -> None:
        """claim 前主动续期：剩余寿命不足以覆盖本轮预估时先续期。

        Args:
            n_needed_seconds: 本轮需要的会话剩余秒数。

        Note:
            续期失败不阻断本轮：沿用旧令牌，claim 若仍 401 会再走一次刷新路径。
        """
        self.m_session.refresh_if_needed(n_needed_seconds)
        self.m_str_token = self.m_session.token()

    def _claim_next_task(self) -> Optional[Dict[str, Any]]:
        """领取下一个任务，并声明本进程当前能力。

        Returns:
            任务对象；队列为空时为 None。

        Raises:
            TaskApiError: 领取失败；错误语义与 `TaskClient.claim` 一致。

        Note:
            能力每次领取现构造，不缓存：同一进程内 `SP_QC_MM_MODE` 与注册表都可能变化，
            缓存会让声明与实现脱节。
            发出时刻在请求前记录：领取响应里的租约剩余以该更早时刻为锚点初始化为
            本机单调截止，网络与处理耗时只会让截止更保守。
        """
        self.m_tp_claim_sent = time.monotonic()
        return self.m_tasks.claim(self.m_str_worker_id, build_capabilities())

    def run_forever(self) -> None:
        """建立沙箱后进入领取循环，直到 `stop()` 或沙箱能力失效。

        Raises:
            WorkerSandboxError: 启动探测失败，或运行中隔离失效。此时置停止标志并向上
                传播，进程非零退出，由外部守护决定是否重启。
        """
        # 严格沙箱启动序列（D7）：先保护父进程、再探测隔离能力，最后才进入领取循环。
        # 嵌入方必须在读取凭据前自己调用 harden_parent_process；这里只做兜底与能力检查，
        # 不声称能消除此前已经发生的暴露窗口。探测失败即抛出，不领取任何任务。
        harden_parent_process()
        ensure_isolation_ready()
        logger.info("Worker %s 启动: endpoint=%s project=%s",
                    self.m_str_worker_id, self.m_str_endpoint, self.m_str_project)
        self._start_qc_readiness_heartbeat()
        try:
            self._run_claim_loop()
        finally:
            self._stop_qc_readiness_heartbeat()

    def _run_claim_loop(self) -> None:
        """领取/处理循环；停止或沙箱失效时退出。"""
        while not self.m_b_stop.is_set():
            # 领取前先看会话是否临近过期。主动续期阈值必须封顶：若要求会话覆盖整段
            # 转换超时，默认 1 小时会话在空轮询时每轮都会登录（长任务配置下持续抖动）。
            # 长任务自身中途由现有 401 续期路径兜底，不靠空轮询反复延长会话。
            self._refresh_session_if_needed(self._session_refresh_need_seconds())
            try:
                task = self._claim_next_task()
            except TaskApiError as exc:
                # 401：程序会话过期。重新登录并重选项目后重试，避免长期运行的
                # Worker 在会话过期后永久停止领取任务。
                if exc.n_status == 401 and self._refresh_session():
                    continue
                logger.warning("领取任务失败：%s", exc)
                self.m_b_stop.wait(self.m_n_poll_seconds)
                continue
            if task is None:
                self.m_b_stop.wait(self.m_n_poll_seconds)
                continue
            try:
                self._process(task)
            except WorkerSandboxError as exc:
                # 沙箱能力中途失效（Landlock 建立失败、隔离启动失败）：这不是单个任务的
                # 错，逐个 _fail 只会把队列一条条毒化，还让 Worker 留在“以为隔离已生效”
                # 的状态。置停止标志并向上传播，进程非零退出，由 systemd 判定是否重启。
                logger.error("任务 %s 的转换隔离失效，停止 Worker（不逐个失败任务）：%s",
                             task.get("task_id"), exc)
                self.m_b_stop.set()
                raise
            except WorkerAborted as exc:
                logger.warning("任务 %s 中止：%s", task.get("task_id"), exc)
                self._fail(str(task.get("task_id")), str(exc))
            except Exception as exc:
                logger.error("任务 %s 处理失败：%s", task.get("task_id"), exc)
                # 失败必须回报（§7）：否则任务只能等租约回收。
                self._fail(str(task.get("task_id")), f"{type(exc).__name__}: {exc}")
            self.m_b_stop.wait(0.2)

    # ------------------------------------------------------------------

    def _convert_timeout_for(self, str_converter_name: str) -> float:
        """该转换器应使用的硬超时（秒，§3.2）。

        Args:
            str_converter_name: 转换器名。

        Returns:
            预览转换器且配了专用超时时返回专用值，其余返回通用超时。
        """
        if str_converter_name == k_preview_converter_name and self.m_n_preview_timeout_seconds > 0:
            return self.m_n_preview_timeout_seconds
        return self.m_n_convert_timeout_seconds

    def _process(self, js_task: Dict[str, Any]) -> None:
        """跑完单个任务：下载、转换、上传、发布、回报。

        Args:
            js_task: 服务端返回的任务对象，需 `task_id`、`converter`、
                `source_package_id`、`source_version`。

        Raises:
            WorkerAborted: 收到停止请求，或本地租约截止。
            WorkerSandboxError: 转换隔离失效；向上抛给 run_forever 停止整个 Worker。

        Note:
            失败路径统一走 `_fail` 回报，`WorkerSandboxError` 例外：它不回报 fail，
            避免毒化队列。临时目录（state、work）都在 finally 中删除。
        """
        str_task_id = str(js_task["task_id"])
        # 领取成功即启动心跳：get_version、审核快照、标注者查询等预读以及任何早退
        # 清理都必须在租约覆盖之下；心跳线程首轮立即续租，不等待第一个周期。
        self.m_n_heartbeat_seconds = self._heartbeat_seconds_for_task(js_task)
        n_claim_sent = self.m_tp_claim_sent
        # 该锚点属于本次领取；消费后清空，避免直接调用 _process 的嵌入方/测试复用旧值。
        self.m_tp_claim_sent = 0.0
        self._start_heartbeat(str_task_id, js_task, opt_tp_sent=n_claim_sent or None)
        try:
            self._process_claimed(js_task)
        finally:
            self._stop_heartbeat()

    def _process_claimed(self, js_task: Dict[str, Any]) -> None:
        """在当前任务的心跳覆盖下执行预读、转换、发布与回报。

        Args:
            js_task: 服务端返回的任务对象。

        Note:
            调用方 `_process` 在进入本方法前已启动心跳，并在返回（含异常/早退）后
            统一停止；因此本方法内部的 `_fail` 早退不需要再管理租约。
        """
        str_task_id = str(js_task["task_id"])
        str_converter_name = str(js_task["converter"])
        js_parameters = js_task.get("parameters") or {}
        str_source_package = str(js_task["source_package_id"])
        n_source_version = int(js_task["source_version"])
        try:
            converter = get_converter(str_converter_name)
        except ConverterError as exc:
            self._fail(str_task_id, str(exc))
            return

        # 恢复状态放独立临时目录，任务结束统一清理：写 /var/lib/sp-worker 会让长期运行
        # 持续占用 inode。
        path_state = Path(tempfile.mkdtemp(prefix="sp-worker-state-"))
        try:
            # 固定输入版本：处理开始时解析一次快照（§6.3）。
            # 数据面与任务面共用同一个会话对象：令牌按请求现取，401 时由它决定续期，
            # 因此长转换期间会话被续期后数据请求自动跟上，而不是继续用旧令牌。
            with StorageClient(self.m_str_endpoint, self.m_session.token(),
                               str_project=self.m_str_project,
                               path_state_dir=str(path_state),
                               opt_token_provider=self.m_session.token,
                               opt_token_refresher=self.m_session.refresh) as client:
                path_work = Path(tempfile.mkdtemp(prefix=f"sp-worker-{str_task_id[:8]}-"))
                try:
                    try:
                        info = client.get_version(str_source_package, n_source_version)
                    except SpError as exc:
                        self._fail(str_task_id, f"输入版本不可访问：{exc}")
                        return
                    if info.str_state != "PUBLISHED" or not info.opt_manifest:
                        self._fail(str_task_id, f"输入版本状态不可转换：{info.str_state}")
                        return
                    v_entries = info.opt_manifest.get("entries") or []
                    # 转换器需要来源信息写入预览索引（§3.2）。内部线上反馈标记只从
                    # 已发布 Manifest 标签生成，任务参数里的同名字段先被移除。
                    js_params = internal_source_parameters(js_parameters, info)
                    # 来源绑定由已固定的版本快照提供，不能接受任务参数覆盖。QC 的
                    # 服务端核验还要求 index.source.manifest_digest 精确匹配源版本。
                    js_params["source_package_id"] = str_source_package
                    js_params["source_version"] = n_source_version
                    js_params["manifest_digest"] = info.opt_manifest_digest
                    # 新版质检任务的身份与冻结配置随任务顶层下发（§4.2/§5.1）：转换器与
                    # QC 管线按同一组字段写报告；旧任务不注入，参数形状保持原样。
                    js_params.update(quality_task_parameters(js_task))
                    # 两阶段输入（docs/ai-annotation-qc-input-plan.md）：只有冻结了新
                    # 版质检模式的任务才走 phase-A + 规划；旧任务保持一次下载。
                    b_frozen = bool(js_params.get("quality_mode"))
                    b_plan = b_frozen and supports_input_planning(converter)
                    n_target_episode: Optional[int] = None
                    if b_frozen:
                        n_target_episode = _single_target_episode(js_parameters)
                        if n_target_episode is None:
                            self._fail(str_task_id, "输入规划需要任务指定唯一目标 episode")
                            return
                    # QC 快照（§11.2/§11.5）：审核记录权威存引擎状态，QC 包内只是经 API
                    # 读取后导出的快照。转换器在沙箱子进程内不能访问 API，因此在父进程
                    # 先按（源包, episode）读取，随参数传入；读取失败不阻断 QC（快照非权威）。
                    if str_converter_name == "lerobot-event-qc":
                        if not info.opt_manifest_digest:
                            self._fail(str_task_id, "已发布输入版本缺少 manifest_digest，不能绑定 QC 来源")
                            return
                        # 预读本身可能跨多集/多次网络请求：进入扫描前与每次请求后都要
                        # 检查本地中止/租约截止，租约已丢失就不要再继续读或准备发布。
                        self._check_abort()
                        js_review_snapshots, js_review_errors = self._fetch_review_snapshots(
                            client, str_source_package, v_entries)
                        js_params["review_snapshots"] = js_review_snapshots
                        js_params["review_snapshot_errors"] = js_review_errors
                        self._check_abort()
                        # 抽检报表按（任务 × 机器人 × 操作员）分层（§10.2）：操作员=
                        # 该 episode 最近一次提交的标注者，经按 episode 列状态的接口取。
                        js_params["annotator_by_episode"] = self._fetch_annotators(
                            client, str_source_package)
                        self._check_abort()

                    # 心跳已由 _process 入口启动并覆盖整段任务，此处直接执行主体。
                    # 取消检查回调：SDK 分片/字节块之间调用，进度回调抛 JobCanceled
                    # 语义的 WorkerAborted，实现传输中途可取消（§4.2 停止请求）。
                    def _cancelled() -> bool:
                        """是否已请求停止；供 SDK 进度回调在分片之间调用。"""
                        return self.m_b_abort.is_set()

                    # 1) 下载固定输入（0-40%）：两阶段任务只下载 phase-A，计划条目
                    # 在规划校验后补下；旧任务仍由 required_input_paths 一次选定。
                    path_input = path_work / "input"
                    if b_frozen:
                        v_download = initial_download_entries(
                            converter, v_entries, js_params)
                    else:
                        # 旧任务没有规划器补下其余输入：保持一次下载的旧行为。
                        v_download = legacy_download_entries(
                            converter, v_entries, js_params)
                    js_limits: Dict[str, Any] = {}
                    n_phase_a_bytes = 0
                    if b_frozen:
                        try:
                            js_limits = input_plan.plan_limits()
                        except input_plan.InputPlanError as exc:
                            self._fail(str_task_id, f"输入规划配置不合法：{exc}")
                            return
                        n_phase_a_bytes = sum(int(e.get("size") or 0)
                                              for e in v_download)
                        if n_phase_a_bytes > js_limits["max_bytes"]:
                            self._fail(
                                str_task_id,
                                f"输入下载预算超限：固定输入 {n_phase_a_bytes} 字节"
                                f" 超过 SP_QC_MAX_DOWNLOAD_BYTES="
                                f"{js_limits['max_bytes']}")
                            return
                    self._download_entries(
                        client, str_task_id, v_download, path_input, 0,
                        k_plan_phase_a_share if b_plan else k_download_share,
                        _cancelled)

                    # 1b) 规划并下载计划条目（仍在 0-40%）：规划在无网络子进程内完成，
                    # 父进程校验通过后才下载；任何异常都按任务失败处理，不降级全量下载。
                    if b_frozen:
                        if b_plan:
                            self._heartbeat(str_task_id, k_plan_phase_a_share)
                            try:
                                harden_parent_process()
                                js_plan = run_planner_in_subprocess(
                                    str_converter_name, v_entries, path_input,
                                    planner_parameters(js_params), path_work,
                                    d_timeout_seconds=js_limits["timeout_seconds"],
                                    js_spec=converter_spec(converter),
                                    fn_cancel=_cancelled)
                            except WorkerSandboxError:
                                # 隔离失效不是任务失败，交给 run_forever 停 Worker。
                                raise
                            except ConverterError as exc:
                                self._fail(str_task_id, f"输入规划失败：{exc}")
                                return
                            try:
                                input_plan.validate_plan(
                                    v_entries, js_plan, n_target_episode,
                                    js_params.get("quality_config") or {}, js_limits)
                                v_plan_entries = [
                                    js_entry for js_entry in
                                    input_plan.planned_entries(v_entries, js_plan)
                                    if str(js_entry.get("path") or "")
                                    not in {str(e.get("path") or "")
                                            for e in v_download}]
                            except input_plan.InputPlanError as exc:
                                self._fail(str_task_id, f"输入计划不合法：{exc}")
                                return
                            n_total_bytes = n_phase_a_bytes + sum(
                                int(e.get("size") or 0) for e in v_plan_entries)
                            if n_total_bytes > js_limits["max_bytes"]:
                                self._fail(
                                    str_task_id,
                                    f"输入下载预算超限：固定输入与计划合计 "
                                    f"{n_total_bytes} 字节超过 "
                                    f"SP_QC_MAX_DOWNLOAD_BYTES="
                                    f"{js_limits['max_bytes']}")
                                return
                            self._download_entries(
                                client, str_task_id, v_plan_entries, path_input,
                                k_plan_phase_a_share, k_download_share, _cancelled)
                        else:
                            js_plan = missing_planner_plan(n_target_episode)
                        js_params["input_plan"] = js_plan
                    self._heartbeat(str_task_id, k_download_share)

                    # 2) 转换（40-50%）：转换子进程不提供细粒度进度，
                    # 进入转换即上报 50%，避免下载完成后长时间停在 40%。
                    self._check_abort()
                    self._heartbeat(str_task_id, k_download_share + k_convert_share)
                    path_output = path_work / "output"
                    # 转换启动前再次核验父进程保护状态（D7）：不经 run_forever 的路径
                    # （测试/嵌入方直接调 _process）也不能带着未保护的父进程启动第三方
                    # 转换器；这里失败即抛，任务走既有失败回报。沙箱内部还会再核验一次。
                    harden_parent_process()
                    try:
                        # 转换在可杀死的子进程中执行并施加硬性超时（§4.3、§7）：
                        # 挂死的转换器必须被终止，否则心跳会一直续租、租约回收永不
                        # 生效，任务永久 RUNNING。转换运行期间轮询取消请求，
                        # 命中即终止子进程（心跳线程仍续租到进程真正退出）。
                        v_output = run_converter_in_subprocess(
                            str_converter_name, v_entries, path_input, path_output,
                            js_params, path_work,
                            d_timeout_seconds=self._convert_timeout_for(str_converter_name),
                            js_spec=converter_spec(converter),
                            fn_cancel=_cancelled)
                    except WorkerSandboxError:
                        # 隔离失效不是任务失败：不回报 fail（会毒化队列），交给
                        # run_forever 记录错误、置停止标志并向上传播，让 Worker
                        # 以非零退出被 systemd 重启。
                        raise
                    except ConverterError as exc:
                        self._fail(str_task_id, str(exc))
                        return
                    self._heartbeat(str_task_id, k_download_share + k_convert_share)

                    # 3) 上传转换产物（50-95%）；carry 条目直接引用原 Blob
                    self._check_abort()
                    v_manifest_entries: List[Dict[str, Any]] = []
                    n_upload_done = 0
                    n_upload_total = sum(1 for item in v_output if item["source"] == "converted")
                    for item in v_output:
                        self._check_abort()
                        if item["source"] == "carry":
                            # 按 source_path（转换器声明的源路径）或 blob_id 回指输入
                            # 条目：源 HDF5 可能不在 hdf5/ 下（episode_386.hdf5、
                            # raw/ep.hdf5），改写后的 path 与原路径不同。找不到时给
                            # 可读的 ConverterError，不让 StopIteration 冒到任务错误里。
                            js_src = self._find_source_entry(v_entries, item)
                            # carry 的路径可以由转换器改写（例如 hdf5/{basename}），但
                            # Blob 身份不能改写：否则不可信子进程能把一个合法源路径绑到
                            # 同项目的另一个 Blob，发布出与输入血缘不一致的 Manifest。
                            str_source_blob = str(js_src.get("blob_id") or "")
                            if not str_source_blob or str(item.get("blob_id") or "") != str_source_blob:
                                raise ConverterError(
                                    f"carry 条目的 Blob 身份与源 Manifest 不一致："
                                    f"{item.get('path')}"
                                )
                            v_manifest_entries.append(
                                {"path": item["path"], "role": item["role"],
                                 "blob_id": str_source_blob, "size": js_src.get("size"),
                                 "sha256": js_src.get("sha256")})
                            continue
                        # 上传幂等键带本地文件内容摘要：只按 task+path 组键时，重跑的
                        # 产物字节若不同（视频编码器线程、时间基），会命中旧幂等记录
                        # 并被判 409 idempotency_conflict。
                        path_local = _validated_converter_output(
                            Path(item["local_path"]), path_output)
                        str_file_digest = _file_sha256(path_local)
                        str_upload_key = (
                            f"conv-{str_task_id[:16]}-{str_file_digest[:16]}-"
                            f"{hashlib.sha256(item['path'].encode()).hexdigest()[:16]}")
                        n_file_index = n_upload_done
                        n_file_total = n_upload_total

                        def _on_upload(n_part_done, n_part_total,
                                       n_index=n_file_index, n_total_files=n_file_total):
                            """把单文件上传进度映射到任务的 50–95% 区间并顺带检查取消。

                            Args:
                                n_part_done: 本文件已传字节数。
                                n_part_total: 本文件总字节数；<=0 时按 0 处理。
                                n_index: 本文件在待传列表里的下标。
                                n_total_files: 待传文件数。
                            """
                            _check_cancel_progress(_cancelled)
                            d_frac = (n_index + (n_part_done / n_part_total
                                                 if n_part_total > 0 else 0.0)) \
                                / max(1, n_total_files)
                            self._heartbeat(
                                str_task_id,
                                k_download_share + k_convert_share
                                + int(d_frac * k_upload_share))

                        blob = client.upload_file(
                            path_local,
                            opt_idempotency_key=str_upload_key,
                            fn_progress=_on_upload)
                        n_upload_done += 1
                        self._heartbeat(
                            str_task_id,
                            k_download_share + k_convert_share +
                            int(n_upload_done * k_upload_share / max(1, n_upload_total)))
                        v_manifest_entries.append(
                            {"path": item["path"], "role": item["role"],
                             "blob_id": blob.str_blob_id, "size": blob.n_size,
                             "sha256": blob.str_sha256})

                    # 4) 自动发布（95-100%）：新包 + source 引用（§4.3）
                    self._check_abort()
                    self._heartbeat(str_task_id, k_download_share + k_convert_share +
                                    k_upload_share)
                    # Manifest 请求条目只允许 path/role/blob_id（§2.2：
                    # size/sha256 由服务端按 Blob 属性附加，调用方不可提交）。
                    v_request_entries = [
                        {"path": e["path"], "role": e["role"], "blob_id": e["blob_id"]}
                        for e in v_manifest_entries]
                    js_result = self._publish_output(
                        client, converter, str_source_package, n_source_version,
                        info, v_request_entries, js_parameters)
                    self._heartbeat(str_task_id, 100)
                    # 5) 回报完成；网络失败时查询任务状态确认（§7 禁止盲目重建）。
                    self._complete_task(str_task_id, converter, js_result)
                finally:
                    shutil.rmtree(path_work, ignore_errors=True)
        finally:
            shutil.rmtree(path_state, ignore_errors=True)

    @staticmethod
    def _find_source_entry(v_entries: List[Dict[str, Any]],
                           js_item: Dict[str, Any]) -> Dict[str, Any]:
        """把 carry 条目回指到输入 Manifest 条目。

        Args:
            v_entries: 输入版本的 Manifest 条目。
            js_item: 转换器返回的 carry 条目。

        Returns:
            对应的输入条目。

        Raises:
            ConverterError: 按 `source_path` 与 `blob_id` 都定位不到。

        Note:
            carry 路径可能被改写成 `hdf5/{basename}`，不能用改写后的 path 比对输入。
            实现委托给 converters，便于单测。
        """
        return _find_carry_source(v_entries, js_item)

    def _confirm_complete_persisted(self, str_task_id: str,
                                    js_result: Dict[str, Any]) -> bool:
        """complete 结果不明时读回任务，确认本次结果是否已持久化。

        Args:
            str_task_id: 任务 ID。
            js_result: 本 Worker 已发布的结果，含 `package_id` 与 `version`。

        Returns:
            仅当任务为 `SUCCEEDED` 且包与版本都精确匹配时返回 True；查询失败或
            状态/结果不匹配返回 False。

        Note:
            只读确认，不调用 fail，也不根据 LOST 或查询失败推断租约归属。调用方
            在 False 时保持原状，交给后续租约/重跑流程。
        """
        try:
            js_task = self.m_tasks.get_task(str_task_id)
        except Exception as exc:  # noqa: BLE001
            logger.error("任务 %s 状态查询失败（%s）：不回报 fail，保持原状",
                         str_task_id, exc)
            return False
        if str(js_task.get("state")) == "SUCCEEDED" and \
                str(js_task.get("result_package_id")) == str(js_result["package_id"]) and \
                int(js_task.get("result_version") or -1) == int(js_result["version"]):
            logger.info("任务 %s 已 SUCCEEDED 且结果匹配（complete 结果已持久化），按成功处理",
                        str_task_id)
            return True
        logger.warning("任务 %s complete 未确认成功（state=%s）：不回报 fail，保持原状",
                       str_task_id, js_task.get("state"))
        return False

    def _complete_task(self, str_task_id: str, converter, js_result: Dict[str, Any]) -> None:
        """回报任务完成；失败时先查询任务状态再决定。

        Args:
            str_task_id: 任务 ID。
            converter: 转换器实例，用于填 `converter_version`。
            js_result: `_publish_output` 的结果，含 `package_id` 与 `version`。

        Note:
            complete 重试用尽或 5xx 时不能盲调 fail：输出版本可能已发布成功，只是报文
            丢失，把它标成 FAILED 会让已发布产物与任务记录自相矛盾。complete 返回 LOST
            也可能是原请求已成功、重试命中 409；两种形状都读回确认 SUCCEEDED 且结果
            匹配才按成功处理，否则不回报 fail，保持原状。普通 200 的成功日志保持不变。
        """
        try:
            js_final = self.m_tasks.complete(
                str_task_id, self.m_str_worker_id, js_result["package_id"],
                js_result["version"], converter.version)
        except Exception as exc:  # noqa: BLE001 任何 complete 失败都不许盲调 fail
            logger.warning("任务 %s complete 失败（%s），查询任务状态确认", str_task_id, exc)
            self._confirm_complete_persisted(str_task_id, js_result)
            return

        if js_final.get("state") == "LOST":
            logger.warning("任务 %s complete 返回 LOST（可能为 409 重试），查询任务状态确认",
                           str_task_id)
            self._confirm_complete_persisted(str_task_id, js_result)
            return
        logger.info("任务 %s 完成：输出 %s v%s（state=%s）", str_task_id,
                    js_result["package_id"], js_result["version"], js_final.get("state"))

    def _download_entries(self, client: StorageClient, str_task_id: str,
                          v_download: List[Dict[str, Any]], path_input: Path,
                          n_progress_start: int, n_progress_end: int,
                          fn_cancelled) -> None:
        """下载一批输入条目，把字节进度映射到给定百分比区间。

        Args:
            client: 数据面客户端。
            str_task_id: 任务 ID，用于心跳。
            v_download: 待下载的 Manifest 条目。
            path_input: 输入根目录。
            n_progress_start: 本阶段进度起点（百分比）。
            n_progress_end: 本阶段进度止点（百分比）。
            fn_cancelled: 取消检查回调；由进度回调在分片之间调用。

        Note:
            - 进度按累计字节线性映射；空列表直接报到止点，不回退。
            - 摘要由 SDK 按条目 `sha256` 校验；Manifest 缺摘要的条目在规划阶段已记为
              insufficient，不会进入本函数。
        """
        n_total_bytes = sum(int(e.get("size") or 0) for e in v_download)
        n_span = max(0, int(n_progress_end) - int(n_progress_start))
        n_done = 0
        for js_entry in v_download:
            self._check_abort()
            self._heartbeat(
                str_task_id,
                int(n_progress_start) + int(n_done * n_span / max(1, n_total_bytes)))
            n_base_done = n_done
            n_task_total = n_total_bytes

            def _on_download(n_part_done, _n_part_total,
                             n_base=n_base_done, n_total=n_task_total):
                """把单文件已传字节映射到本阶段区间并顺带检查取消。"""
                _check_cancel_progress(fn_cancelled)
                self._heartbeat(
                    str_task_id,
                    int(n_progress_start)
                    + int((n_base + n_part_done) * n_span / max(1, n_total)))

            client.download_blob(
                str(js_entry["blob_id"]), path_input / js_entry["path"],
                opt_expected_sha256=js_entry.get("sha256"),
                opt_root_dir=path_input, fn_progress=_on_download)
            n_done += int(js_entry.get("size") or 0)
        self._heartbeat(str_task_id, int(n_progress_end))

    def _fetch_annotators(self, client: StorageClient,
                          str_source_package: str) -> Dict[str, str]:
        """读取各 episode 最近一次提交的标注者，供抽检分层用（§10.2）。

        Args:
            client: 数据面客户端。
            str_source_package: 源包 ID。

        Returns:
            `{episode_index: annotator_id}`，只含非空标注者。

        Note:
            读取失败不阻断 QC：返回已取到的部分，缺失的 episode 在报表里 operator 为 null。
        """
        map_out: Dict[str, str] = {}
        self._check_abort()
        try:
            v_items = client.list_annotation_episodes(str_source_package)
        except SpError as exc:
            logger.warning("读取 episode 状态失败（抽检分层缺少操作员，跳过）：%s", exc)
            return map_out
        self._check_abort()
        for js_item in v_items:
            self._check_abort()
            str_annotator = str(js_item.get("annotator_id") or "")
            if str_annotator:
                map_out[str(js_item.get("episode_index"))] = str_annotator
        return map_out

    def _fetch_review_snapshots(self, client: StorageClient, str_source_package: str,
                                v_entries: List[Dict[str, Any]]) -> tuple[Dict[str, Any], Dict[str, str]]:
        """读取源包该版本各 episode 的审核记录，供 QC 包导出快照（§11.2/§11.5）。

        Args:
            client: 数据面客户端。
            str_source_package: 源包 ID。
            v_entries: 源版本的 Manifest 条目，用来确定有哪些 episode。

        Returns:
            `(快照, 错误)`：快照为 `{episode_index: [审核记录]}`；读取失败的 episode
            记空列表，并把原因写进错误字典，供 QC 包区分“缺失证据”与“确实没有记录”。

        Note:
            审核记录的权威存储在引擎状态；包内快照只为让 QC 包自包含、可复现与离线
            分析，读取失败不阻断 QC。
        """
        import re

        re_ep = re.compile(r"episode-(\d+)\.jsonl$")
        v_episodes: set = set()
        for js_entry in v_entries:
            str_path = str(js_entry.get("path") or "")
            if "/lerobot_events/" in str_path and str_path.endswith(".jsonl"):
                js_match = re_ep.search(str_path)
                if js_match:
                    v_episodes.add(int(js_match.group(1)))
        map_out: Dict[str, Any] = {}
        map_errors: Dict[str, str] = {}
        self._check_abort()
        for n_episode in sorted(v_episodes):
            self._check_abort()
            try:
                map_out[str(n_episode)] = client.list_annotation_reviews(
                    str_source_package, n_episode)
            except SpError as exc:
                logger.warning("读取 episode %s 审核记录失败（快照非权威，跳过）：%s",
                               n_episode, exc)
                map_out[str(n_episode)] = []
                map_errors[str(n_episode)] = str(exc)
            self._check_abort()
        return map_out, map_errors

    def _publish_output(self, client: StorageClient, converter, str_source_package: str,
                        n_source_version: int, info, v_entries: List[Dict[str, Any]],
                        js_parameters: Dict[str, Any]) -> Dict[str, Any]:
        """发布输出包与版本，必要时复用已发布的结果。

        Args:
            client: 数据面客户端。
            converter: 转换器实例，提供 name / version 标签。
            str_source_package: 源包 ID。
            n_source_version: 源版本号。
            info: 源版本信息，取 metadata 原样继承。
            v_entries: 待提交的 Manifest 条目（只含 path / role / blob_id）。
            js_parameters: 任务参数，参与幂等键计算。

        Returns:
            `{"package_id", "version"}`，可能是本次发布的结果，也可能是复用的旧发布。

        Raises:
            WorkerAborted: 任务已不在本 Worker 手中，或租约剩余不足本余量。

        Note:
            发布前先 `get_task` 核对 `state=RUNNING` 与 `worker_id`：状态为 RUNNING 也
            可能租约临近到期，剩余不足余量即放弃，否则会把结果写到即将失效的租约上。
            候选检索、创建包、写 Manifest 与最终 publish 之间都可能耗时，因此在每个
            会留下服务端状态的写操作前重新核对，尤其是最终 `publish_version`。
            检索条件只用 `converted_by` + `source_task`：升级前发布的输出没有源检索
            标签，把它们并进条件会让历史输出再也匹配不到，重跑改为再造一个包。复用分支
            在任何写操作之前返回，历史输出的标签原样保留。
        """
        # 发布前确认任务仍在本 Worker 手中（租约可能已被回收，§7），且剩余租约足够。
        self._assert_publish_lease()
        js_metadata = dict((info.opt_manifest or {}).get("metadata") or {})
        js_tags = dict(js_metadata.get("tags") or {})
        js_tags["converted_by"] = f"{converter.name}@{converter.version}"
        # source_task 标签用于任务重跑时检索该任务是否已有已发布输出。
        js_tags["source_task"] = str(self.m_str_current_task)
        # 源检索标签（整批开发设计 §8.2）：Web 端按 converted_by + source_package +
        # source_version 三标签做服务端过滤。缺这两个标签时严格查询恒无命中，只能退化成
        # 仅按 converted_by 查询再逐候选 getVersion 的扫描，服务端过滤失效。取值与下面
        # create_version 的 opt_source 同源：标签只用于缩小检索范围，版本 source 仍是
        # Web 端的权威核验。
        js_tags["source_package"] = str_source_package
        js_tags["source_version"] = str(n_source_version)
        js_metadata["tags"] = js_tags
        js_manifest = {"metadata": js_metadata, "entries": v_entries}

        # 崩溃恢复（§4.3/§7）：发布成功但 complete 未送达时，租约回收会让任务重跑。
        # 输出包的 Idempotency-Key 由（任务、转换器、参数）唯一决定，重跑命中幂等记录
        # 返回同一个已发布的输出，不会再造一个包；complete 用同一结果重放也是幂等的。
        str_publish_key = (
            f"conv-publish-{str(self.m_str_current_task)[:32]}-"
            f"{converter.name[:24]}-{_params_digest(js_parameters)}")

        # 此前已成功发布过（本 Worker 的 complete 报文丢失，或另一个 Worker 完成后任务
        # 又被重派）：检索标签确认后直接复用该输出，不再新建包。只要求 source_task 与
        # source（源包 + 版本）都匹配：产物字节可能因视频编码器线程或时间基而不确定，
        # 逐字节比对会把同一任务的已发布输出判为不一致，进而重造包并撞幂等键。
        try:
            js_tags_filter = {"converted_by": f"{converter.name}@{converter.version}",
                              "source_task": str(self.m_str_current_task)}
            page = client.list_packages(map_tags=js_tags_filter, n_limit=5)
        except SpError:
            page = None
        if page is not None:
            for js_item in page.v_items:
                try:
                    ver_existing = client.get_version(js_item.str_package_id, js_item.n_version)
                except SpError:
                    continue
                if ver_existing.str_state != "PUBLISHED":
                    continue
                js_src = ver_existing.opt_source or {}
                if str(js_src.get("package_id")) != str_source_package or \
                        int(js_src.get("version") or -1) != n_source_version:
                    continue
                logger.info("任务 %s 检测到已发布的输出 %s v%s（source 匹配），复用不重建",
                            self.m_str_current_task, js_item.str_package_id,
                            js_item.n_version)
                return {"package_id": js_item.str_package_id,
                        "version": js_item.n_version}

        # 幂等记录以（项目, key）为主键、不区分接口：三个接口必须用不同后缀，否则同一
        # key 因请求体不同会被判为“同键不同指纹”而返回 409。
        # 创建包会留下服务端状态：在写入前用最新观察再确认一次租约。
        self._assert_publish_lease()
        pkg = client.create_package(opt_idempotency_key=f"{str_publish_key}-pkg")
        ver = client.create_version(
            pkg.str_package_id, 0,
            opt_note=f"{converter.name}@{converter.version} source={str_source_package}"
                     f" v{n_source_version} params={_params_digest(js_parameters)}",
            opt_source={"package_id": str_source_package, "version": n_source_version},
            opt_idempotency_key=f"{str_publish_key}-ver")
        # 幂等重放可能拿回一个已发布的版本（上一次已走到 publish）：此时 set_manifest
        # 会被服务端以 invalid_state 拒绝，直接复用它。
        if ver.str_state == "PUBLISHED":
            logger.info("任务 %s 的 create_version 幂等重放返回已发布版本 %s v%s，直接复用",
                        self.m_str_current_task, pkg.str_package_id, ver.n_version)
            return {"package_id": pkg.str_package_id, "version": ver.n_version}
        # 写 Manifest 也是服务端可见状态：在最终 publish 前重新确认租约。
        self._assert_publish_lease()
        try:
            res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        except SpConflictError:
            # 并发/重放把版本推进为 PUBLISHED：以服务端状态为准，复用已发布版本。
            ver_now = client.get_version(pkg.str_package_id, ver.n_version)
            if ver_now.str_state == "PUBLISHED":
                logger.info("任务 %s 的版本 %s v%s 已是 PUBLISHED，复用",
                            self.m_str_current_task, pkg.str_package_id, ver.n_version)
                return {"package_id": pkg.str_package_id, "version": ver.n_version}
            raise
        # 最终不可逆提交前最后一次核对：不能把结果发布到已过期的租约上。
        self._assert_publish_lease()
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest,
                               opt_idempotency_key=f"{str_publish_key}-pub")
        return {"package_id": pkg.str_package_id, "version": ver.n_version}

    # ------------------------------------------------------------------
    # 心跳与终止
    # ------------------------------------------------------------------

    def _heartbeat_seconds_for_task(self, js_task: Dict[str, Any]) -> float:
        """按服务端返回的租约到期时间算心跳周期（§4.1：租约的 1/3）。

        Args:
            js_task: 任务对象，可能有 `lease_expires_ms` 与 `server_now_ms`。

        Returns:
            心跳周期（秒），下限 1 秒。

        Note:
            服务端租约由 CONVERSION_LEASE_SECONDS 决定，Worker 不能假定默认值：固定
            200s 心跳在服务端配更短租约时会让任务被判超时、回收重排。
            只用同源差值（到期时间减服务端此刻）：拿本机 `time.time()` 去减服务端的
            绝对时间会因跨主机时钟偏差算错周期，任务被误判超时回收。服务端未给
            `server_now_ms` 时退回租约秒数提示的 1/3，不与本地钟混算。
        """
        n_expires_ms = js_task.get("lease_expires_ms")
        n_server_now_ms = js_task.get("server_now_ms")
        if isinstance(n_expires_ms, (int, float)) and n_expires_ms > 0 and \
                isinstance(n_server_now_ms, (int, float)):
            n_remaining = (n_expires_ms - n_server_now_ms) / 1000.0
            if n_remaining > 1.0:
                return max(1.0, n_remaining / 3.0)
        return max(1.0, self.m_n_lease_seconds_hint / 3.0)

    @staticmethod
    def _task_has_lease_fields(js_task: Dict[str, Any]) -> bool:
        """响应是否带服务端租约时刻字段（`lease_expires_ms` 与 `server_now_ms`）。

        Args:
            js_task: claim / heartbeat / get_task 的响应。

        Returns:
            两个字段都是非布尔数值且到期时间为正时为 True。

        Note:
            只判断“字段是否可信地存在”，不判断剩余多少。没有字段时该响应本身不足以
            确认剩余；发布路径不会临时发心跳补齐，而是直接拒绝发布。字段存在但只有旧
            `server_now_ms` 时也不得拿它推算当前剩余。
        """
        n_expires_ms = js_task.get("lease_expires_ms")
        n_server_now_ms = js_task.get("server_now_ms")
        return (isinstance(n_expires_ms, (int, float))
                and not isinstance(n_expires_ms, bool)
                and math.isfinite(float(n_expires_ms))
                and n_expires_ms > 0
                and isinstance(n_server_now_ms, (int, float))
                and not isinstance(n_server_now_ms, bool)
                and math.isfinite(float(n_server_now_ms)))

    def _start_heartbeat(self, str_task_id: str,
                         opt_js_task: Optional[Dict[str, Any]] = None,
                         opt_tp_sent: Optional[float] = None) -> None:
        """为当前任务启动心跳线程，并初始化租约与代际上下文。

        Args:
            str_task_id: 任务 ID。
            opt_js_task: 领取响应；给出且带租约字段时直接用其同源差值初始化本地
                单调截止，避免发布前还要等第一次心跳。
            opt_tp_sent: claim 请求发出时刻（单调钟）。响应剩余以更早的发送时刻为
                锚点，比收到响应后再起算更保守。

        Note:
            停止请求可能在领取任务之后、启动心跳之前到达：新事件必须继承停止状态，
            否则 `stop()` 置过的事件被替换掉，转换会继续跑到硬超时。停止事件按任务独立，
            上一个任务的线程超时返回后只会看到自己的事件已置位而退出，不会续租到下一个
            任务。上下文切换与租约基准初始化在同一临界区，心跳线程看不到“仍是旧代际、
            字段已重置”的中间态。
        """
        # 停止请求可能在领取任务之后、启动心跳之前到达：新事件必须继承停止状态。
        ev_abort = threading.Event()
        # 停止事件按任务独立：上一个任务的心跳线程超时返回后只会看到自己的事件已置位。
        ev_stop_task = threading.Event()
        ev_progress = threading.Event()
        # 领取响应带服务端租约字段时，初始剩余就按同源差值取；否则退回心跳周期提示的
        # 三倍，但标记为“非服务端确认”，发布 guard 不会据此放行。
        b_lease_known = opt_js_task is not None and \
            self._task_has_lease_fields(opt_js_task)
        n_initial_remaining = (
            max(0.0, self._lease_remaining_for_task(opt_js_task))
            if b_lease_known else self.m_n_heartbeat_seconds * 3.0)
        # 上下文切换与租约基准初始化放在同一临界区：心跳线程“核对代际 + 写租约”也在这把
        # 锁内，不会观察到“仍是旧代际、字段已重置”的中间态。
        with self.m_mtx_heartbeat:
            self.m_str_current_task = str_task_id
            # 新任务即新代际：上一个任务仍在网络里的心跳响应从此与本上下文不匹配。
            self.m_n_task_generation += 1
            n_generation = self.m_n_task_generation
            self.m_b_abort = ev_abort
            if self.m_b_stop.is_set():
                ev_abort.set()
            self.m_b_stop_heartbeat = ev_stop_task
            self.m_n_last_progress = 0
            # 重置租约截止基准：领取响应的同源租约即初始确认；没有字段时用提示值，
            # 但不标记为服务端确认。
            self.m_tp_last_ok = (float(opt_tp_sent)
                                 if opt_tp_sent is not None
                                 else time.monotonic())
            self.m_b_lease_known = b_lease_known
            self.m_n_lease_remaining_seconds = n_initial_remaining
            self.m_ev_progress = ev_progress
            # 本任务的心跳周期：循环等待用它而不是 self.m_n_heartbeat_seconds，后者会被
            # 下一个任务按它自己的租约改写，不应改变本任务的重试节奏。
            n_heartbeat_seconds = self.m_n_heartbeat_seconds

        def _beat() -> None:
            """心跳线程主体：按周期续租并上报进度，直到任务结束或被中止。"""
            n_failures = 0
            while not ev_stop_task.is_set() and not self.m_b_stop.is_set():
                # 发请求前先确认上下文仍是本任务：循环期间新任务可能已开始。
                with self.m_mtx_heartbeat:
                    if not self._task_context_current_locked(str_task_id, n_generation):
                        return
                    # 已中止或本地确认的截止已过期：不再发心跳去“复活”一个可能已被
                    # 服务端判定失效但尚未清理的租约。正常续租必须在截止之内完成。
                    if self.m_b_abort.is_set() or self._lease_locally_expired_locked():
                        self.m_b_abort.set()
                        return
                    n_progress = self.m_n_last_progress
                # 以请求发出时刻作为单调截止锚点：响应里的剩余是服务端响应时刻的值，
                # 用更早的发送时刻去扣流逝时间只会低估剩余，不会把网络往返当成租约。
                tp_sent = time.monotonic()
                try:
                    js_task = self.m_tasks.heartbeat(
                        str_task_id, self.m_str_worker_id, n_progress)
                    # 网络返回后必须复查上下文：请求可能阻塞超过 _stop_heartbeat() 的
                    # join 上限，此时 Worker 已开始下一个任务并替换了共享字段。迟到响应
                    # 一律丢弃，否则 A 的成功响应会改写 B 的租约基准。
                    # 租约剩余先算（纯函数、锁外）；核对代际与写字段必须原子，但计算不能
                    # 放进锁内，否则 start/stop 会被心跳线程的计算卡住。
                    n_remaining = self._lease_remaining_for_task(js_task)
                    b_lease_known = self._task_has_lease_fields(js_task)
                    b_cancel = bool(js_task.get("cancel_requested"))
                    with self.m_mtx_heartbeat:
                        if not self._task_context_current_locked(str_task_id, n_generation):
                            logger.warning("丢弃迟到的心跳响应（任务 %s 代际 %d 已结束）",
                                           str_task_id, n_generation)
                            return
                        # 请求期间已被停止/判定租约丢失：迟到响应不得再续租或继续发布。
                        if self.m_b_abort.is_set():
                            return
                        n_failures = 0
                        self.m_tp_last_ok = tp_sent
                        self.m_b_lease_known = b_lease_known
                        self.m_n_lease_remaining_seconds = n_remaining
                        if b_cancel:
                            ev_abort.set()
                            return
                except TaskApiError as exc:
                    # 404/409：任务已不存在或租约已被回收。重试不会成功，继续干活等于在
                    # 别人的租约上写入，必须立即中止本任务。
                    if exc.n_status in (404, 409):
                        with self.m_mtx_heartbeat:
                            if not self._task_context_current_locked(str_task_id, n_generation):
                                return
                            ev_abort.set()
                        logger.warning("心跳判定租约已丢失（HTTP %s），中止任务 %s：%s",
                                       exc.n_status, str_task_id, exc)
                        return
                    n_failures += 1
                    b_fatal = False
                    with self.m_mtx_heartbeat:
                        if not self._task_context_current_locked(str_task_id, n_generation):
                            return
                        b_fatal = (n_failures >= k_heartbeat_max_consecutive_failures
                                   or self._lease_deadline_exceeded_locked())
                        if b_fatal:
                            ev_abort.set()
                    logger.warning("心跳失败（连续第 %d/%d 次），任务 %s：%s", n_failures,
                                   k_heartbeat_max_consecutive_failures, str_task_id, exc)
                    if b_fatal:
                        return
                except Exception as exc:  # noqa: BLE001
                    # 其它失败（网络、会话续期失败、响应格式）同样不能静默退出：不再续租
                    # 就必须停写。单次抖动允许重试，连续失败或本地租约截止已过才 abort，
                    # 既保证租约 hold 不住时不再写，也不让一次瞬时 5xx 作废整段长转换。
                    n_failures += 1
                    b_fatal = False
                    with self.m_mtx_heartbeat:
                        if not self._task_context_current_locked(str_task_id, n_generation):
                            return
                        b_fatal = (n_failures >= k_heartbeat_max_consecutive_failures
                                   or self._lease_deadline_exceeded_locked())
                        if b_fatal:
                            ev_abort.set()
                    logger.warning("心跳失败（连续第 %d/%d 次），任务 %s：%s", n_failures,
                                   k_heartbeat_max_consecutive_failures, str_task_id, exc)
                    if b_fatal:
                        logger.error("心跳连续失败/租约已到期，中止任务 %s（不再续租不可继续写）",
                                     str_task_id)
                        return
                # 等待下一次周期心跳，或在进度变化时立即醒来上报。
                # 分片等待是为了同时响应 stop（不能只等进度事件，否则停止请求
                # 要等到 200s 周期结束才被看到）。
                tp_wait_end = time.monotonic() + n_heartbeat_seconds
                while not ev_stop_task.is_set():
                    d_left = tp_wait_end - time.monotonic()
                    if d_left <= 0:
                        break
                    ev_progress.wait(min(0.5, d_left))
                    if ev_progress.is_set():
                        ev_progress.clear()
                        break

        self.m_thread_heartbeat = threading.Thread(target=_beat, daemon=True,
                                                   name="sp-worker-heartbeat")
        self.m_thread_heartbeat.start()

    def _task_context_current_locked(self, str_task_id: str, n_generation: int) -> bool:
        """请求发出时的任务上下文是否仍是当前上下文。

        Args:
            str_task_id: 请求发出时的任务 ID。
            n_generation: 请求发出时的任务代际。

        Returns:
            任务 ID 与代际都匹配为 True。

        Note:
            必须持 `m_mtx_heartbeat` 调用。判据是任务 ID 加代际双条件：`_stop_heartbeat`
            与 `_start_heartbeat` 都递增代际，上一个任务的迟到响应必然不匹配。只比任务
            ID 不够，任务 ID 可能相同（重派）而共享字段已被重新初始化。
        """
        return (self.m_n_task_generation == n_generation
                and self.m_str_current_task == str_task_id)

    def _task_context_current(self, str_task_id: str, n_generation: int) -> bool:
        """加锁版 `_task_context_current_locked`。"""
        with self.m_mtx_heartbeat:
            return self._task_context_current_locked(str_task_id, n_generation)

    def _lease_remaining_for_task(self, js_task: Dict[str, Any]) -> float:
        """心跳返回里的租约剩余秒数。

        Args:
            js_task: 心跳响应，取 `lease_expires_ms` 与 `server_now_ms`。

        Returns:
            `(到期 − 服务端此刻) / 1000`，下限 0；缺字段时返回 0（保守，按无租约处理）。
        """
        n_expires_ms = js_task.get("lease_expires_ms")
        n_server_now_ms = js_task.get("server_now_ms")
        if isinstance(n_expires_ms, (int, float)) \
                and not isinstance(n_expires_ms, bool) \
                and isinstance(n_server_now_ms, (int, float)) \
                and not isinstance(n_server_now_ms, bool) \
                and math.isfinite(float(n_expires_ms)) \
                and math.isfinite(float(n_server_now_ms)):
            return max(0.0, (float(n_expires_ms) - float(n_server_now_ms)) / 1000.0)
        return 0.0

    def _heartbeat(self, str_task_id: str, n_progress: int) -> None:
        """记录进度并在变化时唤醒心跳线程立即上报。

        Args:
            str_task_id: 任务 ID。保留形参：进度是实例状态，心跳线程自己带任务 ID。
            n_progress: 进度百分比，0–100。

        Note:
            只能由持有当前任务的线程调用；进度不变不唤醒，避免无意义的网络请求。
        """
        with self.m_mtx_heartbeat:
            b_changed = self.m_n_last_progress != n_progress
            self.m_n_last_progress = n_progress
            if b_changed and self.m_ev_progress is not None:
                self.m_ev_progress.set()

    def _stop_heartbeat(self) -> None:
        """停止心跳线程并清空任务上下文。

        Note:
            先置停止事件再递增代际：即使 join 超时（心跳请求仍阻塞在网络里），迟到响应
            也会因代际不符被丢弃，作用不到下一个任务。join 必须在锁外，否则心跳线程
            返回后取不到锁，join 超时变成互等。
        """
        with self.m_mtx_heartbeat:
            # 先置停止事件再递增代际：即使 join 超时（心跳请求仍阻塞在网络里），其迟到
            # 响应也会因代际不符而被丢弃，不可能作用到下一个任务。
            self.m_b_stop_heartbeat.set()
            self.m_ev_progress = None
            self.m_n_task_generation += 1
            self.m_str_current_task = ""
            self.m_tp_last_ok = 0.0
            self.m_n_lease_remaining_seconds = 0.0
            self.m_b_lease_known = False
        # join 必须在锁外：心跳线程返回后要取同一把锁才能丢弃迟到响应，
        # 持锁 join 会让 join 超时变成互等。
        self.m_thread_heartbeat.join(timeout=k_heartbeat_stop_join_seconds)

    def _start_qc_readiness_heartbeat(self) -> None:
        """启动独立 QC 就绪心跳线程（若已 opt-in 且尚未停用）。"""
        if (not self.m_b_qc_readiness_heartbeat or
                self.m_qc_readiness_tasks is None or
                self.m_b_qc_readiness_unsupported or
                self.m_b_stop.is_set() or
                self.m_thread_qc_readiness.is_alive()):
            return
        self.m_ev_qc_readiness_stop.clear()
        self.m_thread_qc_readiness = threading.Thread(
            target=self._run_qc_readiness_heartbeat, daemon=True,
            name="sp-worker-qc-readiness")
        self.m_thread_qc_readiness.start()

    def _stop_qc_readiness_heartbeat(self, n_join_seconds: float = 0.0) -> None:
        """通知就绪心跳线程退出；默认不 join，绝不阻塞 Worker 关闭。"""
        self.m_ev_qc_readiness_stop.set()
        if n_join_seconds > 0 and self.m_thread_qc_readiness.is_alive():
            self.m_thread_qc_readiness.join(timeout=n_join_seconds)

    def _run_qc_readiness_heartbeat(self) -> None:
        """就绪心跳线程主体：首次立即发送，之后按不短于 30s 的周期发送。"""
        while (not self.m_ev_qc_readiness_stop.is_set() and
               not self.m_b_stop.is_set()):
            self._send_qc_readiness_once()
            if self.m_b_qc_readiness_unsupported:
                return
            self.m_ev_qc_readiness_stop.wait(
                self.m_n_qc_readiness_heartbeat_seconds)

    def _send_qc_readiness_once(self) -> None:
        """发送一次就绪心跳；任何失败都被包含在本进程内，不影响任务处理。"""
        if self.m_qc_readiness_tasks is None:
            return
        try:
            self.m_qc_readiness_tasks.worker_heartbeat(build_capabilities())
            self.m_str_qc_readiness_last_reason = ""
        except TaskApiError as exc:
            if exc.n_status in (404, 405):
                # 旧服务端没有该端点：本进程停用并只记录一次。
                self.m_b_qc_readiness_unsupported = True
                logger.info("QC 就绪心跳端点不可用（HTTP %d），本进程停用", exc.n_status)
                return
            self._log_qc_readiness_reason(self._qc_readiness_reason(exc))
        except Exception as exc:  # noqa: BLE001 心跳失败不能影响任务处理
            self._log_qc_readiness_reason(f"unexpected:{type(exc).__name__}")

    @staticmethod
    def _qc_readiness_reason(exc: TaskApiError) -> str:
        """把心跳失败收敛成有界、无令牌的诊断原因。"""
        if exc.n_status == 0:
            return "network"
        str_code = "".join(
            ch for ch in (exc.str_code or "http_error")
            if ch.isalnum() or ch in "_.-")[:64] or "http_error"
        return f"http_{exc.n_status}:{str_code}"

    def _log_qc_readiness_reason(self, str_reason: str) -> None:
        """同一原因只记录一次，避免 31s 周期放大日志；成功会重置。"""
        if str_reason == self.m_str_qc_readiness_last_reason:
            return
        self.m_str_qc_readiness_last_reason = str_reason
        logger.warning("QC 就绪心跳延后：%s", str_reason)

    def _lease_locally_expired_locked(self) -> bool:
        """本地确认的租约是否已经越过原截止（尚未扣减宽限余量）。

        Returns:
            已过期返回 True；没有服务端确认的租约字段时为 False（旧服务端由既有
            心跳失败路径处理）。

        Note:
            必须持 `m_mtx_heartbeat` 调用。该判据用于两件事：不再发计划心跳去续一个
            本地已过期的租约；发布 guard 在截止已过时直接失败关闭。正常续租应在
            截止前由周期心跳完成，不能靠迟到的成功响应复活。
        """
        if not self.m_b_lease_known or self.m_tp_last_ok <= 0.0 or \
                self.m_n_lease_remaining_seconds <= 0.0:
            return False
        return time.monotonic() - self.m_tp_last_ok >= \
            self.m_n_lease_remaining_seconds

    def _lease_deadline_exceeded_locked(self) -> bool:
        """距上次成功续租是否已超过“租约长度 − 余量”。

        Returns:
            已超过为 True；`m_tp_last_ok` 或租约剩余为 0（当前不在任务上下文）时为 False。

        Note:
            必须持 `m_mtx_heartbeat` 调用。心跳线程与 `_check_abort` 共用同一判据：单次
            心跳失败不等于租约丢失，但超过本地截止就不能再写。
        """
        if self.m_tp_last_ok <= 0.0 or self.m_n_lease_remaining_seconds <= 0.0:
            return False
        f_elapsed = time.monotonic() - self.m_tp_last_ok
        # 余量按租约长度缩放（租约/3，上限固定值）：固定 30s 在短租约部署下会让任务刚
        # 开始就被判 abort；缩放后与心跳间隔同一口径，短租约也能正常跑完。
        f_margin = min(k_lease_abort_margin_seconds,
                       self.m_n_lease_remaining_seconds / 3.0)
        return f_elapsed > max(1.0, self.m_n_lease_remaining_seconds - f_margin)

    def _lease_deadline_exceeded(self) -> bool:
        """加锁版 `_lease_deadline_exceeded_locked`。"""
        with self.m_mtx_heartbeat:
            return self._lease_deadline_exceeded_locked()

    def _check_abort(self) -> None:
        """检查停止请求与本地租约截止，命中即放弃当前任务。

        Raises:
            WorkerAborted: 已收到停止请求，或距上次成功续租超过租约余量。
        """
        with self.m_mtx_heartbeat:
            b_abort = self.m_b_abort.is_set()
            b_expired = self._lease_deadline_exceeded_locked()
            if b_expired:
                self.m_b_abort.set()
        if b_abort:
            raise WorkerAborted("收到停止请求或租约丢失")
        if b_expired:
            raise WorkerAborted("距上次成功续租已超过租约余量，放弃当前任务")

    def _confirmed_lease_remaining_locked(self) -> Optional[float]:
        """按最近一次服务端确认的本机单调截止，返回当前剩余秒数。

        Returns:
            服务端确认过租约且截止基准有效时返回剩余秒数（可为 0）；否则 None。

        Note:
            必须持 `m_mtx_heartbeat` 调用。`m_n_lease_remaining_seconds` 是最近一次
            claim/heartbeat 响应里与服务端同源算出的剩余；`m_tp_last_ok` 是对应请求的
            本机发送时刻（claim 没有单独发送时刻时取心跳初始化时刻）。用更早的锚点扣
            流逝时间只会低估剩余，不依赖 `get_task` 里可能来自旧 claim 的
            `server_now_ms`，也不会从陈旧数据延长租约。
        """
        if not self.m_b_lease_known or self.m_tp_last_ok <= 0.0 or \
                self.m_n_lease_remaining_seconds <= 0.0:
            return None
        f_elapsed = time.monotonic() - self.m_tp_last_ok
        return max(0.0, self.m_n_lease_remaining_seconds - f_elapsed)

    def _lease_ok_for_publish(self, js_task: Dict[str, Any],
                              n_elapsed_seconds: float = 0.0) -> bool:
        """发布前的租约 guard。

        Args:
            js_task: `get_task` 的返回；优先读取服务端新增的 `lease_remaining_ms`，
                否则使用本机已确认的单调截止。
            n_elapsed_seconds: 该响应从请求发出到现在的保守耗时（秒）。相对剩余字段
                与截止都按请求发出时刻向后扣减，避免把网络往返当成额外租约。

        Returns:
            仍有足够剩余租约为 True；无法证明剩余或已临期返回 False。

        Note:
            只看 `state=RUNNING` 且 `worker_id` 匹配不够：租约快到期时状态可能仍是
            RUNNING，随后就被回收，此时发布等于在废弃租约上写入。
            不能用 GET 响应里的 `lease_expires_ms - server_now_ms` 当剩余：GET 原样
            返回 claim/heartbeat 时写入的 `server_now_ms`，其差值只是原始授予时长，
            长任务会把它误当作“还有很多时间”。若响应带新的相对字段则优先使用；否则
            使用最近一次 claim/heartbeat 确认的单调截止。两者都没有时失败关闭——不
            把“无法证明”当成“仍然有效”，也不会在发布前临时发心跳去复活已过期租约。
            余量按租约长度缩放（租约长度 / 3，上限 `k_publish_lease_margin_ms`）。
        """
        n_fresh_ms = js_task.get("lease_remaining_ms")
        with self.m_mtx_heartbeat:
            n_confirmed = self._confirmed_lease_remaining_locked()
            n_confirmed_lease = self.m_n_lease_remaining_seconds
        n_elapsed_ms = max(0.0, float(n_elapsed_seconds)) * 1000.0
        if isinstance(n_fresh_ms, (int, float)) \
                and not isinstance(n_fresh_ms, bool) \
                and math.isfinite(float(n_fresh_ms)):
            n_remaining_ms = max(0.0, float(n_fresh_ms) - n_elapsed_ms)
            n_lease_ms = n_confirmed_lease * 1000.0 if n_confirmed is not None else 0.0
        elif n_confirmed is not None:
            # `_confirmed_lease_remaining_locked` 已按 m_tp_last_ok（请求发出时刻）
            # 扣掉流逝时间；这里的 elapsed 只是 GET 自身的往返，不再重复扣。
            n_remaining_ms = n_confirmed * 1000.0
            n_lease_ms = n_confirmed_lease * 1000.0
        else:
            # 既无新鲜相对字段，也无服务端确认的单调截止：无法证明当前剩余，失败关闭。
            return False
        n_margin_ms = n_lease_ms / 3.0 if n_lease_ms > 0.0 \
            else k_publish_lease_margin_ms
        n_margin_ms = min(n_margin_ms, k_publish_lease_margin_ms)
        return n_remaining_ms > n_margin_ms

    def _assert_publish_lease(self) -> None:
        """在写入前重新核对任务身份与剩余租约；任何不确定都放弃发布。

        Raises:
            WorkerAborted: 已中止、查询失败、任务已不在本 Worker 手中、租约已知过期/
                剩余不足，或无法用已有确认事实证明当前剩余。

        Note:
            每次调用都重新 `get_task`，不缓存发布开始时的观察：候选检索、创建包、
            写 Manifest 与最终 publish 之间可能已过去足够久，租约在最终提交前失效时
            必须停写。查询失败按失败关闭处理，不把网络异常当成“租约仍然有效”。
            这里**不再**临时发心跳续租：已确认的本地截止过期，或 GET 只有旧
            `server_now_ms` 而无法证明当前剩余时，直接放弃发布，避免用服务端尚未
            清理的“过期但可被心跳复活”租约完成提交。正常周期心跳只能在原截止内续租。
        """
        str_task_id = self.m_str_current_task
        if self.m_b_abort.is_set():
            raise WorkerAborted("任务已中止，放弃发布")
        with self.m_mtx_heartbeat:
            if self.m_str_current_task != str_task_id:
                raise WorkerAborted("任务租约已丢失，放弃发布")
            b_expired = self._lease_locally_expired_locked()
        if b_expired:
            # 已知截止已过：即使随后 GET/心跳能“复活”租约也不得发布。
            raise WorkerAborted("任务租约已过期，放弃发布")
        tp_sent = time.monotonic()
        try:
            js_task = self.m_tasks.get_task(str_task_id)
        except Exception as exc:  # noqa: BLE001 查询失败不能证明租约仍有效
            raise WorkerAborted("发布前无法确认任务租约，放弃发布") from exc
        n_elapsed = time.monotonic() - tp_sent
        # GET 往返期间可能收到停止/租约丢失；返回后再看一次本地中止标志。
        if self.m_b_abort.is_set():
            raise WorkerAborted("任务已中止，放弃发布")
        if js_task.get("state") != "RUNNING" or \
                js_task.get("worker_id") != self.m_str_worker_id:
            raise WorkerAborted("任务租约已丢失，放弃发布")
        # GET 已经明确报告取消：即使剩余租约看起来充足也必须停写。
        if bool(js_task.get("cancel_requested")):
            raise WorkerAborted("任务已请求取消，放弃发布")
        if not self._lease_ok_for_publish(js_task, n_elapsed_seconds=n_elapsed):
            raise WorkerAborted("任务租约剩余不足，放弃发布")

    def _fail(self, str_task_id: str, str_error: str) -> None:
        """回报任务失败；回报本身失败只记 error，不再抛出。

        Args:
            str_task_id: 任务 ID。
            str_error: 失败原因。

        Note:
            回报失败时任务只能等租约回收：这里不能重试，也不能再往上抛，否则调用方的
            失败处理会被二次打断。
        """
        try:
            self.m_tasks.fail(str_task_id, self.m_str_worker_id, str_error)
        except TaskApiError as exc:
            logger.error("任务 %s 失败回报也失败：%s", str_task_id, exc)


def _params_digest(js_parameters: Dict[str, Any]) -> str:
    """任务参数的规范摘要（取前 8 位十六进制），用于幂等键与发布备注。

    Args:
        js_parameters: 任务参数。

    Returns:
        8 位十六进制串；键排序后序列化，与插入顺序无关。
    """
    import json

    str_canonical = json.dumps(js_parameters, sort_keys=True, ensure_ascii=False,
                               separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()[:8]


def _file_sha256(path_file: Path) -> str:
    """流式计算文件内容的 SHA-256。

    Args:
        path_file: 待摘要的文件。

    Returns:
        小写十六进制摘要。

    Note:
        按 1 MiB 分块读，不整文件入内存。上传幂等键用它区分内容不同的重跑。
    """
    h = hashlib.sha256()
    with open(path_file, "rb") as f_in:
        for by_chunk in iter(lambda: f_in.read(1 << 20), b""):
            h.update(by_chunk)
    return h.hexdigest()


def _check_cancel_progress(fn_cancelled) -> None:
    """在 SDK 进度回调里检查停止请求。

    Args:
        fn_cancelled: 无参回调，返回是否已请求停止。

    Raises:
        WorkerAborted: 已请求停止。

    Note:
        SDK 把进度回调抛出的异常当作上传/下载失败向上传播，WorkerAborted 由
        `run_forever` 统一处理：放弃任务、不写终态，服务端按停止语义记录。
    """
    if fn_cancelled():
        raise WorkerAborted("收到停止请求")
