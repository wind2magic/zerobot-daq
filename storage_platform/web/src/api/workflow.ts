/**
 * 质检工作流的契约类型与展示词表。
 *
 * - QualityState 的取值由服务端状态机给出，前端只做展示，不改写状态。
 * - 词表与标签映射集中在此，队列、工作台与报表共用同一套文案。
 */

export type QualityState = "UNSUBMITTED" | "QC_QUEUED" | "QC_RUNNING" | "QC_FAILED" | "AWAITING_REVIEW" | "APPROVED" | "RETURNED" | "NEEDS_CONFIRMATION" | "QUARANTINED";
export interface QualityIssue {
  issue_id: string;
  reason?: string;
  message?: string;
  rule_id?: string;
  rule?: string;
  severity?: string;
  event_id?: string;
  t_us?: number;
  start_us?: number;
  window_us?: [number, number];
  jump_to_us?: number;
  /** 服务端投影的问题语义：可接受限制、硬拒绝、必须处理（§7.2）。 */
  acceptable_limitation?: boolean;
  hard_reject?: boolean;
  must_handle?: boolean;
  [strKey: string]: unknown;
}

/** 剩余问题按规则批量处置（§7.4）：只允许已核实/误报，不批量接受限制。 */
export interface QualityRuleResolution {
  rule: string;
  status: "verified" | "false_positive";
  reason: string;
}

/** 人工接受限制（§8.1）：与报告给出的 limitations 分开建模。 */
export interface QualityAcceptedLimitation {
  issue_id: string;
  status: "accepted_limitation";
  window_us: [number, number];
  confirmed_facts: string[];
  unknown_facts: string[];
  reason: string;
  evidence: { path?: string; sha256?: string; size?: number; blob_id?: string }[];
  training_impact: string;
  review_id?: string;
  reviewer_id?: string;
  created_at?: string;
  generation?: number;
}
export interface TrainingEvidence {
  outcome?: string;
  control_mode?: string;
  control_evidence?: { package_id: string; version: number; path: string; coverage: string }[];
  conflicting_control?: boolean;
  instruction?: string;
  instruction_english?: string;
  instruction_source?: string;
  english_verified?: boolean;
  collection_batch_id?: string;
  robot_id?: string;
  task_id?: string;
  scene_id?: string;
  verified_by?: string;
  verified_at?: string;
  annotation_digest?: string;
  qc_ref?: Record<string, unknown>;
}
export interface QualityFlow {
  project_id: string;
  package_id: string;
  episode_index: number;
  state: QualityState;
  round: number;
  revision: number;
  attempt?: number;
  progress?: number;
  annotation_version?: number;
  annotation_digest?: string;
  /** 当前标注提交身份；AI QC baseline 用它固定 submission/round/qc_ref。 */
  submission_id?: string;
  annotator_id?: string;
  assignee_id?: string;
  task_id?: string;
  machine_decision?: string;
  qc_ref?: Record<string, unknown>;
  issues?: QualityIssue[];
  // 大问题集合：流转只带 must_handle 子集、摘要、ID 与分块引用（§7.4）。
  must_handle_issues?: QualityIssue[];
  must_handle_ids?: string[];
  issues_truncated?: boolean;
  issues_ref?: Record<string, unknown>;
  issue_summary?: {
    count: number;
    must_handle_count: number;
    by_rule?: Record<string, number>;
    id_digest?: string;
  };
  return_issues?: QualityIssue[];
  // 问题集合超过审核上限：服务端标记后 retry/restore 一律 409（`error_code` 同名）。
  quality_issue_set_not_retryable?: boolean;
  error_code?: string;
  review?: { decision: string; reviewer_id: string; created_at: string; reason: string; round: number; self_review: boolean };
  previous_review?: QualityFlow["review"];
  previous_annotation_version?: number;
  previous_issues?: QualityIssue[];
  affected_snapshots?: { snapshot_id: string; delivery_status: string }[];
  submitted_rework?: QualityFlow["rework"];
  rework?: { summary?: string; responses?: { issue_id: string; response: string }[] };
  has_draft?: boolean;
  editing?: boolean;
  error?: unknown;
  actions?: string[];
  training_evidence?: TrainingEvidence;
  training?: { eligible: boolean; reasons: string[] };
  // 新版（schema=2）流转增量：模式/配置/代次/覆盖/训练阻断与已提交事件。
  quality_mode?: string;
  quality_config_id?: string;
  quality_config_digest?: string;
  quality_report_schema_version?: string;
  generation?: number;
  coverage?: { stream: string; rule: string; execution: string; result: string; reason?: string }[];
  training_blockers?: string[];
  limitations?: (QualityAcceptedLimitation | { code: string; detail: string })[];
  submitted_episode?: { events?: {
    event_id?: string; label_id?: string; kind?: string;
    start_us?: number; end_us?: number; attrs?: Record<string, unknown>;
  }[] };
  created_at?: string;
  updated_at?: string;
}
export interface QualityPage { enabled: boolean; items: QualityFlow[]; counts: Partial<Record<QualityState, number>>; next_cursor: string | null }
export interface QualityHistory { items: QualityFlow[]; actions: { revision: number; round: number; action: { operation: string; actor_id: string; reason: string; created_at: string } }[] }
export interface SnapshotMember { package_id: string; episode_index: number }
export interface TrainingSnapshot {
  snapshot_id: string; project_id: string; state: "DRAFT" | "FROZEN"; revision: number;
  name: string; members: SnapshotMember[]; selection?: Record<string, unknown>;
  delivery_status?: "ACTIVE" | "WITHDRAWN"; manifest_digest?: string;
  files?: Record<string, string>; created_by: string; created_at: string;
  withdrawal?: { reason: string }; withdrawals?: { reason: string }[];
}
export interface ManagedUser { user_id: string; username: string; display_name: string; admin: boolean; disabled: boolean }

