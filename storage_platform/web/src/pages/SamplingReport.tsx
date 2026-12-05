/**
 * 抽检与质量报表页（方案 §10.2）。
 *
 * - 数据来源：QC 派生包 `qc/index.json`（§11.2）的逐 episode 判定，以及
 *   `qc/sampling.json`（§10.2）的抽检档位与比例、抽中样本、按（任务 × 机器人 ×
 *   操作员）分层的池与已审计数、`adjust_basis` 统计、漏检率/误杀率的 Wilson 95%
 *   上界与验收结论。
 * - 报表缺失时退回按索引汇总，并标注比例是稳定期初值而不是实际档位。
 * - 包/版本切换期间清空上一份结果：QC 索引与抽样报表必须与当前查找条件成对更新。
 * - 迟到的旧响应按请求序号丢弃；新加载先 abort 上一次请求。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { ApiClient, QcIndex, SamplingReport, SpApiError } from "../api/client";
import { invalidateQcDiscovery } from "../annotation/qcDiscovery";

// 报表不可用时的比例初值（§10.2 稳定期）；实际比例以 QC 包 qc/sampling.json 为准。
const kPassRatio = 0.05;
const kRejectRatio = 0.20;
const kColdStartEpisodes = 100;

/**
 * 取某判定的抽检比例。
 *
 * @param decision PASS / REVIEW / REJECT。
 * @param nPool 该判定的数据池大小。
 * @returns 冷启动期（池 < kColdStartEpisodes）PASS/REJECT 全量，否则取稳定期比例；
 *   REVIEW 恒为 1。
 */
function ratioFor(decision: string, nPool: number): number {
  const bCold = nPool < kColdStartEpisodes;
  if (decision === "PASS") return bCold ? 1 : kPassRatio;
  if (decision === "REJECT") return bCold ? 1 : kRejectRatio;
  return 1;
}

/**
 * 百分比文案。
 *
 * @param optRate 0–1 的比例；null / undefined 表示无数据。
 * @returns 一位小数的百分比；无数据时为 "-"。
 */
function formatRate(optRate: number | null | undefined): string {
  return optRate === null || optRate === undefined ? "-" : `${(optRate * 100).toFixed(1)}%`;
}

/**
 * 验收结论文案。
 *
 * @param optOk 服务端给出的验收结果；null / undefined 按样本不足处理。
 * @param optRate Wilson 上界；null 时同样按样本不足处理。
 * @param fTarget 验收目标上界（0–1）。
 * @returns "达标（≤ x%）" / "未达标" / "样本不足"。
 */
function formatOk(optOk: boolean | null | undefined, optRate: number | null,
                  fTarget: number): string {
  if (optOk === null || optOk === undefined || optRate === null) return "样本不足";
  return optOk ? `达标（≤ ${(fTarget * 100).toFixed(1)}%）` : "未达标";
}

/**
 * 抽检与质量报表页。
 *
 * Props 要点：
 * - api / packageId / version：QC 派生包的查找条件。
 * - onBack：返回抽样列表，由上层切路由。
 * - 刷新会先失效 QC 发现缓存，再重查包与报表。
 */
