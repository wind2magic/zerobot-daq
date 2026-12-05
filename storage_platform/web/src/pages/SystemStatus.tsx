/**
 * 系统状态页（§3.1）：API 存活与就绪、数据库与存储、浏览器传输能力。
 *
 * 约束：
 * - 只读健康接口，不做全量扫描，也不重试被拒绝的写入。
 * - 每 5 秒静默轮询；标签页不可见时跳过，回到可见立即补一次。
 * - 请求序号隔离：切换项目会重建 ApiClient，旧端点的迟到响应不得写入新会话界面。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import {
  ApiClient, HealthStatus, describeApiError, isNodeNotMemberFailure, kNodeNotMemberNotice,
} from "../api/client";
import { supportsDirectoryDownload } from "../transfers/filesystem";

/**
 * 渲染健康状态、集群成员状态与浏览器传输能力。
 *
 * Props 要点：
 * - `api`：当前项目的 ApiClient；引用变化会重建轮询。
 *
 * - 存活与就绪分开落地：被移除节点的 liveness 仍返回 200，不能因为 readiness 不就绪
 *   就把节点显示成“不可达”。
 * - 被移除节点属终态，单独成块说明，不并入红色错误行。
 */
export function SystemStatusPage({
  api,
}: {
  api: ApiClient;
}) {
  const [live, setLive] = useState<string | null>(null);
  const [ready, setReady] = useState<HealthStatus | null>(null);
  const [error, setError] = useState<string | null>(null);
  // 最近一次成功刷新时间：轮询是静默的，运维要能判断这个 ok 是不是 30 秒前的。
  const [strRefreshedAt, setStrRefreshedAt] = useState<string | null>(null);
  const [bRefreshing, setBRefreshing] = useState(false);
  // 被移除节点（终态）：不当作网络错误，也不重试被拒的写请求；只保留 liveness 诊断行。
  const [bNodeNotMember, setNodeNotMember] = useState(false);
  // 请求序号：切换项目会重建 api，旧端点的迟到响应不得写入新会话界面。
  const reqSeqRef = useRef(0);

  const refresh = useCallback(async () => {
    const nSeq = ++reqSeqRef.current;
    setError(null);
    setBRefreshing(true);
    // 存活与就绪分开落地：被移除节点的 liveness 仍 200（供诊断），不因 readiness
    // 不就绪就把整个节点显示成“不可达”。
    try {
      const nextLive = (await api.healthLive()).status;
      if (nSeq !== reqSeqRef.current) return;
      setLive(nextLive);
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return; // 迟到的旧错误不得覆盖新会话界面
      setLive(null);
      setReady(null);
      setNodeNotMember(false);
      setError(describeApiError(e));
      setBRefreshing(false);
      return;
    }
    try {
      const nextReady = await api.healthReady();
      if (nSeq !== reqSeqRef.current) return;
      setReady(nextReady);
      setNodeNotMember(false);
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return;
      setReady(null);
      // 被移除节点：readiness 503 的 database_detail 为 node_not_member，按终态给出
      // 可读提示（不是网络错误，也不自动重试被拒的写请求）。
      setNodeNotMember(isNodeNotMemberFailure(e));
      setError(describeApiError(e));
    }
    if (nSeq === reqSeqRef.current) {
      setStrRefreshedAt(new Date().toLocaleTimeString("zh-CN", { hour12: false }));
      setBRefreshing(false);
    }
  }, [api]);

  useEffect(() => {
    void refresh();
    // 隐藏标签页不轮询（多标签无意义放大），回到可见立即补一次。
    const timer = setInterval(() => {
      if (document.visibilityState === "visible") void refresh();
    }, 5000);
    const onVisible = () => {
      if (document.visibilityState === "visible") void refresh();
    };
    document.addEventListener("visibilitychange", onVisible);
    return () => {
      clearInterval(timer);
      document.removeEventListener("visibilitychange", onVisible);
    };
  }, [refresh]);

  return (
    <div className="page">
      <div className="page-head">
        <h1>系统状态</h1>
        <p className="lede">只读健康探测：存活与就绪、数据库与存储可用性、浏览器传输能力。</p>
        <div className="row">
          <button onClick={() => void refresh()} disabled={bRefreshing}>
            {bRefreshing ? "刷新中…" : "刷新"}
          </button>
          {strRefreshedAt !== null && (
            <span className="muted small">最近更新 {strRefreshedAt}（每 5 秒自动）</span>
          )}
        </div>
      </div>
      {/* 被移除节点是终态：单独一块可读说明（不复用红色"错误"行，避免看起来像瞬时故障）。 */}
      {bNodeNotMember && (
        <section className="card" role="status">
          <h2>本节点已被移出集群成员</h2>
          <p>{kNodeNotMemberNotice}</p>
          <p className="muted">
            存活探测（/health/live）仍为 200，仅供诊断；就绪探测不就绪，写请求一律被拒绝。
            本页只做状态探测，不会重试被拒绝的写入。
          </p>
        </section>
      )}
      {error && !bNodeNotMember && <p className="error">{error}</p>}
      <section className="card">
        <h2>API 服务</h2>
        {/* 轮询每 5s 静默改写：加 aria-live 让读屏用户感知健康状态变化（polite 不抢占）。 */}
        <div role="status" aria-live="polite">
        <p>
          /health/live：<span className={"state " + (live === "ok" ? "ok" : "off")}>{live ?? "不可达"}</span>
        </p>
        {ready && (
          <p>
            /health/ready：
            <span className={"state " + (ready.status === "ok" ? "ok" : "off")}>{ready.status}</span>
            {"  "}数据库 {ready.database ? "正常" : "异常"} · 存储 {ready.storage ? "正常" : "异常"}
            {ready.database_detail ? `（${ready.database_detail}）` : ""}
          </p>
        )}
        {bNodeNotMember && (
          <p className="muted">/health/ready：不就绪（node_not_member：本节点已被移出集群成员）</p>
        )}
        </div>
      </section>
      <section className="card">
        <h2>浏览器传输</h2>
        <p>上传直接使用浏览器文件选择器，无需启动本地程序。</p>
        <p className="muted">{supportsDirectoryDownload()
          ? "支持指定目录、整包下载与目录断点恢复。"
          : "当前浏览器支持 64 MiB 以内单文件下载；大文件和整包下载请使用 HTTPS 下的 Chrome 或 Edge。"}</p>
      </section>
      <section className="card">
        <h2>转换 Worker</h2>
        <p className="muted">
          Worker 状态经转换任务接口体现；当前部署未启用转换服务（接口 404/405）时显示为未启用。
        </p>
      </section>
    </div>
  );
}
