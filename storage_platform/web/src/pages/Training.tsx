/**
 * 训练选数与交付：挑选合格数据组成清单，冻结后交付。
 *
 * - 需要 `training.deliver` 权限，否则整页替换为无权限提示。
 * - 选数草稿的未保存状态同时挂到页面导航守卫与 beforeunload，离开前必须确认。
 * - 冻结后的清单成员与内容不可修改，只能复制为新草稿；停用会阻断在线正式下载。
 * - 写操作按意图复用一个幂等键，失败重试不会重复推进工作流；换 api 实例即清空。
 * - 列表请求按自增代次校验，过期响应被丢弃；409 的 blockers 逐条展示原因。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, SpApiError, describeApiError } from "../api/client";
import { type QualityPage, type TrainingSnapshot, type SnapshotMember, qualityLabel } from "../api/workflow";
import { stagingArchive } from "../quality/stagingArchive";
import { useConfirmAction } from "../components/ConfirmDialog";
import { setNavigationGuard } from "../annotation/navGuard";

const kTrainingTabs = [
  ["eligible", "可选数据"],
  ["blocked", "条件未满足"],
  ["drafts", "选数草稿"],
  ["frozen", "已冻结清单"],
];

const kFilters = [
  ["task_id", "任务"],
  ["scene_id", "场景"],
  ["robot_id", "机器人"],
  ["collection_batch_id", "采集批次"],
] as const;

/**
 * 训练交付页。
 *
 * Props 要点：
 * - `api`：后端客户端；实例变化时作废在途动作与幂等键。
 * - `onOpen`：按包、版本、集号打开该集的证据视图。
 */
