/**
 * AI 项目激活卡：嵌在「AI 模型设置」页里的紧凑表单（仅平台管理员）。
 *
 * 设计要点：
 * - 项目只能从管理员项目列表（GET /v1/admin/projects 实际返回的项目名）里选，不手填
 *   项目 ID，也不凭空补“当前项目”。列表为空时提示先创建可用项目/确认权限后刷新。
 * - 切换项目会作废在途请求（AbortController + 代次号）：旧项目的迟到响应、旧 Worker/
 *   标签、旧激活状态都不会写进新项目界面。登记 Worker 在途时冻结换项目/刷新，响应只
 *   落到发起时的项目与会话。
 * - 保存一律带 CAS：expected_revision 取当前项目的权威快照；首次是
 *   {revision:0, enabled:false}。只有真正的 revision 冲突才进入“他人更新/刷新 revision”，
 *   其他 409（隔离项目、材料/证据漂移等）原样显示服务端原因。
 * - 重新批准时授权代数只增不减：旧值为有效十进制串时 +1（BigInt），首次为 "1"；
 *   旧值不可解析时要求先刷新，界面不替服务端猜。
 * - 启用前必须完成：确认 R4 图像外发、填入运维提供的证明文件 SHA-256。摘要只被原样
 *   记录（后端只校验格式与绑定），本页不核验文件内容，也不声称任何机构背书。
 *   attested_by 取当前登录用户（若客户端能给出），否则让管理员填写，不静默编造。
 * - 没有已登记 Worker 时，管理员可从现有账户里显式登记一个；这是唯一会改变 Worker
 *   登记的操作，按钮写明后果。不提供任何凭据入口：Bearer 由管理员接口签发、由运维在
 *   部署机绑定，本页不显示、不读取、也不请求任何凭据。
 * - 窗口与输出额度是后端真实约束（>0 且 ≤5 秒、1..256 tokens），输入与提交都校验。
 * - 读写失败都如实展示；没有成功文案时不显示成功状态，不承诺自动恢复。
 */

import { useEffect, useRef, useState, type FormEvent } from "react";
import { SpApiError, describeApiError, type ApiClient } from "../api/client";
import {
  AiProjectAdminApi,
  nextAuthorizationGeneration,
  type AiActivationPutBody,
  type AiAdminProject,
  type AiAdminUser,
  type AiAdminWorker,
  type AiProjectActivationSnapshot,
} from "../api/aiProjectActivation";
import type { AnnotationLabel } from "../api/models";
import { makeEventId } from "../annotation/model";
import styles from "./aiProjectActivation.module.css";

/** 一次标注请求的计费方式：点级或时间间隔级。 */
type LabelPace = "point" | "interval";

interface LabelChoice {
  label_id: string;
  name: string;
  pace: LabelPace;
  /** 只出现在历史批准摘要里：当前名单中已停用或已不存在。 */
  bLegacy?: boolean;
}

/** 默认窗口：5 秒一段、最多 256 个输出 token（两者都是后端允许的上界）。 */
const kDefaultWindow = { sec: 5, max_tokens: 256 } as const;
/** 服务端真实约束：窗口 >0 且 ≤5 秒（精确到微秒）；输出额度 1..256 整数。 */
const kMaxWindowSec = 5;
const kMaxWindowUs = kMaxWindowSec * 1_000_000;
const kMaxOutputTokens = 256;
/** 证明摘要有效期：7 天；每次重新批准应在有效期内重签。 */
const kAttestationTtlMs = 7 * 24 * 60 * 60 * 1000;

const kShaPattern = /^[0-9a-f]{64}$/;
/** 项目试点的唯一支持模型（模型与期望模型都必须等于它）。 */
const kApprovedModel = "deepseek-v4.1-flash";
/** 试点必须实际保存的 Chat 输出契约（缺失即不可启用，不猜测默认）。 */
const kRequiredOutputMode = "prompt_json";
const kRequiredChatTokenField = "max_tokens";
/** 只有真正的 revision 冲突才要求重读 revision；其他 409 保留服务端原因。 */
const kRevisionConflictCodes = ["ai_revision_conflict", "revision_conflict"] as const;

function isUnclearFailure(err: unknown): boolean {
  return !(err instanceof SpApiError) || err.status === 0 || err.status >= 500;
}

/** 是否是可以靠重读 revision 解决的 CAS 冲突（不含隔离项目/材料漂移等状态错误）。 */
function isRevisionConflict(err: unknown): boolean {
  return err instanceof SpApiError && err.status === 409 &&
    (kRevisionConflictCodes as readonly string[]).includes(err.code);
}

function workerIdOf(worker: AiAdminWorker | undefined): string {
  if (worker === undefined) return "";
  return worker.registration_id ?? "";
}

/** Worker 展示名：后端 label/name 优先，否则注册 ID。 */
function workerLabel(worker: AiAdminWorker): string {
  return worker.label ?? worker.name ?? worker.registration_id;
}

/**
 * 服务端判定的生效状态：true / false / null（未知）。
 *
 * 缺失 effective 时不当成启用：旧服务端或摘要视图可能只回 enabled，
 * 那表示“已批准的配置”，不等于“实际在执行”。
 */
function effectiveState(jsSnapshot: AiProjectActivationSnapshot | null): boolean | null {
  if (jsSnapshot === null) return null;
  const v = jsSnapshot.effective;
  return v === true || v === false ? v : null;
}

/** 把执行阻塞原因读成一行文字；没有则返回 null。 */
function blockerText(jsSnapshot: AiProjectActivationSnapshot | null): string | null {
  if (jsSnapshot === null) return null;
  const b = jsSnapshot.execution_blocker;
  if (b === null || b === undefined) return null;
  if (typeof b === "string") return b.trim() !== "" ? b : null;
  const str = b.message ?? b.code ?? "";
  return str.trim() !== "" ? str : null;
}

/** 当前应用绑定的项目（若 ApiClient 暴露了 project）。只用于默认选中，不用于补选项。 */
function currentProjectId(api: ApiClient): string | null {
  const vId = (api as unknown as { project?: unknown }).project;
  return typeof vId === "string" && vId.trim() !== "" ? vId : null;
}

/**
 * 项目下拉的显示文字。
 *
 * 项目按 ID 唯一、名称可以重名。默认只显示名称；只有同名项目才在名称后追加服务端返回
 * 的项目 ID 作为消歧信息（管理员仍然只是“按名字选”，不需要也不允许手填 ID）。
 *
 * @param jsProject 目标项目。
 * @param arrAll 服务端返回的完整项目列表。
 */
function projectOptionLabel(jsProject: AiAdminProject, arrAll: AiAdminProject[]): string {
  const nSameName = arrAll.filter((p) => p.name === jsProject.name).length;
  return nSameName > 1 ? `${jsProject.name}（${jsProject.project_id}）` : jsProject.name;
}

