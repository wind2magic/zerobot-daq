"""`python -m sp_worker` 入口：认证、启动严格沙箱并运行领取循环。

Worker 使用独立账号，经用户名密码登录取得程序会话后选择被授权的项目
（docs/ui-username-password-auth-design.md §6.5）。

- 配置来自环境变量：`SP_USERNAME` 与 `SP_PASSWORD_FILE`（文件权限必须 0600）、
  `SP_PROJECT_ID`；旧 `SP_TOKEN` 仅在 AUTH_LEGACY_TOKEN_MODE=shadow 切换窗口内可用。
- `SP_QC_READINESS_HEARTBEAT=1` 仅在用户名/密码程序登录可用时启用独立就绪心跳；
  默认关闭，不改变任务领取与租约语义。
- 密码只从文件读取并留在进程内存，不作为命令行参数或环境变量明文（§6.5）。
- 沙箱启动顺序固定：先保护父进程，再探测隔离能力，最后才接触凭据。
"""

from __future__ import annotations

import argparse
import logging
import os
import signal
import stat
import sys


def _read_password_file(str_path: str) -> str:
    """从 0600 权限文件读取密码；权限不符拒绝使用（§6.5）。

    Args:
        str_path: 密码文件路径；空串表示未配置。

    Returns:
        首行密码（去掉行尾换行）；空串表示不可用，调用方据此拒绝启动。

    Note:
        组或其他用户可读即视为泄漏，直接返回空串，不发告警后继续。
    """
    if not str_path:
        return ""
    path_file = os.path.abspath(str_path)
    try:
        mode = stat.S_IMODE(os.stat(path_file).st_mode)
    except OSError as exc:
        print(f"无法读取密码文件 {str_path}: {exc}", file=sys.stderr)
        return ""
    # 只允许属主读写（含组/其他人可读即拒绝）：密码文件泄漏等于账号泄漏。
    if mode & 0o077:
        print(f"密码文件权限过宽（{oct(mode)}，要求 0600）：{str_path}", file=sys.stderr)
        return ""
    try:
        with open(path_file, "r", encoding="utf-8") as h_file:
            return h_file.readline().rstrip("\n")
    except OSError as exc:
        print(f"无法读取密码文件 {str_path}: {exc}", file=sys.stderr)
        return ""


