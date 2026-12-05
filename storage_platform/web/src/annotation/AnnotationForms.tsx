/**
 * 标注工作台的独立子组件：结果/失败原因表单、标签预设编辑器、保存状态文案。
 *
 * - 只依赖 API 类型与 annotation/model 的固定词表，不持有页面级状态。
 * - 两个组件都包 memo：播放期间页面约 15Hz 重渲染，props 稳定时跳过子树重建。
 * - 可访问性：常驻错误文本用 aria-describedby 挂到对应控件，瞬态越界用 role=alert。
 */

import { memo, useEffect, useState } from "react";

import {
  AnnotationEpisodeRecord,
  AnnotationFailureReason,
  AnnotationLabel,
  AnnotationOutcome,
} from "../api/client";
import {
  formatUs,
  kFailureReasonList, kFailureReasonText, kMaxFailures, kOutcomeList, kOutcomeText,
} from "../annotation/model";
import { firstActiveLabelId } from "../annotation/EventTimeline";

/**
 * 把失败时刻文本解析成微秒。
 *
 * @param str 输入文本。
 * @returns 微秒；解析失败返回 null，输入态保留原文并标 invalid。
 * @note 接受三种口径：mm:ss.mmm、十进制秒、纯整数（按微秒，兼容直接粘贴数字）。
 */
function parseFailAtText(str: string): number | null {
  const s = str.trim();
  if (s === "") return null;
  const mMS = /^(\d+):(\d{1,2})(?:\.(\d{1,3}))?$/.exec(s);
  if (mMS !== null) {
    const nMin = Number(mMS[1]);
    const nSec = Number(mMS[2]);
    if (nSec >= 60) return null;
    return (nMin * 60 + nSec) * 1_000_000 + Number((mMS[3] ?? "0").padEnd(3, "0")) * 1000;
  }
  if (s.includes(".") && /^\d+(\.\d+)?$/.test(s)) return Math.round(Number(s) * 1_000_000);
  if (/^\d+$/.test(s)) return Number(s);
  return null;
}

/**
 * 失败时刻输入框。
 *
 * - 显示格式固定 mm:ss.mmm，与工作台其它时间口径一致。
 * - 编辑中间态留在本地字符串，解析合法才写回；失焦后统一格式化。
 * - 外部值变化（取播放头 / 切 episode）同步到显示，正在编辑时不打断输入。
 *
 * Props 要点：
 * - us：当前值（微秒），null 表示未填。
 * - disabled：只读时禁用输入与"取播放头"按钮。
 * - fnCurrentUs：读取当前播放头；不传则不显示该按钮。
 * - onCommit：解析成功或清空时写回，非法输入不写。
 */
function FailAtInput({
  us,
  disabled,
  fnCurrentUs,
  onCommit,
}: {
  us: number | null;
  disabled: boolean;
  fnCurrentUs?: () => number;
  onCommit: (nUs: number | null) => void;
}) {
  const [str, setStr] = useState(us == null ? "" : formatUs(us));
  const [bBad, setBBad] = useState(false);
  const [bFocused, setBFocused] = useState(false);
  // 外部变化（取播放头 / 切 episode）同步到显示；正在编辑时不打断输入。
  useEffect(() => {
    if (bFocused) return;
    setStr(us == null ? "" : formatUs(us));
    setBBad(false);
  }, [us, bFocused]);
  return (
    <>
      <input
        type="text"
        inputMode="decimal"
        placeholder="失败时刻 mm:ss.mmm（可选）"
        value={str}
        disabled={disabled}
        aria-invalid={bBad}
        onFocus={() => setBFocused(true)}
        onBlur={() => setBFocused(false)}
        onChange={(e) => {
          const strText = e.target.value;
          setStr(strText);
          if (strText.trim() === "") {
            setBBad(false);
            onCommit(null);
            return;
          }
          const nUs = parseFailAtText(strText);
          if (nUs === null) {
            setBBad(true);
            return;
          }
          setBBad(false);
          onCommit(nUs);
        }}
      />
      {fnCurrentUs !== undefined && (
        <button
          type="button"
          disabled={disabled}
          title="把当前播放头时刻填入"
          onClick={() => {
            const nUs = fnCurrentUs();
            if (Number.isFinite(nUs)) onCommit(Math.round(nUs));
          }}
        >
          取播放头
        </button>
      )}
      {bBad && <span className="error small">格式：mm:ss.mmm</span>}
    </>
  );
}

