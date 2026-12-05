/**
 * 血缘查询入口（§7.1、§15.2 的 /lineage）。
 *
 * - 先读 capability：关闭时只展示原因与历史入口，不提供新查询。
 * - 实体类型 + 精确 ID/版本/集号/摘要，不提供“最新版本”或昵称解析。
 * - trace/impact 切换只改变 POST 路由；用途过滤不选 = 全部（请求省略 purposes）。
 * - 可选历史水位：省略表示最新已提交水位；0 表示空图（两者语义不同）。
 * - 每次提交开启新请求代际：切换类型/方向或重新提交后，旧响应不导航、不覆盖界面。
 */

import { useEffect, useMemo, useRef, useState, type FormEvent } from "react";
import type { LineageDirection } from "../../api/lineage";
import { freshLineageKey } from "../../api/lineage";
import {
  buildQueryCreate,
  createRequestGeneration,
  directionLabel,
  directionNotice,
  entityKindLabel,
  entityRefFields,
  fieldError,
  kLineageEntityKinds,
  kLineagePurposes,
  purposeLabel,
  type LineageEntityKind,
  type LineageFieldError,
} from "./model";
import {
  CapabilityBanner,
  LineageErrorNotice,
  LineageHistoryLinks,
  useLineageCapability,
  useLineageClient,
  type LineagePageContext,
} from "./shared";
import styles from "./lineage.module.css";