/** 用户展示名：display_name 优先，其次 username，最后 ID。 */
function userLabel(user: AiAdminUser): string {
  return user.display_name ?? user.username ?? user.user_id;
}

/** 当前名单里这个标签是否仍然可用（存在且启用）。 */
function isLabelSelectable(arrLabels: AnnotationLabel[], strLabelId: string): boolean {
  return arrLabels.some((l) => l.label_id === strLabelId && l.active !== false);
}

/**
 * 把服务端快照里的标签还原成界面用的选择项（取快照，不取未保存的表单勾选）。
 *
 * 每个条目都按当前名单计算 bLegacy：名单里已停用或已不存在的标签标记出来，
 * 批准摘要据此如实展示“当时批了什么”，重新启用的表单则据此排除它们。
 */
function snapshotChoices(
  jsSnapshot: AiProjectActivationSnapshot,
  arrLabels: AnnotationLabel[],
): LabelChoice[] {
  const arrSrc = Array.isArray(jsSnapshot.labels) ? jsSnapshot.labels : [];
  return arrSrc
    .filter((item) => typeof item.label_id === "string" && item.label_id !== "")
    .map((item) => ({
      label_id: item.label_id as string,
      name: item.name || arrLabels.find((l) => l.label_id === item.label_id)?.name || item.label_id as string,
      pace: item.interval === true ? "interval" : "point",
      bLegacy: !isLabelSelectable(arrLabels, item.label_id as string),
    }));
}

/** 客户端能否给出可信的当前用户 ID（ApiClient 有 userId getter 且非空）。 */
function clientUserId(api: ApiClient): string | null {
  const vId = (api as unknown as { userId?: unknown }).userId;
  return typeof vId === "string" && vId.trim() !== "" ? vId : null;
}

/** 写请求幂等键：优先现有 origin 的 crypto.randomUUID，回落到既有 makeEventId。 */
function newKey(): string {
  if (typeof globalThis.crypto?.randomUUID === "function") return globalThis.crypto.randomUUID();
  return makeEventId();
}

/**
 * 解析窗口时长（秒）为微秒整数。
 *
 * 后端约束：>0 且 ≤5 秒，精确到微秒。超过 5 秒直接判错，不静默截断成上界
 * （那会变成管理员没批准的预算）。
 *
 * @param strRaw 输入框文本。
 * @returns 合法时 us 为微秒整数；否则 us=null 并给出原因。
 */
function parseWindowSec(strRaw: string): { us: number | null; error: string | null } {
  const strTrimmed = strRaw.trim();
  if (strTrimmed === "") return { us: null, error: "请填写窗口时长（秒）。" };
  const nSec = Number(strTrimmed);
  if (!Number.isFinite(nSec) || nSec <= 0) {
    return { us: null, error: "窗口时长必须是大于 0 的秒数。" };
  }
  if (nSec > kMaxWindowSec) {
    return { us: null, error: `窗口时长不能超过 ${kMaxWindowSec} 秒。` };
  }
  const nUs = Math.round(nSec * 1_000_000);
  if (nUs <= 0 || nUs > kMaxWindowUs) {
    return { us: null, error: `窗口时长须大于 0 且不超过 ${kMaxWindowSec} 秒。` };
  }
  return { us: nUs, error: null };
}

/**
 * 解析单窗输出额度：1..256 的整数。
 *
 * @param strRaw 输入框文本。
 * @returns 合法时 n 为整数；否则 n=null 并给出原因。
 */
function parseMaxOutputTokens(strRaw: string): { n: number | null; error: string | null } {
  const strTrimmed = strRaw.trim();
  if (strTrimmed === "") return { n: null, error: "请填写单窗输出额度（tokens）。" };
  if (!/^\d+$/.test(strTrimmed)) return { n: null, error: "输出额度必须是整数。" };
  const n = Number(strTrimmed);
  if (!Number.isSafeInteger(n) || n <= 0 || n > kMaxOutputTokens) {
    return { n: null, error: `输出额度须为 1–${kMaxOutputTokens} 的整数。` };
  }
  return { n, error: null };
}

/**
 * AI 项目激活卡。
 *
 * Props 要点：
 * - api：当前会话客户端；实例变化时清空并重读，旧实例迟到响应丢弃。
 * - config：当前已保存的模型配置快照（含 activation_sha256 与协议）；缺失时
 *   界面明确提示“先保存模型配置”，并禁止启用。
 */