def main(v_argv=None) -> int:
    """解析参数、认证并运行 Worker 主循环。

    Args:
        v_argv: 命令行参数；None 时取 sys.argv。

    Returns:
        退出码：0 正常退出，2 配置或沙箱不可用，3 运行期隔离失效。
    """
    parser = argparse.ArgumentParser(prog="sp-worker", description="存储平台转换 Worker")
    parser.add_argument("--endpoint", default=os.environ.get("SP_ENDPOINT", ""))
    parser.add_argument("--username", default=os.environ.get("SP_USERNAME", ""))
    parser.add_argument("--password-file", default=os.environ.get("SP_PASSWORD_FILE", ""))
    parser.add_argument("--project", default=os.environ.get("SP_PROJECT_ID",
                        os.environ.get("SP_PROJECT", "")))
    parser.add_argument("--worker-id", default=os.environ.get("SP_WORKER_ID", ""))
    parser.add_argument("--poll-seconds", type=float,
                        default=float(os.environ.get("SP_POLL_SECONDS", "3")))
    parser.add_argument("--convert-timeout-seconds", type=float,
                        default=float(os.environ.get("SP_CONVERT_TIMEOUT_SECONDS", "1800")),
                        help="单个转换任务的硬超时（秒）：超时会终止转换进程并标记任务 FAILED")
    parser.add_argument("--preview-timeout-seconds", type=float,
                        default=float(os.environ.get("SP_PREVIEW_TIMEOUT_SECONDS", "0")),
                        help="预览转换（lerobot-v3-preview）的专用硬超时（秒）；0 表示用通用超时")
    parser.add_argument("--log-level", default="info")
    args = parser.parse_args(v_argv)

    if not args.endpoint or not args.project:
        print("必须提供 --endpoint 与 --project（或 SP_ENDPOINT/SP_PROJECT_ID）",
              file=sys.stderr)
        return 2

    logging.basicConfig(level=getattr(logging, args.log_level.upper(), logging.INFO),
                        format="%(asctime)s %(levelname)s sp-worker: %(message)s")

    # 严格沙箱启动序列（D7）：先保护父进程、再探测隔离能力，最后才读凭据与登录。
    # 顺序不可交换——拿到凭据之后再保护只是缩小窗口，不能消除此前的暴露；能力不足
    # （平台不支持、prctl 失败、缺 unshare、namespace 被禁、探测超时）以配置错误退出，
    # 不进入领取循环，也不留"告警后照常运行"的开关。
    from .sandbox import WorkerSandboxError, ensure_isolation_ready, harden_parent_process

    try:
        harden_parent_process()
        ensure_isolation_ready()
    except WorkerSandboxError as exc:
        print(f"严格沙箱不可用，拒绝启动：{exc}", file=sys.stderr)
        return 2

    # 认证：优先账号登录（§6.5）；仅在环境变量给了旧项目令牌时回退（切换窗口）。
    # 令牌绝不接受命令行参数——命令行会进入 shell history 与进程列表（AGENTS.md）。
    str_token = os.environ.get("SP_TOKEN", "") or os.environ.get("SP_API_TOKEN", "")
    # 密码读一次并在内存保留（仅用于登录与到期续期）；不可写入日志/命令行。
    str_account_password = _read_password_file(args.password_file) if args.username else ""
    if args.username:
        if not str_account_password:
            print("提供了 --username 但未能从密码文件读取密码", file=sys.stderr)
            return 2
        from sp_client.client import StorageClient

        client = StorageClient(args.endpoint)
        try:
            client.login(args.username, str_account_password)
            client.select_project(args.project)
            # 程序会话值即后续 Bearer；只保存在内存。
            str_token = client.m_opt_token or ""
        finally:
            client.close()
        if not str_token:
            print("登录未取得程序会话", file=sys.stderr)
            return 2
    elif not str_token:
        print("必须提供账号（--username/--password-file）或环境变量 SP_TOKEN（切换窗口）",
              file=sys.stderr)
        return 2

    from .runner import WorkerRunner, is_qc_readiness_heartbeat_enabled

    # 就绪心跳是显式 opt-in：只有用户名/密码程序登录与续期回调都具备时才允许启用。
    # 旧项目 Token、专用 AI 凭据或静态令牌不满足前提，保持关闭。
    b_qc_readiness_heartbeat = is_qc_readiness_heartbeat_enabled(
        os.environ.get("SP_QC_READINESS_HEARTBEAT", ""),
        bool(args.username and str_account_password))
    if (os.environ.get("SP_QC_READINESS_HEARTBEAT", "") == "1" and
            not b_qc_readiness_heartbeat):
        logging.getLogger("sp_worker").warning(
            "SP_QC_READINESS_HEARTBEAT=1 需要用户名/密码程序登录；本进程不启用就绪心跳")

    # 会话续期：程序会话 1 小时过期，长期运行的 Worker 需在过期后重新登录。
    # 密码保存在内存闭包中，仅用于续期；进程退出即随内存释放。
    def fn_refresh_session() -> str:
        """重新登录并绑定项目，返回新令牌。

        Returns:
            新程序会话令牌；未配置账号时返回空串。
        """
        if not args.username or not str_account_password:
            return ""
        from sp_client.client import StorageClient

        client = StorageClient(args.endpoint)
        try:
            client.login(args.username, str_account_password)
            client.select_project(args.project)
            return client.m_opt_token or ""
        finally:
            client.close()

    # 租约提示：优先用服务端返回的 lease_expires_ms（runner 按任务重算）；这里只做
    # 环境变量兜底，便于服务端调小 CONVERSION_LEASE_SECONDS 时同步调整。
    try:
        n_lease_seconds_hint = int(os.environ.get("CONVERSION_LEASE_SECONDS", "600") or 600)
    except ValueError:
        print("CONVERSION_LEASE_SECONDS 必须是整数秒", file=sys.stderr)
        return 2
    runner = WorkerRunner(args.endpoint, str_token, args.project,
                          str_worker_id=args.worker_id, n_poll_seconds=args.poll_seconds,
                          n_lease_seconds_hint=n_lease_seconds_hint,
                          n_convert_timeout_seconds=args.convert_timeout_seconds,
                          n_preview_timeout_seconds=args.preview_timeout_seconds,
                          fn_refresh_session=fn_refresh_session,
                          b_qc_readiness_heartbeat=b_qc_readiness_heartbeat)
    signal.signal(signal.SIGTERM, lambda *_: runner.stop())
    signal.signal(signal.SIGINT, lambda *_: runner.stop())
    try:
        runner.run_forever()
    except WorkerSandboxError as exc:
        # 沙箱能力在运行期失效：进程以非零退出，由 systemd 的 Restart=on-failure 判定
        # 是否重启；不能带着"隔离已生效"的假设继续领取任务。
        print(f"转换隔离在运行期失效，Worker 退出（非零退出，交由 systemd 判定）：{exc}",
              file=sys.stderr)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