/**
 * 结果与失败原因表单，写入 JSONL v2 的 episode 记录。
 *
 * - outcome 是工作台必填（服务端仍接受 null 以兼容旧客户端）。
 * - failure / partial_success 时至少一条失败原因（QC 规则 R18 前置）；词表固定 11 项。
 * - 失败原因时间超出 episode 时长属于瞬态校验，用 role=alert 播报。
 *
 * Props 要点：
 * - record：当前 episode 记录，null 表示未加载。
 * - durationUs：episode 时长（微秒），用于时间越界判断；0 表示未知，不做越界判断。
 * - editable：无编辑权时全部控件只读，但错误提示照常展示。
 * - onChange：整体 patch 回写，由上层并入草稿自动保存。
 * - fnCurrentUs：读取当前播放头，供"取播放头"按钮使用。
 */
export const EpisodeResultForm = memo(function EpisodeResultForm({
  record,
  durationUs,
  editable,
  onChange,
  fnCurrentUs,
}: {
  record: AnnotationEpisodeRecord | null;
  durationUs: number;
  editable: boolean;
  onChange: (patch: Partial<AnnotationEpisodeRecord>) => void;
  fnCurrentUs?: () => number;
}) {
  const strOutcome = record?.outcome ?? "";
  const vFailures = record?.failures ?? [];
  const bFailuresRequired = strOutcome === "failure" || strOutcome === "partial_success";
  const strInstruction = record?.instruction?.text ?? "";
  // 表单错误与控件的关联（§9）：常驻文本用 aria-describedby + aria-invalid，
  // 读屏用户聚焦控件即听到原因；越界这类瞬态结果另用 role=alert 播报。
  const bOutcomeMissing = strOutcome === "";
  const bFailuresMissing = bFailuresRequired && vFailures.length === 0;
  const bFailuresOutOfRange =
    durationUs > 0 && vFailures.some((f) => (f.at_us ?? 0) > durationUs);

  const setFailures = (next: { reason: AnnotationFailureReason | string; at_us?: number | null }[]) =>
    onChange({ failures: next });

  return (
    <div className="wb-result">
      <h3>结果与失败原因</h3>
      <label>
        结果（必填）
        <select
          value={strOutcome}
          disabled={!editable}
          aria-invalid={bOutcomeMissing}
          aria-describedby={bOutcomeMissing ? "wb-outcome-error" : undefined}
          onChange={(e) => onChange({ outcome: (e.target.value || null) as AnnotationOutcome | null })}
        >
          <option value="">— 未选择 —</option>
          {kOutcomeList.map((o) => (
            <option key={o} value={o}>{kOutcomeText[o]}</option>
          ))}
        </select>
      </label>
      {bOutcomeMissing && (
        <p className="error" id="wb-outcome-error">提交前必须选择结果。</p>
      )}
      <label>
        任务指令（可选；留空沿用数据集自带的任务）
        <input
          value={strInstruction}
          disabled={!editable}
          maxLength={1024}
          placeholder="把红色杯子放到盒子里。"
          onChange={(e) => {
            const text = e.target.value;
            onChange({
              instruction: text === ""
                ? null
                : { text, lang: record?.instruction?.lang ?? "zh", source: "annotator" },
            });
          }}
        />
      </label>
      {/* 失败原因列表没有单一控件可绑，用 aria-labelledby 把说明挂到整个列表上。 */}
      <label id="wb-failures-label">
        失败原因（最多 {kMaxFailures} 项{bFailuresRequired ? "；失败/部分成功必填" : ""}）
      </label>
      <ul className="wb-failures" aria-labelledby="wb-failures-label">
        {vFailures.map((f, nIdx) => (
          <li key={nIdx}>
            <select
              value={f.reason}
              disabled={!editable}
              onChange={(e) =>
                setFailures(vFailures.map((x, i) =>
                  i === nIdx ? { ...x, reason: e.target.value } : x))
              }
            >
              {kFailureReasonList.map((r) => (
                <option key={r} value={r}>{kFailureReasonText[r]}</option>
              ))}
            </select>
            <FailAtInput
              us={f.at_us ?? null}
              disabled={!editable}
              fnCurrentUs={fnCurrentUs}
              onCommit={(nUs) =>
                setFailures(vFailures.map((x, i) =>
                  i === nIdx ? { ...x, at_us: nUs } : x))}
            />
            <button
              disabled={!editable}
              onClick={() => setFailures(vFailures.filter((_, i) => i !== nIdx))}
            >
              删除
            </button>
          </li>
        ))}
        {vFailures.length === 0 && <li className="muted">无失败原因。</li>}
      </ul>
      <button
        disabled={!editable || vFailures.length >= kMaxFailures}
        aria-describedby={bFailuresMissing ? "wb-failures-error" : undefined}
        onClick={() => setFailures([...vFailures, { reason: "unknown" }])}
      >
        添加失败原因
      </button>
      {bFailuresMissing && (
        <p className="error" id="wb-failures-error" role="alert">
          结果为失败/部分成功时，至少填写一条失败原因。
        </p>
      )}
      {bFailuresOutOfRange && (
        <p className="error" role="alert">失败原因时间超出 episode 时长。</p>
      )}
    </div>
  );
});