export function SamplingReportPage({
  api,
  packageId,
  version,
  onBack,
}: {
  api: ApiClient;
  packageId: string;
  version: number;
  onBack: () => void;
}) {
  const [qcIndex, setQcIndex] = useState<QcIndex | null>(null);
  const [sampling, setSampling] = useState<SamplingReport | null>(null);
  const [absent, setAbsent] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [loading, setLoading] = useState(true);
  // 请求序号：切换项目后旧项目（含 findQcPackage 的多请求窗口）的迟到响应不得
  // 写入新项目界面；只有编号最新的加载可提交结果。
  const reqSeqRef = useRef(0);
  const abortRef = useRef<AbortController | null>(null);

  const load = useCallback(async (bRefreshQc = false) => {
    const nSeq = ++reqSeqRef.current;
    abortRef.current?.abort();
    const controller = new AbortController();
    abortRef.current = controller;
    setLoading(true);
    setError(null);
    // 包/版本切换期间不展示上一份 QC 或抽样报表；结果必须与当前查找条件成对更新。
    setQcIndex(null);
    setSampling(null);
    setAbsent(false);
    try {
      // QC 发现经共享缓存（§8.2）：与队列页/工作台共用一次发现结果，显式刷新时失效重查。
      if (bRefreshQc) invalidateQcDiscovery(api.scopeId);
      const found = await api.findQcPackage(packageId, version,
                                            { bRefresh: bRefreshQc, signal: controller.signal });
      if (nSeq !== reqSeqRef.current) return;
      if (found === null) {
        setAbsent(true);
        setQcIndex(null);
        setSampling(null);
      } else {
        setAbsent(false);
        const idx = await api.readQcEntry<QcIndex>(found.qcPackageId, found.qcVersion,
                                                   "qc/index.json", controller.signal);
        if (nSeq !== reqSeqRef.current) return;
        setQcIndex(idx);
        // 抽样报表可能缺失（旧 QC 包）：条目不存在退回索引汇总，读取失败照常抛出。
        try {
          const jsSampling = await api.readQcEntryOptional<SamplingReport>(
            found.qcPackageId, found.qcVersion, "qc/sampling.json", controller.signal);
          if (nSeq !== reqSeqRef.current) return;
          setSampling(jsSampling);
        } catch (e) {
          if (nSeq !== reqSeqRef.current) return;
          setSampling(null);
          setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
        }
      }
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return; // 迟到的旧错误不得覆盖新会话界面
      setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
    } finally {
      if (nSeq === reqSeqRef.current) setLoading(false);
    }
  }, [api, packageId, version]);

  useEffect(() => {
    void load(false);
    return () => abortRef.current?.abort();
  }, [load]);

  const counts = useMemo(() => {
    const map: Record<string, number> = { PASS: 0, REVIEW: 0, REJECT: 0 };
    for (const e of qcIndex?.episodes ?? []) {
      map[e.decision] = (map[e.decision] ?? 0) + 1;
    }
    return map;
  }, [qcIndex]);

  return (
    <div className="page">
      <div className="wb-bar">
        <button className="link" onClick={onBack}>← 返回抽样列表</button>
        {/* 页面主标题（WCAG 2.4.6）：h2 提为 h1，视觉由 .wb-bar h1 逐项对齐不变。 */}
        <h1>抽检与质量报表 · v{version}</h1>
        <span className="wb-spacer" />
        <button onClick={() => void load(true)} disabled={loading}>刷新</button>
      </div>

      {error && <p className="error" role="alert">{error}</p>}
      {loading && <p className="muted" role="status" aria-live="polite">读取报表…</p>}
      {absent && !loading && (
        <p className="muted" role="status" aria-live="polite">
          尚无 QC 结果（该版本未运行 lerobot-event-qc）。
        </p>
      )}

      {qcIndex !== null && (
        <>
          <p className="muted">
            规则版本 {qcIndex.qc_rule_version ?? "-"} · profile{" "}
            {qcIndex.robot_profile_version ?? "-"} · 共 {qcIndex.episodes.length} episode
          </p>
          <table className="list">
            <thead>
              <tr><th>判定</th><th>数量</th><th>抽检比例（初值）</th><th>预计抽检</th></tr>
            </thead>
            <tbody>
              {(["PASS", "REVIEW", "REJECT"] as const).map((strDecision) => {
                const n = counts[strDecision] ?? 0;
                const fRatio = ratioFor(strDecision, qcIndex.episodes.length);
                return (
                  <tr key={strDecision}>
                    <td><span className={"chip qc-" + strDecision.toLowerCase()}>{strDecision}</span></td>
                    <td>{n}</td>
                    <td>{Math.round(fRatio * 100)}%{n < kColdStartEpisodes && strDecision !== "REVIEW" ? "（冷启动全量）" : ""}</td>
                    <td>{Math.round(n * fRatio)}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
          {sampling === null ? (
            <p className="muted small">
              该 QC 包没有抽样报表（qc/sampling.json）：上表比例是稳定期初值。
              Wilson 上界、分层与 adjust_basis 统计需重跑 QC（阶段 C）。
            </p>
          ) : (
            <>
              {/* 小节标题：页面主标题已是 h1，这里用 h2 避免层级跳级；
                  .page-section-title 把它钉回 h3 原本的 UA 默认视觉。 */}
              <h2 className="page-section-title">抽检与置信区间（qc/sampling.json）</h2>
              <p className="muted small">
                档位 {sampling.stage} · 比例 PASS {Math.round(sampling.ratios.pass * 100)}% /
                REJECT {Math.round(sampling.ratios.reject * 100)}% · 数据池 PASS {sampling.pools.pass} /
                REVIEW {sampling.pools.review} / REJECT {sampling.pools.reject}
              </p>
              <table className="list">
                <thead>
                  <tr><th>指标</th><th>已审计</th><th>误差</th><th>Wilson 95% 上界</th>
                    <th>验收</th></tr>
                </thead>
                <tbody>
                  <tr>
                    <td>漏检率（PASS 池）</td>
                    <td>{sampling.audited.pass}</td>
                    <td>{sampling.errors.pass}</td>
                    <td>{formatRate(sampling.miss_rate_upper_95)}</td>
                    <td>{formatOk(sampling.acceptance.miss_rate_ok,
                                 sampling.miss_rate_upper_95,
                                 sampling.acceptance.target_upper)}</td>
                  </tr>
                  <tr>
                    <td>误杀率（REJECT 池）</td>
                    <td>{sampling.audited.reject}</td>
                    <td>{sampling.errors.reject}</td>
                    <td>{formatRate(sampling.false_kill_rate_upper_95)}</td>
                    <td>{formatOk(sampling.acceptance.false_kill_rate_ok,
                                 sampling.false_kill_rate_upper_95,
                                 sampling.acceptance.target_upper)}</td>
                  </tr>
                </tbody>
              </table>
              <p className="muted small">
                抽中人工复核：PASS {sampling.selected.pass.length} 条、REJECT{" "}
                {sampling.selected.reject.length} 条（已并入审核队列，可直接领取复核）。
                修正依据统计：
                {Object.keys(sampling.adjust_basis).length === 0
                  ? "（暂无人工审核记录）"
                  : Object.entries(sampling.adjust_basis)
                      .map(([strBasis, nCount]) => `${strBasis} ${nCount}`).join(" · ")}
              </p>
              <h2 className="page-section-title">分层（任务 × 机器人 × 操作员）</h2>
              <table className="list">
                <thead>
                  <tr><th>分层</th><th>池</th><th>冷启动</th><th>抽中</th><th>已审计</th></tr>
                </thead>
                <tbody>
                  {Object.entries(sampling.layers).map(([strLayer, jsLayer]) => (
                    <tr key={strLayer}>
                      <td>{strLayer}</td>
                      <td>{jsLayer.pool}</td>
                      <td>{jsLayer.coldstart}</td>
                      <td>{jsLayer.selected}</td>
                      <td>{jsLayer.audited}</td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </>
          )}
        </>
      )}
    </div>
  );
}
