/**
 * AI 模型设置（OpenAI 官方 / r4.codes 命名端点）。
 *
 * - 仅平台管理员进入；非管理员整页替换为提示，且不发起任何读取。
 * - 浏览器可配置 Base URL（只接受官方/R4 两个已批准端点）、协议、模型、响应模型、
 *   思考等级与可选的上下文/最大输出容量。
 * - 管理员可临时填写 API Key 查询模型目录；密钥只在本页内存与本次 HTTPS/回环请求中
 *   使用，不写入配置、数据库或浏览器存储。模型可从目录选择，也可手填。Worker 运行时
 *   密钥仍由运维在部署机本地命令绑定，与目录查询密钥分开。
 * - 保存配置不等于启用 AI 任务：保存不会自动发起模型调用或产生费用；启用项目 AI 仍需
 *   在下方「AI 项目激活」单独审核（目录里列出的模型也不代表项目已就绪）。
 * - 写请求按用户意图复用幂等键：网络/超时/5xx 等不明确失败原样重试复用同一键；
 *   revision 冲突会重新读取并保留表单内容，读取失败则冻结保存，只允许显式刷新
 *   revision；idempotency_conflict 单独处理；表单再次编辑视为新意图，换新键。
 * - 快照绑定加载它的 ApiClient 实例；换实例（即使外层 strSessionKey 相同）时清空
 *   表单/busy/提示/幂等键，旧实例的迟到响应不得写入新界面。
 */

import { useEffect, useRef, useState, type FormEvent } from "react";
import { SpApiError, describeApiError, type ApiClient } from "../api/client";
import {
  OpenAiConfigApi,
  classifyOpenAiBaseUrl,
  kOpenAiChatProtocol,
  kOpenAiConfigPath,
  kOpenAiEndpointPresets,
  kOpenAiMaxDeclaredTokens,
  kOpenAiReasoningEfforts,
  kOfficialOpenAiBaseUrl,
  kOpenAiProtocol,
  kR4OpenAiBaseUrl,
  normalizeOpenAiBaseUrl,
  openAiEndpointPreset,
  type OpenAiConfigInput,
  type OpenAiConfigSnapshot,
  type OpenAiEndpointKind,
  type OpenAiProtocol,
  type OpenAiReasoningEffort,
} from "../api/aiOpenAi";
import { makeEventId } from "../annotation/model";
import { AiProjectActivationCard } from "./AiProjectActivation";

/**
 * 判定失败是否属于“不清楚服务端是否已提交”的瞬时失败。
 *
 * 这类失败重试必须复用同一幂等键；明确的 4xx（409 另走刷新分支）不在此列。
 */
function isUnclearFailure(err: unknown): boolean {
  return !(err instanceof SpApiError) || err.status === 0 || err.status >= 500;
}

/**
 * 写请求幂等键。
 *
 * `crypto.randomUUID()` 只在安全上下文（HTTPS / localhost）可用；内网普通 HTTP 部署
 * 下它是 undefined。走 globalThis 并先判存在，缺失时回落到既有的 makeEventId（自带唯一性兜底）。
 */
function newKey(): string {
  if (typeof globalThis.crypto?.randomUUID === "function") return globalThis.crypto.randomUUID();
  return makeEventId();
}


/**
 * 校验可选的正整数容量输入。
 *
 * @param strRaw 输入框文本（去空白后为空 = 未填写）。
 * @returns 合法返回数字；空返回 null；非法返回 `{ error }`。
 */
function parseCapacity(strRaw: string, strLabel: string): number | null | { error: string } {
  const strTrimmed = strRaw.trim();
  if (strTrimmed === "") return null;
  if (!/^\d+$/.test(strTrimmed)) return { error: `${strLabel}必须是正整数。` };
  const n = Number(strTrimmed);
  if (!Number.isSafeInteger(n) || n <= 0) return { error: `${strLabel}必须是正整数。` };
  if (n > kOpenAiMaxDeclaredTokens) return { error: `${strLabel}不能超过 ${kOpenAiMaxDeclaredTokens.toLocaleString("en-US")}。` };
  return n;
}

/**
 * 管理员 AI 模型设置页。
 *
 * Props 要点：
 * - `api`：当前会话的客户端；实例变化时作废在途请求与幂等键。
 */