EpisodeResultForm.displayName = "EpisodeResultForm";

/**
 * 生成保存状态文案（§7：编辑中 / 保存中 / 已保存 / 保存失败 / 只读 / 租约丢失）。
 *
 * @param state 草稿保存状态机取值。
 * @param savedAt 服务端返回的 UTC ISO 时间；null 时只显示"已保存"。
 * @param readOnlyReason 只读原因；与未持有租约同时出现时说明"未持有编辑权"。
 * @param bHasLease 是否持有有效租约；为假时一律按只读展示。
 * @returns 状态胶囊上的文案。
 */
export function describeSave(
  state: string,
  savedAt: string | null,
  readOnlyReason: string | null,
  bHasLease: boolean,
): string {
  if (readOnlyReason !== null && !bHasLease) return "只读 · 未持有编辑权";
  if (!bHasLease) return "只读";
  if (state === "dirty") return "编辑中…";
  if (state === "saving") return "保存中…";
  if (state === "saved") {
    if (!savedAt) return "已保存";
    // 服务端时间是 UTC ISO 串；直接 slice 会把 21:41 显示成 13:41。
    const dt = new Date(savedAt);
    const strTime = Number.isNaN(dt.getTime())
      ? savedAt.slice(11, 19)
      : dt.toLocaleTimeString("zh-CN", { hour: "2-digit", minute: "2-digit", hour12: false });
    return `已保存 ${strTime}`;
  }
  if (state === "failed") return "保存失败（可重试）";
  return "草稿已载入";
}

/**
 * 标签预设编辑器（§4.1：最多 64 个、名称 ≤64 字符、已用标签只停用不复用 ID）。
 *
 * - 删除已停用标签后从列表消失；需要恢复时用"显示已停用"找回并重新启用。
 * - 仍被事件引用的标签不允许删除，先改事件标签，避免静默产生非法草稿。
 *
 * Props 要点：
 * - labels：当前标签全集，含已停用项。
 * - revision：标签版本号，提交时必须仍为服务端认可的值。
 * - disabled：无编辑权时只读。
 * - onChange：整体替换标签列表，由上层保存。
 * - usedLabelIds：当前草稿中被引用的标签 ID，删除前据此拦截。
 */