export function TrainingPage({ api, onOpen }: { api: ApiClient; onOpen: (strPackage: string, nVersion: number, nEpisode: number) => void }) {
  const [strTab, setStrTab] = useState("eligible");
  const [page, setPage] = useState<QualityPage | null>(null);
  const [arrSnapshots, setArrSnapshots] = useState<TrainingSnapshot[]>([]);
  const [selected, setSelected] = useState<TrainingSnapshot | null>(null);
  const [arrMembers, setArrMembers] = useState<SnapshotMember[]>([]);
  const [strName, setStrName] = useState("训练交付清单");
  const [strReason, setStrReason] = useState("");
  // 列表筛选（mapFilters）只驱动列表查询；草稿选择条件（mapSelection）属于草稿本身。
  // 两者独立：打开已有草稿不会覆盖当前可见筛选，改筛选也不改写已保存的来源说明。
  const [mapFilters, setMapFilters] = useState<Record<string, string>>({});
  const [mapSelection, setMapSelection] = useState<Record<string, unknown>>({});
  const [strCursor, setStrCursor] = useState<string | undefined>();
  const [strError, setStrError] = useState<string | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const [arrBlockers, setArrBlockers] = useState<{ package_id: string; episode_index: number; reasons: string[] }[]>([]);
  const nGeneration = useRef(0);
  const aliveRef = useRef(true);
  const apiRef = useRef(api);
  apiRef.current = api;
  const busyRef = useRef(false);
  const nActionRef = useRef(0);
  // 一次用户意图固定一组幂等键：网络失败后的重试复用同一键，绝不重复推进工作流。
  const mapIntentKeysRef = useRef(new Map<string, string>());
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const bDraftView = selected?.state !== "FROZEN";
  const bDirty = bDraftView && (
    selected === null
      ? arrMembers.length > 0
      : strName !== selected.name ||
        JSON.stringify(arrMembers) !== JSON.stringify(selected.members) ||
        JSON.stringify(mapSelection) !== JSON.stringify(selected.selection ?? {})
  );
  const dirtyRef = useRef(bDirty);
  dirtyRef.current = bDirty;

  const fnIntentKey = (strScope: string, jsPayload: unknown): { strKey: string; strMapKey: string } => {
    const strMapKey = `${strScope}|${JSON.stringify(jsPayload)}`;
    let strKey = mapIntentKeysRef.current.get(strMapKey);
    if (strKey === undefined) {
      strKey = crypto.randomUUID();
      mapIntentKeysRef.current.set(strMapKey, strKey);
    }
    return { strKey, strMapKey };
  };
  const fnConfirmDiscard = () => requestConfirm({
    strTitle: "放弃未保存的选数草稿？",
    strMessage: <p>当前选数成员或筛选条件尚未保存。离开后这些修改会丢失；已冻结清单不受影响。</p>,
    strConfirmLabel: "放弃修改并离开",
    strCancelLabel: "继续编辑",
    bDanger: true,
    arrDetails: [
      { strLabel: "当前成员", strValue: `${arrMembers.length} 集` },
      { strLabel: "清单名称", strValue: strName || "（未命名）" },
    ],
  });

  // 页面内导航（侧栏、证据跳转、浏览器前进/后退）统一先确认未保存选数。
  const fnConfirmDiscardRef = useRef(fnConfirmDiscard);
  fnConfirmDiscardRef.current = fnConfirmDiscard;
  useEffect(() => {
    setNavigationGuard(async () => (dirtyRef.current ? fnConfirmDiscardRef.current() : true));
    return () => setNavigationGuard(null);
  }, []);

  useEffect(() => {
    if (!bDirty || typeof window.addEventListener !== "function") return;
    const fnBeforeUnload = (evtUnload: BeforeUnloadEvent) => {
      evtUnload.preventDefault();
      evtUnload.returnValue = "";
    };
    window.addEventListener("beforeunload", fnBeforeUnload);
    return () => window.removeEventListener("beforeunload", fnBeforeUnload);
  }, [bDirty]);

  useEffect(() => {
    ++nActionRef.current;
    busyRef.current = false;
    setBBusy(false);
    mapIntentKeysRef.current.clear();
  }, [api]);

  // 注意：本组件的 apiRef 已在上方声明并逐帧同步。
  // load 不依赖 api：它随会话刷新重建，但那不是"要重拉数据"的信号。
  // 把 api 放进依赖，会让 403 → 刷新权限 → 新 api → effect 重置 →
  // 立刻重新 load → 再 403，形成零间隔循环（页面高频闪烁的成因）。
  const load = useCallback(async () => {
    const nCurrent = ++nGeneration.current;
    try {
      if (strTab === "eligible" || strTab === "blocked") {
        const jsPage = await apiRef.current.listQuality(
          { ...mapFilters, eligible: strTab === "eligible", limit: 50, cursor: strCursor },
          undefined,
          true,
        );
        if (nCurrent === nGeneration.current) setPage(jsPage);
      } else {
        const jsPage = await apiRef.current.listSnapshots();
        if (nCurrent === nGeneration.current) setArrSnapshots(jsPage.items);
      }
    } catch (err) {
      if (nCurrent === nGeneration.current) setStrError(describeApiError(err));
    }
  }, [strTab, mapFilters, strCursor]);

  useEffect(() => {
    aliveRef.current = true;
    setPage(null);
    setStrError(null);
    void load();
    return () => {
      aliveRef.current = false;
      ++nGeneration.current;
    };
  }, [load]);

  async function act(fnAction: () => Promise<void>) {
    if (busyRef.current) return;
    const nAction = ++nActionRef.current;
    busyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    setArrBlockers([]);
    try {
      await fnAction();
      if (aliveRef.current && apiRef.current === api) await load();
    } catch (err) {
      if (aliveRef.current && apiRef.current === api) {
        setStrError(describeApiError(err));
        if (err instanceof SpApiError) {
          const jsDetails = (err.details?.details ?? {}) as {
            blockers?: { package_id: string; episode_index: number; reasons: string[] }[];
          };
          setArrBlockers(jsDetails.blockers ?? []);
        }
      }
    } finally {
      if (aliveRef.current && nAction === nActionRef.current) {
        busyRef.current = false;
        setBBusy(false);
      }
    }
  }

  const bDraft = selected?.state !== "FROZEN";
  const strMemberKey = (jsMember: SnapshotMember) => `${jsMember.package_id}/${jsMember.episode_index}`;
  const setKeys = new Set(arrMembers.map(strMemberKey));

  async function openSnapshot(strId: string) {
    if (bDirty && !await fnConfirmDiscard()) return;
    const jsSnapshot = await api.getSnapshot(strId);
    if (!aliveRef.current || apiRef.current !== api) return;
    setSelected(jsSnapshot);
    setArrMembers(jsSnapshot.members);
    setStrName(jsSnapshot.name);
    // 完整恢复草稿的来源条件；不改动当前列表筛选。
    setMapSelection(jsSnapshot.selection ?? {});
  }

  async function saveDraft(): Promise<TrainingSnapshot> {
    // 新草稿以当前草稿选择条件为来源；打开已有草稿时其条件已恢复。
    const jsInput = { name: strName, members: arrMembers, selection: mapSelection };
    // 没有实质修改时直接返回已保存版本，避免冻结重试时无谓地推进草稿修订号。
    if (selected !== null && !bDirty) return selected;
    const strScope = selected === null
      ? "create"
      : `update:${selected.snapshot_id}:${selected.revision}`;
    const { strKey, strMapKey } = fnIntentKey(strScope, jsInput);
    const jsSaved = selected
      ? await api.snapshotAction(selected.snapshot_id, "update",
          { expected_revision: selected.revision, ...jsInput }, strKey)
      : await api.createSnapshot(jsInput, strKey);
    mapIntentKeysRef.current.delete(strMapKey);
    if (aliveRef.current && apiRef.current === api) {
      setSelected(jsSaved);
      setMapSelection(jsSaved.selection ?? mapSelection);
      setStrNote("选数草稿已保存");
    }
    return jsSaved;
  }

  async function freezeDraft() {
    if (!selected && arrMembers.length === 0) return;
    const bConfirmed = await requestConfirm({
      strTitle: "冻结这份训练交付清单？",
      strMessage: <p>冻结后清单成员与文件内容不可修改，只能复制为新草稿；后续停用会阻断在线正式交付。
        请确认成员、筛选条件与分组目标无误。</p>,
      strConfirmLabel: "冻结清单",
      strCancelLabel: "返回检查",
      bDanger: true,
      arrDetails: [
        { strLabel: "清单名称", strValue: strName || "（未命名）" },
        { strLabel: "成员", strValue: `${arrMembers.length} 集` },
        { strLabel: "分组目标", strValue: "80 / 10 / 10 · 种子 42" },
        { strLabel: "冻结后", strValue: "成员与内容不可修改" },
      ],
    });
    if (!bConfirmed) return;
    await act(async () => {
      const jsDraft = selected !== null && !bDirty ? selected : await saveDraft();
      const jsPayload = { expected_revision: jsDraft.revision };
      const { strKey, strMapKey } = fnIntentKey(`freeze:${jsDraft.snapshot_id}`, jsPayload);
      const jsFrozen = await api.snapshotAction(jsDraft.snapshot_id, "freeze", jsPayload, strKey);
      mapIntentKeysRef.current.delete(strMapKey);
      if (aliveRef.current && apiRef.current === api) {
        setSelected(jsFrozen);
        setStrNote("交付清单已冻结");
      }
    });
  }

  async function withdrawSnapshot() {
    if (!selected) return;
    const bConfirmed = await requestConfirm({
      strTitle: "停用这份交付清单？",
      strMessage: <p>停用会阻断该清单的在线正式下载，且无法撤回已经交付到线下的副本。
        原因会写入不可变流转记录。</p>,
      strConfirmLabel: "停用清单",
      strCancelLabel: "取消",
      bDanger: true,
      arrDetails: [
        { strLabel: "清单", strValue: `${selected.name}（${selected.snapshot_id.slice(0, 8)}）` },
        { strLabel: "成员", strValue: `${selected.members.length} 集` },
        { strLabel: "停用原因", strValue: strReason.trim() || "（未填写）" },
      ],
    });
    if (!bConfirmed) return;
    await act(async () => {
      const jsPayload = { expected_revision: selected.revision, reason: strReason };
      const { strKey, strMapKey } = fnIntentKey(`withdraw:${selected.snapshot_id}`, jsPayload);
      const jsNext = await api.snapshotAction(selected.snapshot_id, "withdraw", jsPayload, strKey);
      mapIntentKeysRef.current.delete(strMapKey);
      if (aliveRef.current && apiRef.current === api) setSelected(jsNext);
    });
  }

  if (!api.hasPermission("training.deliver")) {
    return <section className="card empty-state"><h1>没有训练交付权限</h1></section>;
  }

  const bDataTab = strTab === "eligible" || strTab === "blocked";

  return (
    <div className="page training-page">
      <header className="training-head">
        <div>
          <h1>训练选数与交付</h1>
          <p className="lede">选择合格数据，冻结后交付。</p>
        </div>
        <button disabled={bBusy} onClick={() => void load()}>
          {bBusy ? "刷新中…" : "刷新"}
        </button>
      </header>

      <div className="quality-tabs" role="tablist" aria-label="训练选数视图">
        {kTrainingTabs.map(([strKey, strLabel]) => (
          <button
            key={strKey}
            role="tab"
            id={`training-tab-${strKey}`}
            aria-controls="training-list-panel"
            aria-selected={strTab === strKey}
            className={"quality-tab" + (strTab === strKey ? " active" : "")}
            onClick={() => {
              setStrTab(strKey);
              setStrCursor(undefined);
            }}
          >{strLabel}</button>
        ))}
      </div>

      {strError && <p className="error" role="alert">{strError}</p>}
      {strNote && <p className="banner" role="status">{strNote}</p>}
      {arrBlockers.length > 0 && (
        <ul className="training-blockers" role="alert">
          {arrBlockers.map((jsItem) => (
            <li key={`${jsItem.package_id}/${jsItem.episode_index}`}>
              <span className="mono">{jsItem.package_id.slice(0, 8)}</span> · 第 {jsItem.episode_index} 集
              <span className="muted">：{jsItem.reasons.join("；")}</span>
            </li>
          ))}
        </ul>
      )}

      <div className="training-grid">
        <section
          className="card training-list"
          id="training-list-panel"
          role="tabpanel"
          aria-labelledby={`training-tab-${strTab}`}
        >
          {bDataTab && (
            <div className="training-filters">
              {kFilters.map(([strKey, strLabel]) => (
                <label className="field" key={strKey}>
                  <span>{strLabel}</span>
                  <input
                    value={mapFilters[strKey] ?? ""}
                    onChange={(e) => {
                      const mapNext = { ...mapFilters, [strKey]: e.target.value };
                      setMapFilters(mapNext);
                      // 列表筛选变化只影响查询；仅在尚无已打开草稿时，把它作为新草稿的来源条件。
                      if (selected === null) setMapSelection(mapNext);
                      setStrCursor(undefined);
                    }}
                  />
                </label>
              ))}
            </div>
          )}

          {bDataTab ? (
            <>
              <table className="training-table">
                <thead><tr>
                  <th className="training-check"><span className="visually-hidden">选择</span></th>
                  <th>数据</th>
                  <th>质量状态</th>
                  <th>训练条件</th>
                  <th><span className="visually-hidden">操作</span></th>
                </tr></thead>
                <tbody>
                  {page?.items.length === 0 && (
                    <tr><td colSpan={5} className="training-empty">没有符合当前条件的数据。</td></tr>
                  )}
                  {page?.items.map((jsFlow) => {
                    const strKey = strMemberKey(jsFlow);
                    return (
                      <tr key={strKey}>
                        <td className="training-check">
                          <input
                            type="checkbox"
                            aria-label={`选择 ${strKey}`}
                            checked={setKeys.has(strKey)}
                            disabled={bBusy || !bDraft || !jsFlow.training?.eligible}
                            onChange={(e) => setArrMembers(
                              e.target.checked
                                ? [...arrMembers, { package_id: jsFlow.package_id, episode_index: jsFlow.episode_index }]
                                : arrMembers.filter((jsItem) => strMemberKey(jsItem) !== strKey),
                            )}
                          />
                        </td>
                        <td>
                          <div className="training-id">
                            <strong className="mono" title={jsFlow.package_id}>
                              {jsFlow.package_id.slice(0, 8)}
                            </strong>
                            <span className="muted">第 {jsFlow.episode_index} 集</span>
                          </div>
                        </td>
                        <td><span className="state succeeded">{qualityLabel(jsFlow)}</span></td>
                        <td className="training-conditions">
                          {jsFlow.training?.eligible
                            ? <span className="muted">符合</span>
                            : <span className="muted">{jsFlow.training?.reasons.join("；")}</span>}
                        </td>
                        <td className="training-action">
                          <button onClick={() => onOpen(
                            jsFlow.package_id,
                            jsFlow.annotation_version ?? 1,
                            jsFlow.episode_index,
                          )}>证据</button>
                        </td>
                      </tr>
                    );
                  })}
                </tbody>
              </table>
              <div className="quality-pager">
                <button disabled={!strCursor} onClick={() => setStrCursor(undefined)}>第一页</button>
                <button disabled={!page?.next_cursor} onClick={() => setStrCursor(page?.next_cursor ?? undefined)}>下一页</button>
              </div>
            </>
          ) : (
            <table className="training-table">
              <thead><tr><th>清单</th><th>成员</th><th>状态</th>
                <th><span className="visually-hidden">操作</span></th></tr></thead>
              <tbody>
                {arrSnapshots.filter((jsItem) => strTab === "drafts"
                  ? jsItem.state === "DRAFT"
                  : jsItem.state === "FROZEN").length === 0 && (
                  <tr><td colSpan={4} className="training-empty">没有清单。</td></tr>
                )}
                {arrSnapshots.filter((jsItem) => strTab === "drafts"
                  ? jsItem.state === "DRAFT"
                  : jsItem.state === "FROZEN").map((jsItem) => (
                  <tr key={jsItem.snapshot_id}>
                    <td>
                      <div className="training-id">
                        <strong>{jsItem.name}</strong>
                        <span className="muted mono">{jsItem.snapshot_id.slice(0, 8)}</span>
                      </div>
                    </td>
                    <td className="mono">{jsItem.members.length}</td>
                    <td>
                      <span className={"state " + (jsItem.state === "DRAFT" ? "queued" : "succeeded")}>
                        {jsItem.state === "DRAFT"
                          ? "草稿"
                          : jsItem.delivery_status === "WITHDRAWN" ? "已停用" : "已冻结"}
                      </span>
                    </td>
                    <td className="training-action">
                      <button disabled={bBusy} onClick={() => void act(() => openSnapshot(jsItem.snapshot_id))}>打开</button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </section>

        <aside className="card training-draft">
          <div className="training-draft-head">
            <div>
              <h2>{selected ? (bDraft ? "当前草稿" : "固定清单") : "新选数草稿"}</h2>
              {selected && <span className="muted mono small">{selected.snapshot_id.slice(0, 8)}</span>}
            </div>
            <button disabled={bBusy} onClick={() => {
              void (async () => {
                if (bDirty && !await fnConfirmDiscard()) return;
                setSelected(null);
                setArrMembers([]);
                setStrName("训练交付清单");
                // 新草稿的来源条件从当前可见筛选开始。
                setMapSelection({ ...mapFilters });
              })();
            }}>新建</button>
          </div>

          <label className="field">
            <span>名称</span>
            <input value={strName} disabled={bBusy || !bDraft}
              onChange={(e) => setStrName(e.target.value)} />
          </label>

          <div className="training-count">
            <strong className="mono">{arrMembers.length}</strong>
            <span className="muted">集</span>
            <span className="muted small training-split">80 / 10 / 10 · 种子 42</span>
          </div>

          <details className="training-members">
            <summary>成员</summary>
            {arrMembers.length === 0
              ? <p className="muted small">从左侧选择符合条件的数据。</p>
              : arrMembers.map((jsItem) => (
                <div className="training-member" key={strMemberKey(jsItem)}>
                  <span className="mono">{jsItem.package_id.slice(0, 8)}</span>
                  <span className="muted">第 {jsItem.episode_index} 集</span>
                  {bDraft && <button onClick={() => setArrMembers(
                    arrMembers.filter((jsOld) => strMemberKey(jsOld) !== strMemberKey(jsItem)),
                  )}>移除</button>}
                </div>
              ))}
          </details>

          {bDraft ? (
            <div className="training-actions">
              <button disabled={bBusy || arrMembers.length === 0}
                onClick={() => void act(async () => { await saveDraft(); })}>保存选数草稿</button>
              <button className="primary" disabled={bBusy || arrMembers.length === 0}
                onClick={() => void freezeDraft()}>冻结交付清单</button>
            </div>
          ) : (
            <div className="training-frozen">
              <p className="muted small">
                {selected?.delivery_status === "WITHDRAWN"
                  ? `已停用：${selected.withdrawal?.reason
                      ?? selected.withdrawals?.[selected.withdrawals.length - 1]?.reason
                      ?? "引用版本存在质量问题"}`
                  : "已冻结，内容不可修改。"}
              </p>
              <div className="training-actions">
                <button disabled={bBusy || selected?.delivery_status !== "ACTIVE"}
                  onClick={() => void act(async () => {
                    if (!selected) return;
                    const jsExport = await api.exportSnapshot(selected.snapshot_id);
                    if (!aliveRef.current || apiRef.current !== api) return;
                    const strUrl = URL.createObjectURL(stagingArchive(jsExport.files ?? {}));
                    const elAnchor = document.createElement("a");
                    elAnchor.href = strUrl;
                    elAnchor.download = `training-${selected.snapshot_id}.zip`;
                    elAnchor.click();
                    window.setTimeout(() => URL.revokeObjectURL(strUrl), 1000);
                  })}>下载证据包</button>
                <button disabled={bBusy} onClick={() => {
                  setSelected(null);
                  setStrName(`${strName}（副本）`);
                  setStrNote("已复制为新草稿");
                }}>复制为新草稿</button>
              </div>
              <label className="field">
                <span>停用原因</span>
                <input value={strReason} onChange={(e) => setStrReason(e.target.value)} />
              </label>
              <button disabled={bBusy || !strReason.trim() || selected?.delivery_status !== "ACTIVE"}
                onClick={() => void withdrawSnapshot()}>停用此清单</button>
            </div>
          )}
        </aside>
      </div>
      {elConfirm}
    </div>
  );
}
