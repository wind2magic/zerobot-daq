/**
 * 采集任务创建时的主动学习计划来源选择（Phase 3，懒加载）。
 *
 * - 只展示已确认计划；优先从计划列表选择，也可粘贴精确 plan_id/revision 读取。
 * - `plan_ref` 只取计划 GET 的权威 `.plan_ref`，页面不计算/补齐 sha256。
 * - 分组逐个展示真实 recollection_target，不跨组求和。
 * - 选择成功后由页面在提交前再次校验任务/场景与正目标。
 */

import { useCallback, useEffect, useId, useRef, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import { CopyableId } from "../components/CopyableId";
import {
  isPlanId, planRefJson, readPlanDetail, readPlanList, selectionFromPlanGroup,
  validatePlanSourceSelection,
  type PlanDetail, type PlanListItem, type PlanSourceSelection,
} from "./planSource";
import styles from "../pages/collectionTask.module.css";

function ErrorText({ strError }: { strError: string | null }) {
  if (strError === null || strError === "") return null;
  return <p className={styles.fieldError} role="alert">{strError}</p>;
}

/** 计划固定引用完整 JSON 复制；缺失时不显示。 */
function PlanRefValue({ strJson }: { strJson: string | null }) {
  const [bCopied, setBCopied] = useState(false);
  const timerRef = useRef(0);
  useEffect(() => () => window.clearTimeout(timerRef.current), []);
  if (strJson === null) return null;
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(strJson);
      setBCopied(true);
      window.clearTimeout(timerRef.current);
      timerRef.current = window.setTimeout(() => setBCopied(false), 1600);
    } catch {
      setBCopied(false);
    }
  };
  return (
    <span className={styles.refCopy}>
      <span className={styles.refLabel}>plan_ref JSON</span>
      <code className={styles.refCode} title={strJson}>{strJson.replace(/\s+/g, " ")}</code>
      <button type="button" className={styles.copyBtn} aria-label="复制计划固定引用 JSON" onClick={() => void copy()}>
        {bCopied ? "已复制" : "复制 JSON"}
      </button>
      <span role="status" aria-live="polite" className={styles.srOnly}>{bCopied ? "计划固定引用已复制" : ""}</span>
    </span>
  );
}

export interface PlanSourcePickerProps {
  api: ApiClient;
  /** 当前创建表单的任务 / 场景，用于匹配真实分组。 */
  strTaskId: string;
  strSceneId: string;
  selection: PlanSourceSelection | null;
  bEnabled: boolean;
  onChange: (selection: PlanSourceSelection | null) => void;
}

/**
 * 可选计划来源选择器。父页面只在 `plan_source_enabled === true` 时渲染；
 * 未选择时创建任务不发送 source。
 */