export const LabelEditor = memo(function LabelEditor({
  labels,
  revision,
  disabled,
  onChange,
  usedLabelIds,
}: {
  labels: AnnotationLabel[];
  revision: number;
  disabled: boolean;
  onChange: (next: AnnotationLabel[]) => void;
  usedLabelIds: ReadonlySet<string>;
}) {
  const [name, setName] = useState("");
  // 默认色从 --blue 令牌解析：颜色只在 tokens.css 定义，JS 不持有第二份。
  // input[type=color] 要求合法 hex，无 DOM 的测试环境退主蓝字面值。
  const [color, setColor] = useState(() => {
    try {
      const str = getComputedStyle(document.documentElement).getPropertyValue("--blue").trim();
      if (/^#[0-9a-fA-F]{6}$/.test(str)) return str;
    } catch { /* 无 DOM 环境（契约测试） */ }
    return "#0058e0";
  });
  const [deleteError, setDeleteError] = useState<string | null>(null);
  // 删除实际是置为 inactive：服务端按"标签 ID 永不复用"保留历史，
  // 旧版本事件仍能解析名称。界面默认只列 active，需要恢复时用"显示已停用"找回。
  const [bShowInactive, setBShowInactive] = useState(false);
  const vShown = labels.filter((l) => l.active || bShowInactive);
  const nInactive = labels.reduce((n, l) => n + (l.active ? 0 : 1), 0);
  const fnDelete = (label: AnnotationLabel) => {
    const strLabelId = label.label_id ?? "";
    if (strLabelId !== "" && usedLabelIds.has(strLabelId)) {
      setDeleteError(`「${label.name}」仍有事件在使用：先改这些事件的标签，再删除。`);
      return;
    }
    setDeleteError(null);
    onChange(labels.filter((l) =>
      strLabelId !== "" ? l.label_id !== strLabelId : l.name !== label.name));
  };
  return (
    <>
      <p className="muted small">标签版本 {revision} · 提交时必须仍然启用</p>
      <ul className="label-list">
        {vShown.map((label) => (
          <li key={label.label_id ?? label.name}>
            <span className="swatch" style={{ background: label.color }} aria-hidden="true" />
            <span className="label-name" title={label.name}>
              {label.name}
            </span>
            {label.active ? (
              <button disabled={disabled} onClick={() => fnDelete(label)}>删除</button>
            ) : (
              <button
                disabled={disabled}
                onClick={() =>
                  onChange(
                    labels.map((l) =>
                      l.label_id === label.label_id ? { ...l, active: true } : l,
                    ),
                  )
                }
              >
                启用
              </button>
            )}
          </li>
        ))}
        {vShown.length === 0 && (
          <li className="muted">
            {labels.length === 0 ? "尚无标签预设。" : "没有启用的标签。"}
          </li>
        )}
      </ul>
      {nInactive > 0 && (
        <button
          type="button"
          className="link small"
          aria-pressed={bShowInactive}
          onClick={() => setBShowInactive((bCur) => !bCur)}
        >
          {bShowInactive ? "隐藏已停用" : `显示已停用（${nInactive}）`}
        </button>
      )}
      {deleteError !== null && (
        <p className="error small" role="alert">{deleteError}</p>
      )}
      <div className="row">
        <input
          value={name}
          placeholder="新标签名"
          disabled={disabled}
          onChange={(e) => setName(e.target.value)}
          aria-describedby={firstActiveLabelId(labels) === null ? "wb-labels-empty" : undefined}
        />
        <input
          type="color"
          value={color}
          disabled={disabled}
          onChange={(e) => setColor(e.target.value)}
          aria-label="标签颜色"
        />
        <button
          disabled={disabled || name.trim() === "" || labels.length >= 64}
          onClick={() => {
            onChange([...labels, { name: name.trim(), color, active: true }]);
            setName("");
          }}
        >
          添加
        </button>
      </div>
      {(() => {
        const id = firstActiveLabelId(labels);
        return id === null ? (
          <p className="error" id="wb-labels-empty" role="alert">
            没有可用标签：先添加并启用至少一个标签，才能创建事件。
          </p>
        ) : null;
      })()}
    </>
  );
});

LabelEditor.displayName = "LabelEditor";