/** 查询入口页。 */
export function LineageEntryPage({
  lineage,
  onOpenQuery,
}: {
  lineage: LineagePageContext;
  onOpenQuery: (strQueryId: string) => void;
}) {
  const client = useLineageClient(lineage);
  const cap = useLineageCapability(client);
  const [kind, setKind] = useState<LineageEntityKind>("episode");
  const [refValues, setRefValues] = useState<Record<string, string>>({});
  const [direction, setDirection] = useState<LineageDirection>("TRACE");
  const [purposes, setPurposes] = useState<string[]>([...kLineagePurposes]);
  const [maxDepth, setMaxDepth] = useState("");
  const [maxNodes, setMaxNodes] = useState("");
  const [maxEdges, setMaxEdges] = useState("");
  const [limit, setLimit] = useState("");
  const [asOf, setAsOf] = useState("");
  const [errors, setErrors] = useState<LineageFieldError[]>([]);
  const [submitError, setSubmitError] = useState<unknown>(null);
  const [submitting, setSubmitting] = useState(false);
  const genRef = useRef(createRequestGeneration());
  // 同一次提交意图的幂等键：失败重试复用；输入变化或成功离开后另生成。
  const attemptKeyRef = useRef<{ signature: string; key: string } | null>(null);

  // 离开页面后不因迟到响应导航到报告。
  useEffect(
    () => () => {
      genRef.current.begin();
    },
    [],
  );

  const fields = useMemo(() => entityRefFields(kind), [kind]);
  const bBlocked = !cap.status.canQuery;
  const limits = cap.status.limits;

  /** 切换类型/方向即作废在途提交：旧 root 的结果不得打开新报告。 */
  const invalidate = () => {
    genRef.current.begin();
    attemptKeyRef.current = null;
    setSubmitting(false);
    setErrors([]);
    setSubmitError(null);
  };

  const onKindChange = (strKind: LineageEntityKind) => {
    setKind(strKind);
    setRefValues({});
    invalidate();
  };

  const onDirectionChange = (strDirection: LineageDirection) => {
    setDirection(strDirection);
    invalidate();
  };

  const togglePurpose = (strPurpose: string) => {
    setPurposes((current) =>
      current.includes(strPurpose)
        ? current.filter((item) => item !== strPurpose)
        : [...current, strPurpose],
    );
  };

  const onSubmit = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    if (bBlocked) return;
    setErrors([]);
    setSubmitError(null);
    const result = buildQueryCreate({
      kind,
      refValues,
      direction,
      purposes,
      maxDepth,
      maxNodes,
      maxEdges,
      limit,
      asOf,
      supportedKinds: cap.status.supportedKinds.length > 0 ? cap.status.supportedKinds : undefined,
      limits: limits ?? null,
    });
    if (!result.ok) {
      setErrors(result.errors);
      return;
    }
    // 水位先做本地说明，服务端仍是最终裁决（400 / 503）。
    const nAsOf = result.body.as_of_registration_seq;
    if (nAsOf !== undefined && cap.status.registrationSeq !== null && nAsOf > cap.status.registrationSeq) {
      setErrors([
        {
          field: "asOf",
          message: `不得高于当前登记水位 ${cap.status.registrationSeq}（服务端会返回 400 lineage_watermark_out_of_range）`,
        },
      ]);
      return;
    }
    const token = genRef.current.begin();
    // 幂等键绑定“这次输入 + 水位选择”：响应丢失后重试会复用，用户改输入则换新键。
    const strSignature = JSON.stringify(result.body);
    const strKey =
      attemptKeyRef.current?.signature === strSignature
        ? attemptKeyRef.current.key
        : freshLineageKey(result.direction === "TRACE" ? "trace" : "impact");
    attemptKeyRef.current = { signature: strSignature, key: strKey };
    setSubmitting(true);
    try {
      const page =
        result.direction === "TRACE"
          ? await client.trace(result.body, { idempotencyKey: strKey })
          : await client.impact(result.body, { idempotencyKey: strKey });
      if (!genRef.current.isCurrent(token)) return;
      onOpenQuery(page.query_id);
    } catch (e) {
      if (!genRef.current.isCurrent(token)) return;
      setSubmitError(e);
    } finally {
      setSubmitting(false);
    }
  };

  return (
    <div className={`page ${styles.page}`}>
      <div className="page-head">
        <h1>数据血缘</h1>
        <p className="lede">
          按精确实体身份追溯来源或查询影响。查询结果保存为固定水位报告；本页不会把名字解析成
          latest，也不会因新导入改写旧报告。
        </p>
      </div>

      <CapabilityBanner load={cap} />

      <form className="card" onSubmit={(event) => void onSubmit(event)} aria-busy={submitting}>
        <div className={styles.sectionHead}>
          <h2>查询条件</h2>
          <span className={styles.hint}>
            {bBlocked
              ? "当前不能发起新查询（见上方原因）。"
              : "所有条件都会固定在报告里；续页与导出沿用同一水位。"}
          </span>
        </div>

        <div className={styles.formGrid}>
          <label className={styles.field}>
            <span>实体类型</span>
            <select
              value={kind}
              disabled={bBlocked || submitting}
              onChange={(event) => onKindChange(event.target.value as LineageEntityKind)}
            >
              {kLineageEntityKinds.map((strKind) => (
                <option value={strKind} key={strKind}>
                  {entityKindLabel(strKind)}
                </option>
              ))}
            </select>
            {fieldError(errors, "kind") !== null && (
              <span className={styles.fieldError}>{fieldError(errors, "kind")}</span>
            )}
          </label>

          <label className={styles.field}>
            <span>查询方向</span>
            <select
              value={direction}
              disabled={bBlocked || submitting}
              onChange={(event) => onDirectionChange(event.target.value as LineageDirection)}
            >
              <option value="TRACE">{directionLabel("TRACE")}</option>
              <option value="IMPACT">{directionLabel("IMPACT")}</option>
            </select>
          </label>
        </div>

        <p className={styles.hint}>{directionNotice(direction)}</p>

        <div className={styles.formGrid}>
          {fields.map((spec) => {
            const strError = fieldError(errors, spec.key);
            const strValue = refValues[spec.key] ?? "";
            return (
              <label className={styles.field} key={spec.key}>
                <span>
                  {spec.label}
                  {spec.required ? "" : "（可选）"}
                </span>
                {spec.kind === "integer" ? (
                  <input
                    type="number"
                    inputMode="numeric"
                    min={spec.min ?? 0}
                    step={1}
                    value={strValue}
                    placeholder={spec.placeholder ?? ""}
                    disabled={bBlocked || submitting}
                    onChange={(event) =>
                      setRefValues((current) => ({ ...current, [spec.key]: event.target.value }))
                    }
                  />
                ) : (
                  <input
                    className={spec.kind === "text" ? undefined : "mono"}
                    value={strValue}
                    placeholder={spec.placeholder ?? ""}
                    spellCheck={false}
                    autoComplete="off"
                    disabled={bBlocked || submitting}
                    onChange={(event) =>
                      setRefValues((current) => ({ ...current, [spec.key]: event.target.value }))
                    }
                  />
                )}
                {spec.help !== undefined && <span className={styles.fieldHint}>{spec.help}</span>}
                {strError !== null && <span className={styles.fieldError}>{strError}</span>}
              </label>
            );
          })}
        </div>

        <fieldset className={styles.field} disabled={bBlocked || submitting}>
          <legend className={styles.fieldHint}>
            用途过滤（跨分支保留必要桥接边；全不选 = 全部用途；planning/diagnostic 首版不支持）
          </legend>
          <div className={styles.checkRow}>
            {kLineagePurposes.map((strPurpose) => (
              <label className={styles.checkItem} key={strPurpose}>
                <input
                  type="checkbox"
                  checked={purposes.includes(strPurpose)}
                  onChange={() => togglePurpose(strPurpose)}
                />
                <span>{purposeLabel(strPurpose)}</span>
              </label>
            ))}
          </div>
          <div className={styles.actions}>
            <button type="button" onClick={() => setPurposes([...kLineagePurposes])}>
              全选
            </button>
            <button type="button" onClick={() => setPurposes([])}>
              全不选（= 全部）
            </button>
          </div>
          {fieldError(errors, "purposes") !== null && (
            <span className={styles.fieldError}>{fieldError(errors, "purposes")}</span>
          )}
        </fieldset>

        <details>
          <summary className={styles.hint}>遍历限制与历史水位（可选；省略取服务端默认）</summary>
          <div className={`${styles.formGrid} ${styles.formGridTight}`}>
            <label className={styles.field}>
              <span>max_depth（1–{limits ? limits.max_depth : 32}）</span>
              <input
                type="number"
                inputMode="numeric"
                min={1}
                max={limits ? limits.max_depth : 32}
                step={1}
                value={maxDepth}
                placeholder={limits ? String(limits.max_depth_default) : "16"}
                disabled={bBlocked || submitting}
                onChange={(event) => setMaxDepth(event.target.value)}
              />
              {fieldError(errors, "maxDepth") !== null && (
                <span className={styles.fieldError}>{fieldError(errors, "maxDepth")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>max_nodes（1–{limits ? limits.max_nodes : 5000}）</span>
              <input
                type="number"
                inputMode="numeric"
                min={1}
                max={limits ? limits.max_nodes : 5000}
                step={1}
                value={maxNodes}
                placeholder={limits ? String(limits.max_nodes_default) : "1000"}
                disabled={bBlocked || submitting}
                onChange={(event) => setMaxNodes(event.target.value)}
              />
              {fieldError(errors, "maxNodes") !== null && (
                <span className={styles.fieldError}>{fieldError(errors, "maxNodes")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>max_edges（1–{limits ? limits.max_edges : 20000}）</span>
              <input
                type="number"
                inputMode="numeric"
                min={1}
                max={limits ? limits.max_edges : 20000}
                step={1}
                value={maxEdges}
                placeholder={limits ? String(limits.max_edges_default) : "5000"}
                disabled={bBlocked || submitting}
                onChange={(event) => setMaxEdges(event.target.value)}
              />
              {fieldError(errors, "maxEdges") !== null && (
                <span className={styles.fieldError}>{fieldError(errors, "maxEdges")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>每页总记录数（1–200）</span>
              <input
                type="number"
                inputMode="numeric"
                min={1}
                max={200}
                step={1}
                value={limit}
                placeholder="50"
                disabled={bBlocked || submitting}
                onChange={(event) => setLimit(event.target.value)}
              />
              {fieldError(errors, "limit") !== null && (
                <span className={styles.fieldError}>{fieldError(errors, "limit")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>as_of_registration_seq（0 = 空图；省略 = 最新已提交）</span>
              <input
                type="number"
                inputMode="numeric"
                min={0}
                step={1}
                value={asOf}
                placeholder="省略"
                disabled={bBlocked || submitting}
                onChange={(event) => setAsOf(event.target.value)}
              />
              <span className={styles.fieldHint}>
                当前登记水位 {cap.status.registrationSeq ?? "未知"}；索引水位{" "}
                {cap.status.indexWatermark ?? "未知"}。大于登记水位会被拒绝（400），
                大于索引水位会返回 503 lineage_index_not_ready。
              </span>
              {fieldError(errors, "asOf") !== null && (
                <span className={styles.fieldError}>{fieldError(errors, "asOf")}</span>
              )}
            </label>
          </div>
        </details>

        <div className={styles.actions}>
          <button type="submit" className="primary" disabled={bBlocked || submitting}>
            {submitting
              ? "查询中…"
              : direction === "TRACE"
                ? "查询来源（POST /trace）"
                : "查询影响（POST /impact）"}
          </button>
          {bBlocked && <span className={styles.hint}>血缘能力不可用：已禁用提交。</span>}
        </div>

        {submitError !== null && <LineageErrorNotice error={submitError} title="查询失败" />}
      </form>

      <section className="card">
        <div className={styles.sectionHead}>
          <h2>报告与历史入口</h2>
        </div>
        <p className={styles.hint}>
          查询成功后进入固定报告页：分页按 cursor 续读，导出 JSON/CSV 沿用同一水位与条件。
          证据详情、导入任务与矛盾处理各有独立路由。
        </p>
        <LineageHistoryLinks />
      </section>
    </div>
  );
}