export const kQualityText: Record<QualityState, string> = {
  UNSUBMITTED: "未提交／草稿", QC_QUEUED: "自动检查排队中", QC_RUNNING: "自动检查中",
  QC_FAILED: "检查未完成", AWAITING_REVIEW: "待人工确认", APPROVED: "质检合格",
  RETURNED: "退回修改", NEEDS_CONFIRMATION: "待进一步确认", QUARANTINED: "已隔离",
};
/**
 * 生成队列里显示的状态文案。
 *
 * @param jsFlow 质检流；round 与 has_draft 参与拼接。
 * @returns 形如"第2轮复检 · 待人工确认"的文案。
 */
export function qualityLabel(jsFlow: QualityFlow): string {
  if (jsFlow.state === "RETURNED" && jsFlow.has_draft) return "修改中 · 尚未重新提交";
  const strPrefix = jsFlow.round > 1 ? `第${jsFlow.round}轮复检 · ` : jsFlow.round === 1 ? "第1轮 · " : "";
  return strPrefix + kQualityText[jsFlow.state];
}
/**
 * 把质检状态映射到样式色档。
 *
 * @param strState 质检状态。
 * @returns succeeded / failed / running / queued 之一。
 */
export function qualityTone(strState: QualityState): string {
  return strState === "APPROVED" ? "succeeded" : strState === "QC_FAILED" || strState === "QUARANTINED" ? "failed" : strState === "QC_RUNNING" ? "running" : "queued";
}

/**
 * 把动作码翻译成按钮文案。
 *
 * @param strOperation 服务端返回的动作码（submit、review 等）。
 * @returns 已知动作的中文文案；未知动作原样返回，便于暴露未覆盖的取值。
 */
export function workflowActionLabel(strOperation: string): string {
  const mapLabels: Record<string, string> = { submit: "提交标注", review: "人工确认", rework: "保存修改回应", assign: "转交返工", escalate: "申请进一步确认", retry: "重试检查", restore: "解除隔离并复检", "evidence-save": "保存训练信息", "evidence-confirm": "确认训练证据", ...kQualityText };
  return mapLabels[strOperation] ?? strOperation;
}