export function PlanSourcePicker({
  api, strTaskId, strSceneId, selection, bEnabled, onChange,
}: PlanSourcePickerProps) {
  const idPrefix = useId();
  const [arrPlans, setArrPlans] = useState<PlanListItem[]>([]);
  const [bListLoading, setBListLoading] = useState(false);
  const [strListError, setStrListError] = useState<string | null>(null);
  const [strPlanId, setStrPlanId] = useState(selection?.plan_ref.plan_id ?? "");
  const [strRevision, setStrRevision] = useState(
    selection !== null ? String(selection.plan_ref.revision) : "",
  );
  const [optDetail, setOptDetail] = useState<PlanDetail | null>(null);
  const [bDetailLoading, setBDetailLoading] = useState(false);
  const [strError, setStrError] = useState<string | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);
  const bMountedRef = useRef(false);
  const apiRef = useRef(api);
  apiRef.current = api;
  const nListTokenRef = useRef(0);
  const nDetailTokenRef = useRef(0);

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  const loadPlanList = useCallback(async () => {
    const nToken = ++nListTokenRef.current;
    setBListLoading(true);
    setStrListError(null);
    try {
      const jsPage = await api.activeLearningList<unknown>("plans");
      if (!bMountedRef.current || apiRef.current !== api || nListTokenRef.current !== nToken) return;
      setArrPlans(readPlanList(jsPage).map((item) => ({
        ...item,
        // 旧列表可能只给 status=confirmed 而没有 confirmed_revision；仍按真实
        // 最新 revision 读取确认版详情，最终以 GET 的 plan_ref 为准。
        confirmed_revision: item.confirmed_revision >= 1
          ? item.confirmed_revision
          : item.status === "confirmed" && item.revision !== null ? item.revision : 0,
      })).filter((item) => item.confirmed_revision >= 1));
    } catch (err) {
      if (bMountedRef.current && apiRef.current === api && nListTokenRef.current === nToken) {
        setStrListError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && apiRef.current === api) setBListLoading(false);
    }
  }, [api]);

  useEffect(() => {
    void loadPlanList();
  }, [loadPlanList]);

  const loadPlanDetail = useCallback(async (strId: string, nRevision: number) => {
    if (!isPlanId(strId) || !Number.isSafeInteger(nRevision) || nRevision < 1) {
      setStrError("计划编号需为 32 位小写十六进制，修订号需为正整数。");
      setOptDetail(null);
      return;
    }
    const nToken = ++nDetailTokenRef.current;
    setBDetailLoading(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsPlan = await api.activeLearningPlan<unknown>(strId, nRevision);
      if (!bMountedRef.current || apiRef.current !== api || nDetailTokenRef.current !== nToken) return;
      const detail = readPlanDetail(jsPlan);
      if (detail === null) {
        setOptDetail(null);
        setStrError("计划详情无法识别。");
        return;
      }
      setOptDetail(detail);
      setStrPlanId(detail.plan_id);
      setStrRevision(String(detail.revision));
      setStrNote(detail.plan_ref === null
        ? "该修订没有权威 plan_ref（未确认或不是确认版）；不能作为采集任务来源。"
        : "已读取权威计划固定引用；请选择与当前任务/场景匹配且复采目标为正的分组。");
    } catch (err) {
      if (bMountedRef.current && apiRef.current === api && nDetailTokenRef.current === nToken) {
        setOptDetail(null);
        setStrError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && apiRef.current === api) setBDetailLoading(false);
    }
  }, [api]);

  function setPlanInputs(strId: string, strRev: string) {
    setStrPlanId(strId);
    setStrRevision(strRev);
    setOptDetail(null);
    setStrError(null);
    setStrNote(null);
  }

  function useGroup(group: PlanDetail["groups"][number]) {    if (optDetail === null) return;
    const next = selectionFromPlanGroup(optDetail, group);
    if (next === null) {
      setStrError("该计划没有权威固定引用，不能选择为来源。");
      return;
    }
    const check = validatePlanSourceSelection(next, strTaskId, strSceneId);
    onChange(next);
    setStrNote(check.ok
      ? `已选择 ${group.task_id} / ${group.scene_id}，复采目标 ${group.recollection_target}。`
      : `${check.error} 已选择该真实分组；提交前请修正任务/场景或重新选择。`);
  }

  if (!bEnabled) return null;

  const strPlanRefJson = optDetail !== null ? planRefJson(optDetail.plan_ref) : null;
  const arrSelectable = arrPlans.filter((item) => item.confirmed_revision >= 1);
  const selectedCheck = selection !== null
    ? validatePlanSourceSelection(selection, strTaskId, strSceneId)
    : null;

  return (
    <div className={styles.planSourcePicker} aria-labelledby={`${idPrefix}-plan-source`}>
      <div className={styles.sectionHead}>
        <h4 id={`${idPrefix}-plan-source`} className={styles.subHead}>主动学习计划来源（可选）</h4>
        <button type="button" onClick={() => void loadPlanList()} disabled={bListLoading}>
          {bListLoading ? "刷新中…" : "刷新已确认计划"}
        </button>
      </div>
      <p className={styles.footnote}>
        只使用计划 GET 返回的权威 <code>plan_ref</code>，不计算或补齐 sha256；
        任务/场景必须与所选真实分组一致，且复采目标为正。未选择时创建普通采集任务。
      </p>

      <div className={styles.lookupRow}>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-plan-list`}>已确认计划</label>
          <select
            id={`${idPrefix}-plan-list`}
            value=""
            onChange={(e) => {
              const strValue = e.target.value;
              const item = arrSelectable.find((p) => `${p.plan_id}|${p.confirmed_revision}` === strValue);
              if (item === undefined) return;
              setPlanInputs(item.plan_id, String(item.confirmed_revision));
              void loadPlanDetail(item.plan_id, item.confirmed_revision);
            }}
            disabled={bListLoading || arrSelectable.length === 0}
          >
            <option value="">
              {arrSelectable.length === 0 ? "没有已确认计划" : "选择一个已确认计划版本"}
            </option>
            {arrSelectable.map((item) => (
              <option key={`${item.plan_id}|${item.confirmed_revision}`} value={`${item.plan_id}|${item.confirmed_revision}`}>
                {item.plan_id.slice(0, 12)}… · 确认版 r{item.confirmed_revision}
              </option>
            ))}
          </select>
          {strListError !== null && <ErrorText strError={`计划列表读取失败：${strListError}`} />}
        </div>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-plan-id`}>精确 plan_id</label>
          <input id={`${idPrefix}-plan-id`} value={strPlanId}
            onChange={(e) => setPlanInputs(e.target.value, strRevision)}
            onKeyDown={(e) => {
              if (e.key === "Enter") {
                e.preventDefault();
                void loadPlanDetail(strPlanId.trim(), Number(strRevision));
              }
            }}
            placeholder="32 位小写十六进制" autoComplete="off" spellCheck={false} />
        </div>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-plan-rev`}>revision</label>
          <input id={`${idPrefix}-plan-rev`} type="number" min={1} step={1} inputMode="numeric"
            value={strRevision} onChange={(e) => setPlanInputs(strPlanId, e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Enter") {
                e.preventDefault();
                void loadPlanDetail(strPlanId.trim(), Number(strRevision));
              }
            }} />
        </div>
        <button type="button" disabled={bDetailLoading}
          onClick={() => void loadPlanDetail(strPlanId.trim(), Number(strRevision))}>
          {bDetailLoading ? "读取中…" : "读取计划"}
        </button>
      </div>

      <ErrorText strError={strError} />
      {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

      {optDetail !== null && (
        <div className={styles.planSourceDetail}>
          <div className={styles.handoverRow}>
            <BadgeLikePlanStatus strStatus={optDetail.status} />
            <CopyableId value={optDetail.plan_id} label="计划编号" head={16} />
            <span className={styles.muted}>修订 r{optDetail.revision} · 确认版 r{optDetail.confirmed_revision || "—"}</span>
            <PlanRefValue strJson={strPlanRefJson} />
          </div>
          {optDetail.plan_ref === null && (
            <p className={styles.fieldError} role="alert">该版本没有权威 plan_ref，不能作为采集任务来源。</p>
          )}
          {optDetail.groups.length === 0 ? (
            <p className={styles.muted}>该计划没有可读取的分组。</p>
          ) : (
            <ul className={styles.historyList}>
              {optDetail.groups.map((group, nIndex) => {
                const bMatch = group.task_id === strTaskId.trim() && group.scene_id === strSceneId.trim();
                const bPositive = group.recollection_target > 0;
                const bSelected = selection !== null &&
                  selection.group.task_id === group.task_id &&
                  selection.group.scene_id === group.scene_id &&
                  selection.plan_ref.plan_id === optDetail.plan_id &&
                  selection.plan_ref.revision === optDetail.revision;
                return (
                  <li key={`${group.task_id}|${group.scene_id}|${nIndex}`} className={styles.historyItem}>
                    <div className={styles.historyRow}>
                      <code className={styles.mono}>{group.task_id} / {group.scene_id}</code>
                      <span className={styles.muted}>复采目标 {group.recollection_target}</span>
                      {bMatch ? <span className={styles.obsOk}>与当前任务/场景匹配</span> :
                        <span className={styles.obsBad}>与当前任务/场景不一致</span>}
                      {!bPositive && <span className={styles.obsBad}>目标为 0，不能作为来源</span>}
                    </div>
                    <div className={styles.formActions}>
                      <button type="button" disabled={optDetail.plan_ref === null || !bPositive}
                        onClick={() => useGroup(group)}>
                        {bSelected ? "已选择此分组" : "使用此分组"}
                      </button>
                    </div>
                  </li>
                );
              })}
            </ul>
          )}
          <p className={styles.footnote}>目标按分组逐一展示，不相加；服务端仍会重新核对计划、分组与来源。</p>
        </div>
      )}

      {selection !== null && (
        <div className={styles.planSourceSelected}>
          <div className={styles.handoverRow}>
            <span className={styles.subHead}>已选择来源</span>
            <CopyableId value={selection.plan_ref.plan_id} label="计划" head={16} />
            <span className={styles.muted}>r{selection.plan_ref.revision} · {selection.group.task_id} / {selection.group.scene_id}</span>
            <span className={styles.muted}>复采目标 {selection.group.recollection_target}</span>
          </div>
          {selectedCheck !== null && !selectedCheck.ok && (
            <p className={styles.fieldError} role="alert">{selectedCheck.error}</p>
          )}
          <div className={styles.formActions}>
            <button type="button" onClick={() => { onChange(null); setStrNote("已清除计划来源；创建普通采集任务。"); }}>
              清除来源
            </button>
          </div>
        </div>
      )}
    </div>
  );
}

/** 计划状态徽标（避免把草稿显示成已确认）。 */
function BadgeLikePlanStatus({ strStatus }: { strStatus: string }) {
  const strLabel = strStatus === "confirmed" ? "已确认" : strStatus === "draft" ? "草稿" : strStatus || "状态未知";
  const strClass = strStatus === "confirmed" ? styles.badge_green : strStatus === "draft" ? styles.badge_blue : styles.badge_gray;
  return <span className={`${styles.badge} ${strClass}`}>{strLabel}</span>;
}

export default PlanSourcePicker;