export function AiOpenAiSettingsPage({ api }: { api: ApiClient }) {
  const [snapshot, setSnapshot] = useState<OpenAiConfigSnapshot | null>(null);
  // 快照属于哪个 ApiClient 实例。外层 strSessionKey 可能不变（例如 CSRF 刷新重建
  // ApiClient），因此不能只按会话身份判断；旧实例的快照不得在新实例下显示或保存。
  const [loadedApi, setLoadedApi] = useState<ApiClient | null>(null);
  const [endpointKind, setEndpointKind] = useState<OpenAiEndpointKind | null>("official");
  const [model, setModel] = useState("");
  const [expectedModel, setExpectedModel] = useState("");
  const [apiKey, setApiKey] = useState("");
  const [fetchedModels, setFetchedModels] = useState<string[]>([]);
  // 协议：默认 Responses。官方端点只能 Responses；R4 端点可选 Responses 或 Chat。
  const [protocol, setProtocol] = useState<OpenAiProtocol>(kOpenAiProtocol);
  // 可编辑的 Base URL：留空时回落到所选命名端点；手填也只接受官方/R4 两个已批准端点（保存/查询时规范化）。
  const [baseUrlInput, setBaseUrlInput] = useState("");

  // 推理等级 + 可选容量（tokens）。容量只在用户选择/填写后提交，未填则不下发。
  const [reasoningEffort, setReasoningEffort] = useState<OpenAiReasoningEffort>("default");
  const [contextTokens, setContextTokens] = useState("");
  const [maxOutputTokens, setMaxOutputTokens] = useState("");

  const [loading, setLoading] = useState(true);
  const [saving, setSaving] = useState(false);
  const [fetchingModels, setFetchingModels] = useState(false);
  const [unavailable, setUnavailable] = useState(false);
  // 409 后如果没能重新读取最新 revision，就冻结保存，避免继续拿旧 revision 提交；
  // 只允许显式刷新 revision（保留表单内容）后再保存。
  const [bRevisionStale, setBRevisionStale] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [note, setNote] = useState<string | null>(null);

  const aliveRef = useRef(true);
  const apiRef = useRef(api);
  apiRef.current = api;
  const loadSeqRef = useRef(0);
  const saveSeqRef = useRef(0);
  const catalogSeqRef = useRef(0);
  const abortRef = useRef<AbortController | null>(null);
  const catalogAbortRef = useRef<AbortController | null>(null);

  // 一次用户意图固定一个幂等键。未明确失败时保留；409 或明确拒绝后清除；
  // 表单再次编辑视为新意图，随之清除。
  const intentKeyRef = useRef<string | null>(null);

  const bAdmin = api.isAdmin;
  // 只有当前 api 实例加载的快照才可显示/保存；外层 strSessionKey 相同但 ApiClient
  // 实例已换时，旧快照不能冒充当前配置。
  const jsCurrentSnapshot = loadedApi === api ? snapshot : null;

  /**
   * 读取当前配置。
   *
   * @param bSyncForm true 时用服务端值同步表单（首次进入、保存成功、显式重试）；
   *                  false 时只刷新 revision/状态，保留用户正在编辑的内容（409）。
   * @returns 成功时的快照；被取消、迟到或失败时为 null。
   */
  const loadSnapshot = async (bSyncForm: boolean): Promise<OpenAiConfigSnapshot | null> => {
    if (!api.isAdmin) return null;
    const nSeq = ++loadSeqRef.current;
    abortRef.current?.abort();
    const hAbort = new AbortController();
    abortRef.current = hAbort;
    setLoading(true);
    setError(null);
    try {
      const jsNext = await new OpenAiConfigApi(api).getConfig(hAbort.signal);
      if (!aliveRef.current || apiRef.current !== api || nSeq !== loadSeqRef.current) return null;
      setSnapshot(jsNext);
      setLoadedApi(api);
      setUnavailable(false);
      // 已拿到当前实例的权威 revision，可以解除 409 后的保存冻结。
      setBRevisionStale(false);
      if (bSyncForm) {
        setEndpointKind(classifyOpenAiBaseUrl(jsNext.base_url));
        setModel(jsNext.model ?? "");
        setExpectedModel(jsNext.expected_response_model ?? "");
        // 回填服务端保存的实际协议（Responses 或 Chat）。
        setProtocol(jsNext.protocol === kOpenAiChatProtocol ? kOpenAiChatProtocol : kOpenAiProtocol);
        // 编辑态直接显示服务端已保存的地址（未配置时用所选端点的规范地址）；可继续编辑。
        const strSaved = jsNext.base_url ?? "";
        setBaseUrlInput(
          strSaved !== ""
            ? strSaved
            : (classifyOpenAiBaseUrl(strSaved) === "r4" ? kR4OpenAiBaseUrl : kOfficialOpenAiBaseUrl),
        );
        // 回填推理等级与容量（v28 之前快照可能没有这些可选字段）。
        setReasoningEffort(jsNext.reasoning_effort ?? "default");
        const nCtx = jsNext.context_window_tokens;
        const nOut = jsNext.max_output_window_tokens;
        setContextTokens(typeof nCtx === "number" && nCtx > 0 ? String(nCtx) : "");
        setMaxOutputTokens(typeof nOut === "number" && nOut > 0 ? String(nOut) : "");
      }
      return jsNext;
    } catch (err) {
      if (!aliveRef.current || apiRef.current !== api || nSeq !== loadSeqRef.current) return null;
      if (err instanceof SpApiError && err.status === 404) {
        if (bSyncForm) {
          // 首次读取或显式重试：接口不存在，不显示伪造的默认表单。
          setUnavailable(true);
          setSnapshot(null);
          setLoadedApi(null);
        } else {
          // 409 后的刷新失败：保留用户意图与表单，只把失败原因说清楚。
          setError("刷新当前配置失败：服务端未提供 AI 配置接口（404）。表单内容已保留。");
        }
      } else {
        setError(describeApiError(err));
      }
      return null;
    } finally {
      if (aliveRef.current && apiRef.current === api && nSeq === loadSeqRef.current) {
        setLoading(false);
      }
    }
  };

  useEffect(() => {
    aliveRef.current = true;
    // 换 ApiClient 实例（包括 CSRF 刷新导致的重建）时，旧实例的快照、表单、busy、
    // 提示与幂等键都属于旧 scope：立即清掉，避免同 strSessionKey 下显示旧表单或卡死。
    // 旧请求由 apiRef/代次校验丢弃；这里给代次加一，让尚未返回的旧保存也及时失效。
    loadSeqRef.current += 1;
    saveSeqRef.current += 1;
    catalogSeqRef.current += 1;
    catalogAbortRef.current?.abort();
    catalogAbortRef.current = null;
    intentKeyRef.current = null;
    setSnapshot(null);
    setLoadedApi(null);
    setEndpointKind("official");
    setModel("");
    setExpectedModel("");
    setApiKey("");
    setFetchedModels([]);
    setProtocol(kOpenAiProtocol);
    // 换实例/登出：编辑态地址与容量都属于旧 scope，必须清掉。
    setBaseUrlInput("");
    setReasoningEffort("default");
    setContextTokens("");
    setMaxOutputTokens("");
    setLoading(true);
    setSaving(false);
    setFetchingModels(false);
    setUnavailable(false);
    setBRevisionStale(false);
    setError(null);
    setNote(null);
    if (!api.isAdmin) {
      setLoading(false);
      return () => {
        aliveRef.current = false;
        abortRef.current?.abort();
        catalogAbortRef.current?.abort();
      };
    }
    void loadSnapshot(true);
    return () => {
      aliveRef.current = false;
      abortRef.current?.abort();
      catalogAbortRef.current?.abort();
    };
    // 只按 api 实例重读；loadSnapshot 已用实例与代次校验迟到响应。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api]);

  const refreshRevision = async (): Promise<void> => {
    if (!bAdmin || saving || loading) return;
    setNote(null);
    setError(null);
    const jsNext = await loadSnapshot(false);
    if (!aliveRef.current || apiRef.current !== api) return;
    if (jsNext !== null) {
      setNote(`已读取最新 revision ${jsNext.revision}；表单内容保持不变。`);
    }
  };

  /** 表单当前生效的 Base URL：手填优先，留空则取命名端点规范地址。 */
  const effectiveBaseUrl = (): string | null => {
    const strTrimmed = baseUrlInput.trim();
    if (strTrimmed !== "") return strTrimmed;
    return endpointKind === null ? null : openAiEndpointPreset(endpointKind).base_url;
  };
  const bChatEndpoint = classifyOpenAiBaseUrl(effectiveBaseUrl()) === "r4";

  const fetchModels = async (): Promise<void> => {
    if (!bAdmin || saving || loading || fetchingModels) return;
    const strApiKey = apiKey.trim();
    if (strApiKey === "" || strApiKey.length > 512 || /[^\x21-\x7e]/.test(strApiKey)) {
      setError("API Key 必须是 1–512 个可见 ASCII 字符。");
      return;
    }
    const strBaseRaw = effectiveBaseUrl();
    if (strBaseRaw === null) {
      setError("请选择命名端点或填写 Base URL。");
      return;
    }
    let strBaseUrl: string;
    try {
      strBaseUrl = normalizeOpenAiBaseUrl(strBaseRaw);
    } catch (err) {
      setError(err instanceof TypeError ? err.message : "Base URL 不合法。");
      return;
    }

    catalogAbortRef.current?.abort();
    const hAbort = new AbortController();
    catalogAbortRef.current = hAbort;
    const nSeq = ++catalogSeqRef.current;
    setFetchingModels(true);
    setError(null);
    setNote(null);
    setFetchedModels([]);
    // API 客户端在同步发起 fetch 时序列化请求体；清空受控输入，避免密钥留在表单中。
    setApiKey("");
    try {
      const jsCatalog = await new OpenAiConfigApi(api).listModels(
        strBaseUrl, strApiKey, hAbort.signal);
      if (!aliveRef.current || apiRef.current !== api || nSeq !== catalogSeqRef.current) return;
      const vModelIds = Array.isArray(jsCatalog?.models)
        ? jsCatalog.models.flatMap((item) =>
            typeof item?.id === "string" ? [item.id] : [])
        : [];
      setFetchedModels(vModelIds);
      setNote(vModelIds.length === 0
        ? "查询成功，但该端点没有返回可用模型。"
        : `已获取 ${vModelIds.length} 个模型；从模型输入框的列表中选择。`);
    } catch (err) {
      if (!aliveRef.current || apiRef.current !== api || nSeq !== catalogSeqRef.current) return;
      setError(describeApiError(err));
    } finally {
      if (aliveRef.current && apiRef.current === api && nSeq === catalogSeqRef.current) {
        catalogAbortRef.current = null;
        setFetchingModels(false);
      }
    }
  };

  const save = async (evt: FormEvent<HTMLFormElement>): Promise<void> => {
    evt.preventDefault();
    if (!bAdmin || saving || loading || fetchingModels || bRevisionStale ||
        jsCurrentSnapshot === null || endpointKind === null) return;
    const strModel = model.trim();
    const strExpected = expectedModel.trim() || strModel;
    // 生效 Base URL：手填优先，留空取命名端点规范地址。
    const strBaseRaw = effectiveBaseUrl();
    if (strModel === "") {
      setError("请填写模型名称（例如 deepseek-v4.1-flash）。");
      return;
    }
    if (strBaseRaw === null) {
      setError("请选择命名端点或填写 Base URL。");
      return;
    }
    let strBaseUrl: string;
    try {
      strBaseUrl = normalizeOpenAiBaseUrl(strBaseRaw);
    } catch (err) {
      setError(err instanceof TypeError ? err.message : "Base URL 不合法。");
      return;
    }
    // 官方端点只支持 Responses；R4 端点可选 Responses 或 Chat。
    if (strBaseUrl === kOfficialOpenAiBaseUrl && protocol !== kOpenAiProtocol) {
      setError("OpenAI 官方端点只支持 Responses 协议；如需 Chat，请使用 r4.codes 网关。");
      return;
    }
    // 可选容量：正整数、≤ 10,000,000；两者都填时输出 ≤ 上下文。
    const nCtxParsed = parseCapacity(contextTokens, "上下文长度");
    if (nCtxParsed !== null && typeof nCtxParsed === "object") {
      setError(nCtxParsed.error);
      return;
    }
    const nOutParsed = parseCapacity(maxOutputTokens, "最大输出长度");
    if (nOutParsed !== null && typeof nOutParsed === "object") {
      setError(nOutParsed.error);
      return;
    }
    if (typeof nCtxParsed === "number" && typeof nOutParsed === "number" && nOutParsed > nCtxParsed) {
      setError("最大输出长度不能超过上下文长度。");
      return;
    }
    const strKey = intentKeyRef.current ?? newKey();
    intentKeyRef.current = strKey;
    setSaving(true);
    setError(null);
    setNote(null);
    const nSeq = ++saveSeqRef.current;
    try {
      const jsBody: OpenAiConfigInput = {
        expected_revision: jsCurrentSnapshot.revision,
        base_url: strBaseUrl,
        // 选 Chat 时 normalizeOpenAiConfigInput 会补 output_mode/chat_token_field。
        protocol,
        model: strModel,
        expected_response_model: strExpected,
      };
      // 推理等级：服务端按整份替换保存。选了非默认就下发；若“之前非默认、现在改回默认”，
      // 必须显式发 'default' 才能清除旧值；从未设置过且仍是默认时不下发，保持旧配置兼容。
      const strPrevEffort = jsCurrentSnapshot.reasoning_effort;
      const bPrevNonDefault = strPrevEffort !== undefined && strPrevEffort !== null &&
        strPrevEffort !== "default";
      if (reasoningEffort !== "default") {
        jsBody.reasoning_effort = reasoningEffort;
      } else if (bPrevNonDefault) {
        jsBody.reasoning_effort = "default";
      }
      // 容量：服务端按整份替换保存（不是 patch）。只要用户想要某个非空容量值就一定要带上，
      // 否则保存会把它清掉。清空且旧值存在时显式 null 以清除；从未设置且仍空则不下发。
      const vCtxPrev = jsCurrentSnapshot.context_window_tokens;
      const vOutPrev = jsCurrentSnapshot.max_output_window_tokens;
      if (typeof nCtxParsed === "number") {
        jsBody.context_window_tokens = nCtxParsed;
      } else if (vCtxPrev !== undefined && vCtxPrev !== null) {
        jsBody.context_window_tokens = null;
      }
      if (typeof nOutParsed === "number") {
        jsBody.max_output_window_tokens = nOutParsed;
      } else if (vOutPrev !== undefined && vOutPrev !== null) {
        jsBody.max_output_window_tokens = null;
      }
      await new OpenAiConfigApi(api).saveConfig(jsBody, strKey);
      if (!aliveRef.current || apiRef.current !== api || nSeq !== saveSeqRef.current) return;
      // 成功后清键：下一次保存是新的服务端命令。响应正文不作为状态来源，
      // 重新 GET 读取权威 revision（PUT 响应形状不在本切片约定内）。
      intentKeyRef.current = null;
      setNote("配置已保存；正在读取最新状态…");
      const jsNext = await loadSnapshot(true);
      if (!aliveRef.current || apiRef.current !== api || nSeq !== saveSeqRef.current) return;
      setNote(jsNext === null
        ? "配置已保存，但重新读取当前配置失败；请重试读取以确认 revision。"
        : `配置已保存（revision ${jsNext.revision}）。保存不会启动 AI 任务。`);
    } catch (err) {
      if (!aliveRef.current || apiRef.current !== api || nSeq !== saveSeqRef.current) return;
      if (err instanceof SpApiError && err.status === 409) {
        // 明确冲突先换新键。idempotency_conflict 是同键异内容：重试即可，不需要刷新
        // revision；revision 冲突才需要读取新 revision，并在读取成功前冻结保存。
        intentKeyRef.current = null;
        if (err.code === "idempotency_conflict") {
          setError("保存请求与同一幂等键的既有内容不一致（idempotency_conflict）。请重新保存；表单内容已保留。");
        } else {
          setBRevisionStale(true);
          const jsNext = await loadSnapshot(false);
          if (!aliveRef.current || apiRef.current !== api || nSeq !== saveSeqRef.current) return;
          if (jsNext === null) {
            // loadSnapshot 失败时已给出具体错误；这里补上“为什么保存被暂停”。
            setError("配置保存冲突（revision 冲突），且重新读取当前 revision 失败。请点「仅刷新 revision」后重试；表单内容已保留。");
          } else {
            setNote(`配置已被其他管理员更新（revision 冲突）。已重新读取 revision ${jsNext.revision}；表单保留你填写的内容，请核对后再保存。`);
          }
        }
      } else if (err instanceof TypeError) {
        // 本地校验失败（例如 model/协议不满足约束）：明确拒绝，不当作“可能已提交”。
        intentKeyRef.current = null;
        setError(err.message);
      } else if (isUnclearFailure(err)) {
        // 可能已经在服务端提交：保留键，原样重试会得到同一结果而不是第二次写入。
        setError(`${describeApiError(err)}。请求可能已经提交；可以原样重试，重试会复用同一幂等键。`);
      } else {
        intentKeyRef.current = null;
        if (err instanceof SpApiError && err.status === 404) {
          setUnavailable(true);
          setSnapshot(null);
          setLoadedApi(null);
        } else {
          setError(describeApiError(err));
        }
      }
    } finally {
      if (aliveRef.current && apiRef.current === api && nSeq === saveSeqRef.current) {
        setSaving(false);
      }
    }
  };

  if (!bAdmin) {
    return (
      <section className="card empty-state">
        <h1>没有管理员权限</h1>
        <p className="muted">仅平台管理员可以查看和修改 AI 模型连接配置。</p>
      </section>
    );
  }

  return (
    <div className="page">
      <div className="page-head">
        <h1>AI 模型设置</h1>
        <p className="lede">
          配置 OpenAI 或 r4.codes 网关的连接与模型参数。
        </p>
      </div>

      {error !== null && <p className="error" role="alert">{error}</p>}
      {note !== null && <p className="banner" role="status">{note}</p>}

      {loading && jsCurrentSnapshot === null && !unavailable && (
        <section className="card">
          <p className="muted" role="status">正在读取 AI 配置…</p>
        </section>
      )}

      {unavailable && jsCurrentSnapshot === null && (
        <section className="card" role="alert">
          <h2>AI 配置接口不可用</h2>
          <p>
            服务端返回 404：当前部署未提供 <code>{kOpenAiConfigPath}</code> 接口，
            可能正在运行尚未包含该功能的旧版本。
          </p>
          <p className="muted">
            本页不会显示默认值或猜测已有配置；请升级服务端后重试。
          </p>
          <button onClick={() => void loadSnapshot(true)}>重试读取</button>
        </section>
      )}

      {!loading && jsCurrentSnapshot === null && !unavailable && error !== null && (
        <section className="card">
          <h2>无法读取 AI 配置</h2>
          <p className="muted">请检查当前账号是否为管理员以及服务端是否可用。</p>
          <button onClick={() => void loadSnapshot(true)}>重试读取</button>
        </section>
      )}

      {jsCurrentSnapshot !== null && (
        <>
          <section className="card" aria-label="配置状态">
            <div className="row">
              <h2>配置状态</h2>
              <span className={`state ${jsCurrentSnapshot.configured ? "succeeded" : "queued"}`}>
                {jsCurrentSnapshot.configured ? "已保存" : "尚未保存"}
              </span>
              <span className="muted small">revision {jsCurrentSnapshot.revision}</span>
            </div>
            <p className="muted">
              {jsCurrentSnapshot.configured
                ? "已保存的配置只包含端点、协议、模型名与模型参数，不包含 API Key。"
                : "尚未保存连接配置；保存前不会写入任何状态。"}
              保存配置不会授权运行时，也不会启用 AI 或自动发起模型调用。
              本页输入的 API Key 仅用于模型目录查询；Worker 运行时用的凭据由运维在部署机按所选端点
              本地绑定（见下方“Worker 运行时密钥”）。
            </p>
            <p className="muted">
              保存或重新读取配置不会调用模型或改动项目数据。辅助标注须单独启用项目权限，AI 审核仍未开放。
            </p>
          </section>

          <section className="card" aria-label="模型连接与参数">
            <form onSubmit={(evt) => void save(evt)}>
              <h2>模型连接与参数</h2>
              <div style={{ display: "grid", gap: "var(--space-3)", maxWidth: "44rem" }}>
                <label>
                  命名网关
                  <select
                    id="ai-openai-endpoint"
                    disabled={saving || loading || fetchingModels}
                    value={endpointKind ?? ""}
                    onChange={(evt) => {
                      const strKind = evt.target.value;
                      const strNext = strKind === "official" || strKind === "r4" ? strKind : null;
                      setEndpointKind(strNext);
                      setFetchedModels([]);
                      setApiKey("");
                      // 选命名端点即把地址切到该端点的规范地址（清掉此前的自定义覆盖）。
                      setBaseUrlInput(strNext === null ? "" : openAiEndpointPreset(strNext).base_url);
                      // 官方端点只支持 Responses；选 r4 时保留当前协议（默认仍 Responses，Chat 需显式选）。
                      if (strNext === "official") setProtocol(kOpenAiProtocol);
                      // 选择新端点即新意图：上一条未确认请求的键不再代表这次输入。
                      intentKeyRef.current = null;
                    }}
                  >
                    {endpointKind === null && (
                      <option value="" disabled>请选择命名端点</option>
                    )}
                    {kOpenAiEndpointPresets.map((preset) => (
                      <option key={preset.kind} value={preset.kind}>{preset.name}</option>
                    ))}
                  </select>
                </label>
                <label>
                  Base URL（可编辑）
                  <input
                    id="ai-openai-base-url"
                    type="url"
                    spellCheck={false}
                    autoComplete="off"
                    disabled={saving || loading || fetchingModels}
                    placeholder={endpointKind === null
                      ? (jsCurrentSnapshot.base_url ?? kOfficialOpenAiBaseUrl)
                      : openAiEndpointPreset(endpointKind).base_url}
                    value={baseUrlInput}
                    onChange={(evt) => {
                      const strInput = evt.target.value;
                      const strNextBase = strInput.trim() || (endpointKind === null ? null : openAiEndpointPreset(endpointKind).base_url);
                      setBaseUrlInput(strInput);
                      setFetchedModels([]);
                      setApiKey("");
                      if (classifyOpenAiBaseUrl(strNextBase) === "official") setProtocol(kOpenAiProtocol);
                      intentKeyRef.current = null;
                    }}
                  />
                </label>
                <p className="muted small" style={{ margin: 0 }}>
                  留空即用所选命名端点（<code>{kOfficialOpenAiBaseUrl}</code> 或{" "}
                  <code>{kR4OpenAiBaseUrl}</code>）；手填也只接受这两个端点。
                </p>
                <label>
                  API Key（仅用于本次获取模型）
                  <input
                    id="ai-openai-api-key"
                    type="password"
                    autoComplete="new-password"
                    spellCheck={false}
                    maxLength={512}
                    disabled={saving || loading || fetchingModels}
                    value={apiKey}
                    onChange={(evt) => setApiKey(evt.target.value)}
                  />
                </label>
                <p className="muted small" style={{ margin: 0 }}>
                  密钥不会保存到配置、数据库或浏览器存储；仅通过 HTTPS 或本机回环连接发送给平台，
                  平台只用它请求所填端点的 <code>/models</code>。
                </p>
                <button
                  type="button"
                  disabled={saving || loading || fetchingModels || apiKey.trim() === ""}
                  onClick={() => void fetchModels()}
                >
                  {fetchingModels ? "正在获取模型…" : "获取模型"}
                </button>
                {endpointKind === null && (
                  <p className="banner" role="alert">
                    当前保存的 base_url 不属于本页支持的两个命名端点。请选择命名端点后
                    重新保存；本页不会原样提交未知地址。
                  </p>
                )}
                {bChatEndpoint && (
                  <p className="banner" role="status">
                    r4.codes 是第三方网关：选择它只改变保存的端点，不会启用 AI 或发起调用。
                  </p>
                )}
                <label>
                  协议
                  <select
                    id="ai-openai-protocol"
                    disabled={saving || loading || !bChatEndpoint}
                    value={bChatEndpoint ? protocol : kOpenAiProtocol}
                    onChange={(evt) => {
                      setProtocol(evt.target.value === kOpenAiChatProtocol
                        ? kOpenAiChatProtocol
                        : kOpenAiProtocol);
                      intentKeyRef.current = null;
                    }}
                  >
                    <option value={kOpenAiProtocol}>Responses（{kOpenAiProtocol}）</option>
                    {bChatEndpoint && (
                      <option value={kOpenAiChatProtocol}>Chat（{kOpenAiChatProtocol}）</option>
                    )}
                  </select>
                </label>
                <p className="muted small" style={{ margin: 0 }}>
                  OpenAI 官方端点只支持 Responses；启用项目 AI 需要 r4.codes 的 Chat，见下方「AI 项目激活」。
                </p>
                <label>
                  模型（可从已获取列表选择，也可手填）
                  <input
                    id="ai-openai-model"
                    list="ai-openai-model-options"
                    autoComplete="off"
                    spellCheck={false}
                    required
                    disabled={saving || loading || fetchingModels}
                    value={model}
                    onChange={(evt) => {
                      const strNext = evt.target.value;
                      // 手填改名等同于切换模型：清空响应模型（它绑定的是旧模型名），要求重新核对。
                      if (strNext.trim() !== model.trim()) setExpectedModel("");
                      setModel(strNext);
                      intentKeyRef.current = null;
                    }}
                  />
                  <datalist id="ai-openai-model-options">
                    {fetchedModels.map((modelId) => (
                      <option key={modelId} value={modelId} />
                    ))}
                  </datalist>
                </label>
                <p className="muted small" style={{ margin: 0 }}>
                  查询结果仅提供模型 ID，不推断上下文容量或模型能力，也不代表本项目已就绪。
                </p>
                <label>
                  响应模型（可选）
                  <input
                    id="ai-openai-expected-model"
                    autoComplete="off"
                    spellCheck={false}
                    disabled={saving || loading || fetchingModels}
                    value={expectedModel}
                    placeholder={model.trim() === "" ? "默认与模型相同" : model.trim()}
                    onChange={(evt) => {
                      setExpectedModel(evt.target.value);
                      intentKeyRef.current = null;
                    }}
                  />
                </label>
              </div>
              <p className="muted small">
                用于核对响应中的 model，留空即与模型相同；改动手填的模型名会清空它，需重新确认。
                上下文长度与最大输出不会自动改写，改模型后请自行核对。
              </p>

              <div style={{ display: "grid", gap: "var(--space-3)", maxWidth: "44rem", marginTop: "var(--space-3)" }}>
                <label>
                  思考等级
                  <select
                    id="ai-openai-reasoning"
                    disabled={saving || loading || fetchingModels}
                    value={reasoningEffort}
                    onChange={(evt) => {
                      const strVal = evt.target.value;
                      setReasoningEffort(
                        (kOpenAiReasoningEfforts as readonly string[]).includes(strVal)
                          ? (strVal as OpenAiReasoningEffort)
                          : "default",
                      );
                      intentKeyRef.current = null;
                    }}
                  >
                    <option value="default">默认（不额外指定）</option>
                    <option value="none">none（不思考）</option>
                    <option value="low">low</option>
                    <option value="medium">medium</option>
                    <option value="high">high</option>
                  </select>
                </label>
                <p className="muted small" style={{ margin: 0 }}>
                  选默认时不覆盖网关设置。
                </p>
                <div style={{ display: "grid", gridTemplateColumns: "minmax(0,1fr) minmax(0,1fr)", gap: "var(--space-3)" }}>
                  <label>
                    上下文长度（tokens，可选）
                    <input
                      id="ai-openai-context-tokens"
                      type="number"
                      min={1}
                      max={kOpenAiMaxDeclaredTokens}
                      step={1}
                      disabled={saving || loading || fetchingModels}
                      value={contextTokens}
                      placeholder="留空即不限制"
                      onChange={(evt) => { setContextTokens(evt.target.value); intentKeyRef.current = null; }}
                    />
                  </label>
                  <label>
                    最大输出长度（tokens，可选）
                    <input
                      id="ai-openai-max-output-tokens"
                      type="number"
                      min={1}
                      max={kOpenAiMaxDeclaredTokens}
                      step={1}
                      disabled={saving || loading || fetchingModels}
                      value={maxOutputTokens}
                      placeholder="留空即不限制"
                      onChange={(evt) => { setMaxOutputTokens(evt.target.value); intentKeyRef.current = null; }}
                    />
                  </label>
                </div>
                <p className="muted small" style={{ margin: 0 }}>
                  正整数、不超过 {kOpenAiMaxDeclaredTokens.toLocaleString("en-US")}；两者都填时输出不得大于上下文。
                  清空后保存会清除旧值。
                </p>
              </div>
              {bRevisionStale && (
                <p className="banner" role="status">
                  保存已暂停：本地 revision 已过期。请先刷新 revision（表单内容保留），
                  再用新 revision 保存。
                </p>
              )}
              <div className="row">
                <button className="primary" type="submit"
                  disabled={saving || loading || fetchingModels || bRevisionStale || endpointKind === null}>
                  {saving ? "保存中…" : "保存配置"}
                </button>
                {bRevisionStale && (
                  <button
                    type="button"
                    disabled={saving || loading || fetchingModels}
                    onClick={() => void refreshRevision()}
                  >
                    仅刷新 revision（保留输入）
                  </button>
                )}
                {loading && <span className="muted small" role="status">正在读取最新配置…</span>}
              </div>
            </form>
          </section>
        </>
      )}

      {/* 激活卡与 Worker 密钥说明只在成功读到当前实例的配置后才渲染。
          未读到时（含上面的 404 不可用面板、读取失败、换实例后的空档）一律不渲染：
          激活卡一挂载就会请求 /v1/admin/projects，密钥说明里的
          `python -m sp_worker.ai_configure_key` 也只在包含该功能的部署上存在——
          在旧部署上展示它们只会给出必然失败的入口与命令。 */}
      {jsCurrentSnapshot !== null && (
        <>
          <AiProjectActivationCard
            api={api}
            config={jsCurrentSnapshot === null ? null : {
              revision: jsCurrentSnapshot.revision,
              // 激活卡只用服务端实际保存的 activation_sha256；缺失即视为不可启用（不猜测）。
              sha256: jsCurrentSnapshot.activation_sha256 ?? null,
              base_url: jsCurrentSnapshot.base_url,
              protocol: jsCurrentSnapshot.protocol,
              model: jsCurrentSnapshot.model,
              expected_response_model: jsCurrentSnapshot.expected_response_model,
              output_mode: jsCurrentSnapshot.output_mode ?? null,
              chat_token_field: jsCurrentSnapshot.chat_token_field ?? null,
            }}
          />

          <section className="card" aria-label="Worker 运行时密钥（本地）">
            <h2>Worker 运行时密钥（本地）</h2>
            <p>
              本页输入的 API Key 只用于模型目录查询，不会用于 Worker 实际推理或写入配置。
              Worker 实际推理用的密钥由运维在部署机按所选命名端点本地绑定。请在部署机本地运行：
            </p>
            <p>
              <code style={{ overflowWrap: "anywhere" }}>
                python -m sp_worker.ai_configure_key --key-file /path/to/openai-key
              </code>
            </p>
            <p className="muted small">
              当前部署可能尚未包含该命令；不可用时请联系运维。保存模型配置不会发起任何模型调用。
            </p>
          </section>
        </>
      )}
    </div>
  );
}