export function AiProjectActivationCard({
  api,
  config,
}: {
  api: ApiClient;
  config: {
    revision: number;
    /** 服务端已保存配置的 activation_sha256；缺失即不可启用（不猜测）。 */
    sha256: string | null;
    base_url: string | null;
    protocol: string | null;
    model: string | null;
    expected_response_model: string | null;
    /** 服务端实际保存的 Chat 输出模式；必须为 prompt_json 才可启用。 */
    output_mode?: string | null;
    /** 服务端实际保存的 token 字段名；必须为 max_tokens 才可启用。 */
    chat_token_field?: string | null;
  } | null;
}) {
  // ---- 项目清单 ----
  const [arrProjects, setArrProjects] = useState<AiAdminProject[] | null>(null);
  const [projectsError, setProjectsError] = useState<string | null>(null);
  const [projectsLoading, setProjectsLoading] = useState(true);
  const [projectId, setProjectId] = useState("");

  // ---- 当前项目 ----
  const [snapshot, setSnapshot] = useState<AiProjectActivationSnapshot | null>(null);
  const [loadedScope, setLoadedScope] = useState<{ api: ApiClient; projectId: string } | null>(null);
  const [activationLoading, setActivationLoading] = useState(false);
  const [activationError, setActivationError] = useState<string | null>(null);
  const [arrWorkers, setArrWorkers] = useState<AiAdminWorker[] | null>(null);
  const [workersError, setWorkersError] = useState<string | null>(null);
  const [arrLabels, setArrLabels] = useState<AnnotationLabel[] | null>(null);
  const [labelsError, setLabelsError] = useState<string | null>(null);

  // ---- 登记 Worker（仅显式操作） ----
  const [arrUsers, setArrUsers] = useState<AiAdminUser[] | null>(null);
  const [usersError, setUsersError] = useState<string | null>(null);
  const [usersLoading, setUsersLoading] = useState(false);
  const [registerUserId, setRegisterUserId] = useState("");
  const [registering, setRegistering] = useState(false);

  // ---- 表单 ----
  const [workerId, setWorkerId] = useState("");
  const [choices, setChoices] = useState<LabelChoice[]>([]);
  const [camera, setCamera] = useState("");
  const [windowSec, setWindowSec] = useState(String(kDefaultWindow.sec));
  const [maxTokens, setMaxTokens] = useState(String(kDefaultWindow.max_tokens));
  const [bApproved, setBApproved] = useState(false);
  const [artifactSha, setArtifactSha] = useState("");
  const [attestedBy, setAttestedBy] = useState("");

  // ---- 提交状态 ----
  const [busy, setBusy] = useState(false);
  const [bRevisionStale, setBRevisionStale] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [note, setNote] = useState<string | null>(null);

  const aliveRef = useRef(true);
  const apiRef = useRef(api);
  apiRef.current = api;
  // 登记 Worker 的在途令牌：固定发起时的 { projectId, api }；registeringRef 与 state
  // 同步，供同一批闭包内判断在途（避免把 A 的登记结果写进 B）。
  const registerRef = useRef<{ projectId: string; api: ApiClient } | null>(null);
  const registeringRef = useRef(false);
  const projectsSeqRef = useRef(0);
  const projectSeqRef = useRef(0);
  const saveSeqRef = useRef(0);
  const projectsAbortRef = useRef<AbortController | null>(null);
  const projectAbortRef = useRef<AbortController | null>(null);
  const intentKeyRef = useRef<string | null>(null);
  // 同一幂等键必须对应同一份请求体：不明确失败后保留冻结体，重试原样重放它；
  // 任何表单再编辑都会清掉它，从而换新键（而不是同键换 payload 被后端判冲突）。
  const frozenBodyRef = useRef<{ key: string; body: AiActivationPutBody } | null>(null);

  const bAdmin = api.isAdmin;
  const jsCurrent = loadedScope !== null && loadedScope.api === api &&
    loadedScope.projectId === projectId ? snapshot : null;
  const strSessionUser = clientUserId(api);
  const jsWindowParsed = parseWindowSec(windowSec);
  const jsTokensParsed = parseMaxOutputTokens(maxTokens);
  const bWindowValid = jsWindowParsed.us !== null;
  const bTokensValid = jsTokensParsed.n !== null;

  const isCurrentScope = (nSeq: number): boolean =>
    aliveRef.current && apiRef.current === api && nSeq === projectSeqRef.current;
  /** 登记在途 / 提交在途时冻结会改变 scope 的操作（换项目、刷新状态、重读）。 */
  const bScopeFrozen = registering || busy;

  const resetForm = (): void => {
    setWorkerId("");
    setChoices([]);
    setCamera("");
    setWindowSec(String(kDefaultWindow.sec));
    setMaxTokens(String(kDefaultWindow.max_tokens));
    setBApproved(false);
    setArtifactSha("");
    setAttestedBy("");
    intentKeyRef.current = null;
    frozenBodyRef.current = null;
  };

  /**
   * 读取单项目的激活状态、Worker 与标签（并发；互不拖累）。
   *
   * @param strProjectId 目标项目。
   * @param bSyncForm true 时回填表单；false 只刷新 revision（409 后保留输入）。
   */
  const loadProject = async (
    strProjectId: string,
    bSyncForm: boolean,
  ): Promise<AiProjectActivationSnapshot | null> => {
    if (!api.isAdmin) return null;
    const nSeq = ++projectSeqRef.current;
    projectAbortRef.current?.abort();
    const hAbort = new AbortController();
    projectAbortRef.current = hAbort;
    setActivationLoading(true);
    setActivationError(null);
    setWorkersError(null);
    setLabelsError(null);
    const client = new AiProjectAdminApi(api);
    // 三个请求各带立即捕获：任一先失败也不会变成未处理的 rejection，其余仍照常完成。
    const pLabels = client.listLabels(strProjectId, hAbort.signal).catch((err: unknown) => {
      if (isCurrentScope(nSeq)) {
        setLabelsError(err instanceof SpApiError && err.status === 404
          ? "服务端未提供该项目的标签接口（404）。"
          : describeApiError(err));
      }
      return null as AnnotationLabel[] | null;
    });
    const pWorkers = client.listWorkers(strProjectId, hAbort.signal).catch((err: unknown) => {
      if (isCurrentScope(nSeq)) setWorkersError(describeApiError(err));
      return null as AiAdminWorker[] | null;
    });
    const pActivation = client.getActivation(strProjectId, hAbort.signal).then(
      (v) => ({ ok: true as const, value: v }),
      (err: unknown) => ({ ok: false as const, err }),
    );
    const [arrNextLabels, arrNextWorkers, jsActivation] =
      await Promise.all([pLabels, pWorkers, pActivation]);
    if (isCurrentScope(nSeq) && arrNextLabels !== null) setArrLabels(arrNextLabels);
    if (isCurrentScope(nSeq) && arrNextWorkers !== null) setArrWorkers(arrNextWorkers);
    try {
      if (!jsActivation.ok) throw jsActivation.err;
      const jsNext = jsActivation.value;
      if (!isCurrentScope(nSeq)) return null;
      setSnapshot(jsNext);
      setLoadedScope({ api, projectId: strProjectId });
      setBRevisionStale(false);
      if (bSyncForm) {
        resetForm();
        setWorkerId(jsNext.worker?.registration_id ?? "");
        // 重新启用时只回填当前仍可选（存在且启用）的标签；已停用/已删除的只留给摘要展示。
        const arrNextLabelList = arrNextLabels ?? [];
        setChoices(snapshotChoices(jsNext, arrNextLabelList)
          .filter((c) => isLabelSelectable(arrNextLabelList, c.label_id)));
        setCamera(jsNext.camera ?? "");
        // 窗口在后端以微秒存储；编辑用秒展示，内存中仍精确到微秒。
        const nUs = jsNext.window?.window_us;
        setWindowSec(nUs !== undefined && nUs > 0 ? formatSeconds(nUs) : String(kDefaultWindow.sec));
        const nTokens = jsNext.window?.max_output_tokens;
        setMaxTokens(nTokens !== undefined && nTokens > 0
          ? String(nTokens)
          : String(kDefaultWindow.max_tokens));
        // 证明摘要可回填，但“本次确认”仍需重新勾选，避免把旧授权当成对当前参数的同意。
        setArtifactSha(jsNext.evidence?.artifact_sha256 ?? "");
      }
      return jsNext;
    } catch (err) {
      if (!isCurrentScope(nSeq)) return null;
      setActivationError(describeApiError(err));
      setSnapshot(null);
      setLoadedScope(null);
      return null;
    } finally {
      if (isCurrentScope(nSeq)) setActivationLoading(false);
    }
  };

  const loadProjects = async (): Promise<void> => {
    if (!api.isAdmin) return;
    const nSeq = ++projectsSeqRef.current;
    projectsAbortRef.current?.abort();
    const hAbort = new AbortController();
    projectsAbortRef.current = hAbort;
    setProjectsLoading(true);
    setProjectsError(null);
    try {
      const arrNext = await new AiProjectAdminApi(api).listProjects(hAbort.signal);
      if (!aliveRef.current || apiRef.current !== api || nSeq !== projectsSeqRef.current) return;
      setArrProjects(arrNext);
      setProjectId((strPrev) => {
        if (strPrev !== "" && arrNext.some((p) => p.project_id === strPrev)) return strPrev;
        // 默认优先选“当前应用正在使用的项目”（若在服务端返回的清单里），否则取第一个。
        const strCurrent = currentProjectId(api);
        if (strCurrent !== null && arrNext.some((p) => p.project_id === strCurrent)) return strCurrent;
        return arrNext[0]?.project_id ?? "";
      });
    } catch (err) {
      if (!aliveRef.current || apiRef.current !== api || nSeq !== projectsSeqRef.current) return;
      setProjectsError(describeApiError(err));
      setArrProjects(null);
    } finally {
      if (aliveRef.current && apiRef.current === api && nSeq === projectsSeqRef.current) {
        setProjectsLoading(false);
      }
    }
  };

  // 进入 / 换 ApiClient：重置全部 scope 状态后重读项目清单。
  useEffect(() => {
    aliveRef.current = true;
    projectsSeqRef.current += 1;
    projectSeqRef.current += 1;
    saveSeqRef.current += 1;
    projectsAbortRef.current?.abort();
    projectAbortRef.current?.abort();
    // 换实例：旧实例的在途登记作废，结果不会再落进新 scope。
    registerRef.current = null;
    registeringRef.current = false;
    setArrProjects(null);
    setProjectsError(null);
    setProjectsLoading(true);
    setProjectId("");
    setSnapshot(null);
    setLoadedScope(null);
    setActivationLoading(false);
    setActivationError(null);
    setArrWorkers(null);
    setWorkersError(null);
    setArrLabels(null);
    setLabelsError(null);
    setArrUsers(null);
    setUsersError(null);
    setUsersLoading(false);
    setRegisterUserId("");
    setRegistering(false);
    resetForm();
    setBusy(false);
    setBRevisionStale(false);
    setError(null);
    setNote(null);
    if (!api.isAdmin) {
      setProjectsLoading(false);
      return () => {
        aliveRef.current = false;
        projectsAbortRef.current?.abort();
        projectAbortRef.current?.abort();
      };
    }
    void loadProjects();
    return () => {
      aliveRef.current = false;
      projectsAbortRef.current?.abort();
      projectAbortRef.current?.abort();
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api]);

  // 切换项目：作废在途单项目请求、清掉旧项目的名单与表单，然后重读。
  useEffect(() => {
    if (!api.isAdmin) return;
    if (projectId === "") {
      // 没有可选项目：清空单项目状态，显式告诉管理员下一步，不静默留白。
      setActivationError(null);
      setSnapshot(null);
      setLoadedScope(null);
      setArrWorkers(null);
      setArrLabels(null);
      return;
    }
    setArrWorkers(null);
    setWorkersError(null);
    setArrLabels(null);
    setLabelsError(null);
    setSnapshot(null);
    setLoadedScope(null);
    resetForm();
    setError(null);
    setNote(null);
    setBRevisionStale(false);
    void loadProject(projectId, true);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api, projectId]);

  const loadUsers = async (): Promise<void> => {
    if (!api.isAdmin || usersLoading) return;
    setUsersLoading(true);
    setUsersError(null);
    try {
      const arrNext = await new AiProjectAdminApi(api).listUsers();
      if (!aliveRef.current || apiRef.current !== api) return;
      setArrUsers(Array.isArray(arrNext) ? arrNext : []);
    } catch (err) {
      if (!aliveRef.current || apiRef.current !== api) return;
      setUsersError(describeApiError(err));
    } finally {
      if (aliveRef.current && apiRef.current === api) setUsersLoading(false);
    }
  };

  const refreshRevision = async (): Promise<void> => {
    if (!bAdmin || bScopeFrozen || activationLoading || projectId === "") return;
    setError(null);
    setNote(null);
    const jsNext = await loadProject(projectId, false);
    if (!aliveRef.current || apiRef.current !== api) return;
    if (jsNext !== null) setNote(`已读取最新 revision ${jsNext.revision}；表单内容保持不变。`);
  };

  /**
   * 依据服务端**实际保存**的模型配置判断能否启用，并给出具体原因。
   *
   * 不猜测缺省字段：试点要求 R4 端点、Chat 协议、output_mode=prompt_json、
   * chat_token_field=max_tokens、模型与期望模型都是 deepseek-v4.1-flash、
   * 且有服务端算好的 activation_sha256。任一缺失/不符即不可启用。
   *
   * @returns 通过时返回可提交的 config 块与 blocked=null；否则 config=null 且给出原因。
   */
  const evaluateConfig = ():
    | { config: {
        revision: number; sha256: string; base_url: string; protocol: string;
        model: string; expected_response_model: string;
        output_mode: string; chat_token_field: string;
      }; blocked: null }
    | { config: null; blocked: string } => {
    if (config === null) {
      return { config: null, blocked: "还没有已保存的模型配置：请先在上方保存模型配置。" };
    }
    if (config.base_url !== "https://api.r4.codes/v1") {
      return { config: null, blocked: "本试点只允许 R4 具名端点（r4.codes）。请在上方把网关改为 r4.codes 并保存。" };
    }
    if (config.protocol !== "chat_completions") {
      return { config: null, blocked: "本试点只允许 Chat（chat_completions）协议。请在上方选择 r4.codes 并把协议设为 Chat 后保存。" };
    }
    if (config.output_mode !== kRequiredOutputMode) {
      return { config: null, blocked: config.output_mode == null
        ? "服务端未返回已保存的 output_mode，无法确认试点契约。请重新保存 Chat 配置后再来。"
        : `已保存的 output_mode 为 ${config.output_mode}，试点要求 ${kRequiredOutputMode}。请重新保存 Chat 配置。` };
    }
    if (config.chat_token_field !== kRequiredChatTokenField) {
      return { config: null, blocked: config.chat_token_field == null
        ? "服务端未返回已保存的 chat_token_field，无法确认试点契约。请重新保存 Chat 配置后再来。"
        : `已保存的 chat_token_field 为 ${config.chat_token_field}，试点要求 ${kRequiredChatTokenField}。请重新保存 Chat 配置。` };
    }
    if (config.model !== kApprovedModel || config.expected_response_model !== kApprovedModel) {
      return { config: null, blocked: `本试点只支持模型 ${kApprovedModel}（模型与期望模型都必须等于它）。请在上方修改后保存。` };
    }
    if (config.sha256 === null || !kShaPattern.test(config.sha256)) {
      return { config: null, blocked: "服务端未返回已保存配置的 activation_sha256（或其不是 64 位小写十六进制），无法绑定配置。请重新保存模型配置。" };
    }
    return {
      config: {
        revision: config.revision,
        sha256: config.sha256,
        base_url: config.base_url,
        protocol: config.protocol,
        model: config.model,
        expected_response_model: config.expected_response_model ?? config.model,
        // 用服务端实际保存的字段，绝不凭空改写。
        output_mode: config.output_mode,
        chat_token_field: config.chat_token_field,
      },
      blocked: null,
    };
  };

  /**
   * 提交后依据服务端重读的快照写状态文案：区分“已批准但未生效”“已批准且可执行”。
   *
   * 停用是正常状态（enabled=false），不是阻塞；绝不用“已启用/正在执行”这类执行态用语。
   */
  const enableSummary = (jsSnapshot: AiProjectActivationSnapshot): string => {
    if (!jsSnapshot.enabled) {
      // 服务端没有按启用返回（例如只记录了停用），如实告知。
      return `已提交，但服务端当前显示项目未启用（revision ${jsSnapshot.revision}）；请点「刷新状态」核对。`;
    }
    if (jsSnapshot.effective === true) {
      return `已批准，策略可执行（revision ${jsSnapshot.revision}）。这不代表 Worker 正在处理，也不代表已下发凭据。`;
    }
    if (jsSnapshot.effective === false) {
      const strReason = blockerText(jsSnapshot);
      return `已批准，未生效（revision ${jsSnapshot.revision}）。${strReason !== null ? `原因：${strReason}` : ""}`;
    }
    return `已批准，生效状态未知（revision ${jsSnapshot.revision}）；服务端未返回有效的生效判定，请点「刷新状态」核对。`;
  };
  const buildConfig = () => evaluateConfig().config;

  const validate = (): string | null => {
    if (jsCurrent === null) return "请先读取当前项目的激活状态。";
    const jsEvaluation = evaluateConfig();
    if (jsEvaluation.config === null) return jsEvaluation.blocked;
    const jsWorker = (arrWorkers ?? []).find((w) => workerIdOf(w) === workerId);
    if (jsWorker === undefined) return "请选择一个本项目已登记的 Worker。";
    if ((jsWorker.credential_generation ?? "").trim() === "") {
      return "该 Worker 还没有凭据代数（credential_generation），请由运维登记凭据后再启用。";
    }
    if (arrLabels === null) return "还没有读到本项目可用的标签，无法启用；请刷新状态或稍后重试。";
    if (choices.length === 0) return "请至少选择一个标签。";
    if (camera.trim() === "") return "请填写摄像头标识（camera key）。";
    if (jsWindowParsed.us === null) return jsWindowParsed.error;
    if (jsTokensParsed.n === null) return jsTokensParsed.error;
    if (!bApproved) return "启用前需要确认 R4 图像外发。";
    if (!kShaPattern.test(artifactSha.trim().toLowerCase())) {
      return "证明文件摘要需要 64 位十六进制 SHA-256（由运维提供，本页只记录、不核验文件）。";
    }
    if ((strSessionUser ?? attestedBy).trim() === "") {
      return "请填写声明人（attested_by）：当前客户端没有可用的登录用户标识。";
    }
    if (nextAuthorizationGeneration(jsCurrent.authorization_generation ?? null) === null) {
      return "旧的授权代数无法识别，请先点「仅刷新 revision」读取服务端当前值。";
    }
    return null;
  };

  const save = async (evt: FormEvent<HTMLFormElement>): Promise<void> => {
    evt.preventDefault();
    if (!bAdmin || busy || activationLoading || bRevisionStale || jsCurrent === null) return;
    const strLocalError = validate();
    if (strLocalError !== null) {
      setError(strLocalError);
      setNote(null);
      return;
    }
    const jsConfig = buildConfig();
    const jsWorker = (arrWorkers ?? []).find((w) => workerIdOf(w) === workerId);
    const strGeneration = nextAuthorizationGeneration(jsCurrent.authorization_generation ?? null);
    if (jsConfig === null || jsWorker === undefined || strGeneration === null ||
        jsWindowParsed.us === null || jsTokensParsed.n === null) return;
    const strCredentialGeneration = (jsWorker.credential_generation ?? "").trim();
    // 冻结一份请求体 + 幂等键：不明确失败后原样重放同一份，避免同键换 body 被判冲突。
    const jsFrozen = frozenBodyRef.current;
    let strKey: string;
    let jsBody: AiActivationPutBody;
    if (jsFrozen !== null && intentKeyRef.current === jsFrozen.key) {
      strKey = jsFrozen.key;
      jsBody = jsFrozen.body;
    } else {
      const nNowMs = Date.now();
      strKey = newKey();
      jsBody = {
        expected_revision: jsCurrent.revision,
        authorization_generation: strGeneration,
        profile: { id: "annotation", kind: "annotation" },
        config: jsConfig,
        worker: {
          registration_id: jsWorker.registration_id,
          registration_revision: jsWorker.registration_revision,
          credential_generation: strCredentialGeneration,
        },
        camera: camera.trim(),
        labels: choices.map((c) => ({ label_id: c.label_id, kind: c.pace })),
        window: {
          window_us: jsWindowParsed.us,
          input_mode: "image",
          max_calls_per_attempt: 1,
          max_output_tokens: jsTokensParsed.n,
        },
        evidence: {
          source: "local_admin_provisioned",
          kind: "operator_declaration",
          artifact_sha256: artifactSha.trim().toLowerCase(),
          attested_by: (strSessionUser ?? attestedBy).trim(),
          attested_at_ms: nNowMs,
          expires_at_ms: nNowMs + kAttestationTtlMs,
          base_url: jsConfig.base_url,
          model: jsConfig.model,
          config_sha256: jsConfig.sha256,
          credential_generation: strCredentialGeneration,
        },
      };
      intentKeyRef.current = strKey;
      frozenBodyRef.current = { key: strKey, body: jsBody };
    }
    setBusy(true);
    setError(null);
    setNote(null);
    const nSeq = ++saveSeqRef.current;
    try {
      await new AiProjectAdminApi(api).putActivation(projectId, jsBody, strKey);
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      intentKeyRef.current = null;
      frozenBodyRef.current = null;
      setNote("已提交；正在读取最新状态…");
      const jsNext = await loadProject(projectId, true);
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      // 以服务端重新读取的 effective 为准，绝不把“已批准”说成“已启用/正在执行”。
      setNote(jsNext === null
        ? "已提交，但重新读取当前状态失败；请点「刷新状态」确认是否真的已生效。"
        : enableSummary(jsNext));
    } catch (err) {
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      if (err instanceof SpApiError && err.status === 409) {
        intentKeyRef.current = null;
        frozenBodyRef.current = null;
        if (err.code === "idempotency_conflict") {
          setError("保存请求与同一幂等键的既有内容不一致（idempotency_conflict）。请重新保存；表单内容已保留。");
        } else if (isRevisionConflict(err)) {
          setBRevisionStale(true);
          const jsNext = await loadProject(projectId, false);
          if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
          if (jsNext === null) {
            setError("启用的 revision 冲突，且重新读取当前 revision 失败。请点「仅刷新 revision」后重试；表单内容已保留。");
          } else {
            setNote(`项目配置已被其他管理员更新（revision 冲突）。已读取 revision ${jsNext.revision}；表单保留你填写的内容，请核对后再启用。`);
          }
        } else {
          // 其他 409（隔离项目、材料/证据漂移等）不是 revision 问题：原样给出服务端原因。
          setError(describeApiError(err));
        }
      } else if (err instanceof TypeError) {
        intentKeyRef.current = null;
        frozenBodyRef.current = null;
        setError(err.message);
      } else if (isUnclearFailure(err)) {
        // 结果不明：冻结体保留（原样重试即同键同内容），但也要求先确认再决定，
        // 不把它当成已成功；重新勾选外发确认并刷新后才会再次提交。
        setBRevisionStale(true);
        setError(`${describeApiError(err)}。请求可能已经提交，但结果不明确：请先点「刷新状态」确认当前是否已生效。确认后若要重试，需要重新勾选 R4 外发确认（会作为一次新的授权提交）。`);
      } else {
        intentKeyRef.current = null;
        frozenBodyRef.current = null;
        setError(describeApiError(err));
      }
    } finally {
      if (isCurrentScope(projectSeqRef.current) && nSeq === saveSeqRef.current) setBusy(false);
    }
  };

  const disable = async (): Promise<void> => {
    if (!bAdmin || busy || activationLoading || jsCurrent === null || !jsCurrent.enabled) return;
    if (!window.confirm("停用将阻止新的模型调用。已发送的请求无法撤回。确定停用？")) return;
    const strKey = newKey();
    setBusy(true);
    setError(null);
    setNote(null);
    const nSeq = ++saveSeqRef.current;
    try {
      await new AiProjectAdminApi(api).disableActivation(projectId, jsCurrent.revision, strKey);
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      setNote("已提交停用；正在读取最新状态…");
      const jsNext = await loadProject(projectId, true);
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      setNote(jsNext === null
        ? "已提交停用，但重新读取当前状态失败；请点「刷新状态」确认是否真的已停用。"
        : jsNext.enabled
          ? `已提交停用，但服务端仍显示已批准（revision ${jsNext.revision}）；请点「刷新状态」核对。`
          : `项目已停用（revision ${jsNext.revision}）。`);
    } catch (err) {
      if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
      if (isRevisionConflict(err)) {
        setBRevisionStale(true);
        await loadProject(projectId, false);
        if (!isCurrentScope(projectSeqRef.current) || nSeq !== saveSeqRef.current) return;
        setError("停用时的 revision 冲突：项目状态可能已被他人修改。请点「刷新状态」确认当前状态后再操作。");
      } else {
        // 其他 409 保留服务端准确原因，不一律说成 revision 冲突。
        setError(describeApiError(err));
      }
    } finally {
      if (isCurrentScope(projectSeqRef.current) && nSeq === saveSeqRef.current) setBusy(false);
    }
  };

  const registerWorker = async (): Promise<void> => {
    if (!bAdmin || registering || busy || projectId === "" || registerUserId === "") return;
    // 固定发起时的项目与会话：响应只允许回到这个 scope。
    const jsScope = { projectId, api };
    registerRef.current = jsScope;
    registeringRef.current = true;
    setRegistering(true);
    setError(null);
    setNote(null);
    const bStillHere = (): boolean =>
      aliveRef.current && apiRef.current === jsScope.api &&
      registerRef.current === jsScope && registeringRef.current;
    try {
      const jsWorker = await new AiProjectAdminApi(api).registerWorker(projectId, registerUserId, newKey());
      if (!bStillHere()) return;
      registerRef.current = null;
      registeringRef.current = false;
      setRegistering(false);
      setNote("已登记 Worker：该账号将对该项目承担推理。请刷新后选择它再启用。");
      const jsNext = await loadProject(jsScope.projectId, true);
      if (!aliveRef.current || apiRef.current !== jsScope.api) return;
      if (jsNext === null) return;
      // 登记成功后把新 Worker 预选上，减少一次来回（此时已确认仍是原项目）。
      setWorkerId(workerIdOf(jsWorker));
    } catch (err) {
      if (!bStillHere()) return;
      registerRef.current = null;
      registeringRef.current = false;
      setRegistering(false);
      if (isUnclearFailure(err)) {
        setError(`${describeApiError(err)}。请求可能已经提交；请点「刷新状态」确认 Worker 是否已出现。`);
      } else {
        setError(describeApiError(err));
      }
    }
  };

  if (!bAdmin) {
    return (
      <section className="card" aria-label="AI 项目激活">
        <h2>AI 项目激活</h2>
        <p className="muted">仅平台管理员可以配置项目的 AI 激活。</p>
      </section>
    );
  }

  const arrSelectable = (arrLabels ?? []).filter((label) =>
    label.active !== false || choices.some((c) => c.label_id === label.label_id));
  const jsChosen = (strId: string | null | undefined): LabelChoice | undefined =>
    choices.find((c) => c.label_id === strId);
  const toggleLabel = (label: AnnotationLabel): void => {
    if (label.label_id === null || label.label_id === undefined) return;
    const strId = label.label_id;
    setChoices(jsChosen(strId)
      ? choices.filter((c) => c.label_id !== strId)
      : [...choices, { label_id: strId, name: label.name, pace: "point" }]);
    intentKeyRef.current = null;
  };
  const setPace = (strId: string, pace: LabelPace): void => {
    setChoices(choices.map((c) => (c.label_id === strId ? { ...c, pace } : c)));
    intentKeyRef.current = null;
  };

  const bNoProjects = !projectsLoading && projectsError === null &&
    arrProjects !== null && arrProjects.length === 0;
  // 由实际保存字段算出的阻塞原因（缺失/不符都单列，不猜测）；通过时为 null。
  const strConfigBlocked = evaluateConfig().blocked;
  // 已批准时的摘要标签取服务端快照，不取未保存的表单勾选。
  const arrApprovedLabels = jsCurrent !== null && jsCurrent.enabled
    ? snapshotChoices(jsCurrent, arrLabels ?? [])
    : [];
  const strWindowError = !bWindowValid ? jsWindowParsed.error
    : (!bTokensValid ? jsTokensParsed.error : null);

  return (
    <section className="card" aria-label="AI 项目激活">
      <div className="row">
        <h2 style={{ margin: 0 }}>AI 项目激活</h2>
        {jsCurrent !== null && (() => {
          const vEffective = effectiveState(jsCurrent);
          return (
            <>
              <span className={`state ${jsCurrent.enabled ? "succeeded" : "queued"}`}>
                {jsCurrent.enabled ? "已批准" : "未启用"}
              </span>
              {jsCurrent.enabled && vEffective === true && (
                <span className="state succeeded" title="服务端判定策略是否可执行；不代表 Worker 正在处理或已下发凭据">
                  策略可执行
                </span>
              )}
              {jsCurrent.enabled && vEffective === false && (
                <span className="state queued" title="服务端判定的执行阻塞原因见下方">
                  未生效
                </span>
              )}
              {jsCurrent.enabled && vEffective === null && (
                <span className="state queued" title="服务端未返回生效状态">
                  生效状态未知
                </span>
              )}
              <span className="muted small">revision {jsCurrent.revision}</span>
            </>
          );
        })()}
      </div>
      <p className="muted">
        按项目批准 AI 标注。「策略可执行」<strong>不代表</strong> Worker 正在处理或已下发凭据。
        启用后图像会经 R4 第三方网关推理，离开本部署。
      </p>
      <p className={styles.note}>
        新建项目或调整权限后，点「刷新项目列表」重新读取。
      </p>

      {error !== null && <p className="error" role="alert">{error}</p>}
      {note !== null && <p className="banner" role="status">{note}</p>}

      {projectsLoading && <p className="muted" role="status">正在读取可配置的项目…</p>}

      {arrProjects !== null && arrProjects.length === 0 && projectsError === null && !projectsLoading && (
        <div className="row">
          <button type="button" id="ai-activation-refresh-projects" disabled={bScopeFrozen}
            onClick={() => void loadProjects()}>
            刷新项目列表
          </button>
        </div>
      )}

      {projectsError !== null && (
        <div className="row">
          <p className="error" style={{ margin: 0 }}>读取项目清单失败：{projectsError}</p>
          <button type="button" onClick={() => void loadProjects()}>重试读取</button>
        </div>
      )}

      {bNoProjects && (
        <div className={styles.emptyHint}>
          管理员项目列表里还没有项目。请先创建可用项目或确认管理员权限，然后刷新列表。
        </div>
      )}

      {arrProjects !== null && arrProjects.length > 0 && (
        <div className={styles.formGrid}>
          <label>
            项目
            <select
              id="ai-activation-project"
              disabled={bScopeFrozen}
              value={projectId}
              onChange={(evt) => setProjectId(evt.target.value)}
            >
              {arrProjects.map((p) => (
                <option key={p.project_id} value={p.project_id}>{projectOptionLabel(p, arrProjects)}</option>
              ))}
            </select>
          </label>
          {registering && (
            <p className="muted small" role="status" style={{ margin: 0 }}>
              正在登记 Worker：完成前不会切换项目。
            </p>
          )}

          {activationLoading && jsCurrent === null && (
            <p className="muted" role="status">正在读取该项目的激活状态…</p>
          )}

          {!activationLoading && jsCurrent === null && activationError !== null && (
            <div className="row">
              <p className="error" style={{ margin: 0 }}>无法读取激活状态：{activationError}</p>
              <button type="button" disabled={bScopeFrozen}
                onClick={() => void loadProject(projectId, true)}>重试读取</button>
            </div>
          )}

          {jsCurrent !== null && (
            <>
              {jsCurrent.enabled && blockerText(jsCurrent) !== null && (
                <p className="banner" role="status">
                  已批准但未生效：{blockerText(jsCurrent)}
                </p>
              )}
              {jsCurrent.enabled && (
                <dl className={styles.summary} aria-label="已批准参数">
                  <dt>授权代数</dt>
                  <dd>{jsCurrent.authorization_generation ?? "（未记录）"}</dd>
                  <dt>Worker</dt>
                  <dd>{jsCurrent.worker?.registration_id ?? "（未记录）"}</dd>
                  <dt>标签</dt>
                  <dd>
                    {arrApprovedLabels.length === 0
                      ? "（无）"
                      : arrApprovedLabels.map((c) =>
                        `${c.name}·${c.pace === "interval" ? "间隔" : "点"}${c.bLegacy === true ? "（已停用/已不存在）" : ""}`,
                      ).join("、")}
                  </dd>
                  <dt>窗口 / 额度</dt>
                  <dd>
                    {jsCurrent.window !== null && jsCurrent.window !== undefined
                      ? `${formatSeconds(jsCurrent.window.window_us)} 秒 / ${jsCurrent.window.max_output_tokens} tokens`
                      : "（未记录）"}
                  </dd>
                </dl>
              )}
              {!jsCurrent.enabled && jsCurrent.revision > 0 && jsCurrent.evidence != null && (
                <p className="muted small" style={{ margin: 0 }}>
                  该项目曾批准、目前未启用；重新启用是一份新授权，证明需重新确认。
                </p>
              )}

              <form onSubmit={(evt) => void save(evt)}>
                <div className={styles.formGrid}>
                  <label>
                    推理 Worker
                    <select
                      id="ai-activation-worker"
                      disabled={busy || activationLoading || arrWorkers === null || arrWorkers.length === 0}
                      value={workerId}
                      onChange={(evt) => {
                        setWorkerId(evt.target.value);
                        intentKeyRef.current = null;
                      }}
                    >
                      <option value="" disabled>
                        {arrWorkers === null ? "正在读取 Worker…" : "请选择本项目的 Worker"}
                      </option>
                      {arrWorkers?.map((w) => (
                        <option key={w.registration_id} value={w.registration_id}>
                          {workerLabel(w)}
                        </option>
                      ))}
                    </select>
                  </label>
                  {workersError !== null && <p className="error">{workersError}</p>}
                  {arrWorkers !== null && arrWorkers.length > 0 && (
                    <p className="muted small" style={{ margin: 0 }}>
                      这里只是本项目已登记的 Worker；选择它不会让它开始处理。
                    </p>
                  )}

                  {arrWorkers !== null && arrWorkers.length === 0 && (
                    <div className={styles.consent}>
                      <p style={{ margin: 0 }}>
                        本项目还没有可用的 Worker，无法启用。可登记一个具备数据转换权限的现有账户：
                        只建立服务会话绑定，<strong>不会启动 Worker、也不会下发凭据</strong>。
                      </p>
                      {usersError !== null && <p className="error">{usersError}</p>}
                      <div className="row" style={{ alignItems: "flex-end" }}>
                        <label style={{ flex: "1 1 12rem" }}>
                          登记为 Worker 的账户
                          <select
                            id="ai-activation-register-user"
                            disabled={registering || busy}
                            value={registerUserId}
                            onChange={(evt) => setRegisterUserId(evt.target.value)}
                          >
                            <option value="" disabled>
                              {arrUsers === null ? "（先点“查看可登记账户”）" : "请选择账户"}
                            </option>
                            {(arrUsers ?? [])
                              .filter((u) => !u.admin && !u.disabled)
                              .map((u) => (
                                <option key={u.user_id} value={u.user_id}>{userLabel(u)}</option>
                              ))}
                          </select>
                        </label>
                        <button type="button" id="ai-activation-load-users" disabled={registering || busy || usersLoading}
                          onClick={() => void loadUsers()}>
                          {usersLoading ? "读取中…" : "查看可登记账户"}
                        </button>
                        <button type="button" disabled={registering || busy || registerUserId === ""}
                          onClick={() => void registerWorker()}>
                          {registering ? "登记中…" : "登记为 Worker"}
                        </button>
                      </div>
                      <p className="muted small" style={{ margin: 0 }}>
                        Bearer 凭据由管理员经管理接口签发、运维在部署机绑定；本页不接收、不显示、也不签发凭据。
                      </p>
                    </div>
                  )}

                  <div>
                    <p className="muted" style={{ margin: "0 0 6px" }}>
                      标签（点：单个时刻；间隔：一段时间）
                    </p>
                    {labelsError !== null && <p className="error">{labelsError}</p>}
                    {arrLabels === null && labelsError === null && (
                      <p className="muted small" role="status">正在读取标签…</p>
                    )}
                    {arrLabels !== null && arrSelectable.length === 0 && (
                      <div className={styles.emptyHint}>
                        本项目还没有启用的标签。请先在「标注」里创建并启用标签后再回来。
                      </div>
                    )}
                    {arrSelectable.length > 0 && (
                      <div className={styles.labelList} role="group" aria-label="参与 AI 的标签">
                        {arrSelectable.map((label) => {
                          const strId = label.label_id ?? "";
                          const jsChoice = jsChosen(strId);
                          const bSelectable = strId !== "" && label.active !== false;
                          return (
                            <label key={strId || label.name} className={styles.labelRow}>
                              <input
                                type="checkbox"
                                checked={jsChoice !== undefined}
                                disabled={busy || !bSelectable}
                                onChange={() => toggleLabel(label)}
                              />
                              <span>{label.name}</span>
                              {jsChoice !== undefined && (
                                <span className={styles.paceToggle} role="group"
                                  aria-label={`${label.name} 的请求方式`}>
                                  <button type="button" disabled={busy}
                                    aria-pressed={jsChoice.pace === "point"}
                                    onClick={(evt) => { evt.preventDefault(); setPace(strId, "point"); }}>点</button>
                                  <button type="button" disabled={busy}
                                    aria-pressed={jsChoice.pace === "interval"}
                                    onClick={(evt) => { evt.preventDefault(); setPace(strId, "interval"); }}>间隔</button>
                                </span>
                              )}
                            </label>
                          );
                        })}
                      </div>
                    )}
                  </div>

                  <label>
                    摄像头标识（camera key）
                    <input
                      id="ai-activation-camera-key"
                      autoComplete="off"
                      spellCheck={false}
                      disabled={busy}
                      value={camera}
                      placeholder="例如 front-left"
                      onChange={(evt) => {
                        setCamera(evt.target.value);
                        intentKeyRef.current = null;
                      }}
                    />
                  </label>
                  <p className="muted small" style={{ margin: 0 }}>
                    填写该路图像采集时的相机名，推理结果会归到这一路。
                  </p>

                  <div className={styles.inlinePair}>
                    <label>
                      {`窗口时长（秒，大于 0 且不超过 ${kMaxWindowSec}）`}
                      <input
                        id="ai-activation-window-sec"
                        type="number"
                        min={0}
                        max={kMaxWindowSec}
                        step={1}
                        disabled={busy}
                        value={windowSec}
                        onChange={(evt) => { setWindowSec(evt.target.value); intentKeyRef.current = null; }}
                      />
                    </label>
                    <label>
                      {`单窗输出额度（tokens，1–${kMaxOutputTokens}）`}
                      <input
                        id="ai-activation-max-tokens"
                        type="number"
                        min={1}
                        max={kMaxOutputTokens}
                        step={1}
                        disabled={busy}
                        value={maxTokens}
                        onChange={(evt) => { setMaxTokens(evt.target.value); intentKeyRef.current = null; }}
                      />
                    </label>
                  </div>
                  {strWindowError !== null && (
                    <p className="error" style={{ margin: 0 }} role="alert">{strWindowError}</p>
                  )}
                  <p className="muted small" style={{ margin: 0 }}>
                    {`一次任务只处理一个窗口、只发一次调用；单窗输出额度为 1–${kMaxOutputTokens} 的整数。`}
                    页面不会自动或定时发请求。
                  </p>

                  <div className={styles.consent}>
                    <label className={styles.labelRow}>
                      <input
                        type="checkbox"
                        checked={bApproved}
                        disabled={busy}
                        onChange={(evt) => { setBApproved(evt.target.checked); intentKeyRef.current = null; }}
                      />
                      <span>
                        我确认：启用会把本项目的图像发送到 R4（第三方网关），画面会离开本部署。
                      </span>
                    </label>
                    <label>
                      证明文件 SHA-256
                      <input
                        id="ai-activation-attestation-sha"
                        autoComplete="off"
                        spellCheck={false}
                        disabled={busy}
                        value={artifactSha}
                        placeholder="64 位十六进制"
                        onChange={(evt) => { setArtifactSha(evt.target.value); intentKeyRef.current = null; }}
                      />
                    </label>
                    {strSessionUser === null && (
                      <label>
                        声明人（attested_by）
                        <input
                          id="ai-activation-attested-by"
                          autoComplete="off"
                          spellCheck={false}
                          disabled={busy}
                          value={attestedBy}
                          onChange={(evt) => { setAttestedBy(evt.target.value); intentKeyRef.current = null; }}
                        />
                      </label>
                    )}
                    <p className="muted small" style={{ margin: 0 }}>
                      由运维生成提供，本页只如实记录、不核验文件内容。声明人默认取当前登录用户。
                    </p>
                  </div>

                  {strConfigBlocked !== null && (
                    <p className="banner" role="status">{strConfigBlocked}</p>
                  )}
                </div>

                {bRevisionStale && (
                  <p className="banner" role="status">
                    启用已暂停：本地 revision 已过期。请先刷新 revision（表单内容保留），再用新 revision 启用。
                  </p>
                )}

                <div className="row" style={{ marginTop: "var(--space-3)" }}>
                  <button className="primary" type="submit"
                    disabled={busy || activationLoading || bRevisionStale || !bWindowValid || !bTokensValid ||
                      arrLabels === null || arrWorkers === null || arrWorkers.length === 0 ||
                      strConfigBlocked !== null}>
                    {busy ? "提交中…" : jsCurrent.enabled ? "保存启用参数" : "启用"}
                  </button>
                  {jsCurrent.enabled && (
                    <button type="button" disabled={busy || activationLoading} onClick={() => void disable()}>
                      停用
                    </button>
                  )}
                  {bRevisionStale && (
                    <button type="button" disabled={bScopeFrozen || activationLoading}
                      onClick={() => void refreshRevision()}>
                      仅刷新 revision（保留输入）
                    </button>
                  )}
                  <button type="button" disabled={bScopeFrozen || activationLoading}
                    onClick={() => void loadProject(projectId, true)}>
                    刷新状态
                  </button>
                  {(busy || activationLoading) && (
                    <span className="muted small" role="status">正在与服务端同步…</span>
                  )}
                </div>
              </form>
            </>
          )}
        </div>
      )}
    </section>
  );
}

/** 微秒 -> 秒的展示：整秒不带小数，否则保留 3 位（毫秒级足够阅读）。 */
function formatSeconds(nUs: number): string {
  const nSec = nUs / 1_000_000;
  return Number.isInteger(nSec) ? String(nSec) : String(Math.round(nSec * 1000) / 1000);
}
